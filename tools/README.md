# Recompilation Toolchain

Python tools that transform an Xbox executable (XBE) into compilable C source code. Run them in sequence — each tool's output feeds the next.

## Prerequisites

```bash
pip install capstone    # x86 disassembly engine
```

Python 3.10+ required. On Windows, use `py -3` instead of `python3`.

## Pipeline Overview

```
default.xbe
    │
    ▼
┌─────────────────────────────────────┐
│  1. xbe_parser                       │  Parse XBE headers, sections, imports
│     py -3 -m tools.xbe_parser        │  Output: section map, kernel imports
│     game_files/default.xbe           │
└─────────────┬───────────────────────┘
              │
              ▼
┌─────────────────────────────────────┐
│  2. disasm                           │  Disassemble .text, find functions
│     py -3 -m tools.disasm            │  Output: functions.json, xrefs.json
│     game_files/default.xbe           │
│     --text-only                      │
└─────────────┬───────────────────────┘
              │
              ▼
┌─────────────────────────────────────┐
│  3. func_id                          │  Classify: CRT, RenderWare, XDK, game
│     py -3 -m tools.func_id           │  Output: classified function database
│     game_files/default.xbe -v        │
└─────────────┬───────────────────────┘
              │
              ▼
┌─────────────────────────────────────┐
│  4. recomp                           │  Translate x86 → C source code
│     py -3 -m tools.recomp            │  Output: gen/*.c, dispatch, headers
│     game_files/default.xbe           │
│     --all --split 1000               │
└─────────────┬───────────────────────┘
              │
              ▼
        gen/recomp_*.c
        gen/recomp_dispatch.c
        gen/recomp_funcs.h
        gen/recomp_stubs.c
```

## Tool Details

### 1. xbe_parser — XBE File Parser

Reads an Xbox executable and extracts all metadata needed by downstream tools.

```bash
py -3 -m tools.xbe_parser game_files/default.xbe
```

**What it extracts:**
- Base address (always 0x00010000 for retail XBEs)
- Entry point (XOR-decoded from header)
- XDK version (build number)
- Certificate info (title name, allowed media types)
- Section table (name, VA, size, raw offset for each section)
- Kernel thunk table (ordinal imports)
- TLS directory
- Library versions (statically linked XDK libs)
- XDK and middleware: the title's XDK and each library's build/QFE, and the
  engines and middleware its markers show (`ident.py`, `middleware.json`:
  RenderWare and Bink verified; Havok, Gamebryo, LithTech, Miles, Unreal 2
  flagged unverified). `--game-dir DIR` also scans disc files (Unreal packages).

**Output format:** Human-readable text to stdout. Key values for your project:

```
Entry Point:   0x001D2807
XDK Version:   5849
Sections:
  .text    VA=0x00011000  Size=2863616  RawOff=0x1000
  .rdata   VA=0x0036B7C0  Size=289684   RawOff=0x2BD7C0
  .data    VA=0x003B2360  Size=3904988  RawOff=0x302360
  ...
Kernel Imports: 147 ordinals
```

Use these values to configure `xbox_memory_layout.h` in your runtime.

---

### 2. disasm — Disassembler & Function Detector

Performs static analysis on the .text section to find all functions.

```bash
py -3 -m tools.disasm game_files/default.xbe --text-only
```

**Options:**
| Flag | Description |
|------|-------------|
| `--text-only` | Only analyze .text section (skip library sections) |
| `--output-dir DIR` | Output directory (default: `tools/disasm/output/`) |
| `--verbose` / `-v` | Show progress during analysis |

**How it works:**
1. **Linear sweep** — disassembles every byte, looking for function prologues (`push ebp; mov ebp, esp` or `sub esp, N`)
2. **Recursive descent** — follows call/jump targets to discover more functions
3. **Cross-reference analysis** — builds call graph, identifies callers/callees
4. **String detection** — finds ASCII/Unicode strings referenced by code

**Output files:**
| File | Contents |
|------|----------|
| `functions.json` | Array of `{address, size, instructions, calls, callers}` |
| `xrefs.json` | Cross-reference database (call graph) |
| `strings.json` | Discovered string references |
| `stats.json` | Summary statistics |

**Function detection accuracy:**
- Typically finds 95%+ of functions on first pass
- Remaining ~5% are callback functions only reachable via indirect calls
- The recompiler handles unknown targets at runtime via the ICALL dispatch

---

### 3. func_id — Function Identifier

Classifies functions into categories to help you understand what you're looking at.

```bash
py -3 -m tools.func_id game_files/default.xbe -v
```

**Options:**
| Flag | Description |
|------|-------------|
| `-v` / `--verbose` | Show identification details |
| `--output-dir DIR` | Output directory (default: `tools/func_id/output/`) |
| `--xdk-sigs` | Seed with the XDK names tools/xdk finds (hk21x tables + OOVPAs) before any other stage |
| `--xdk-names JSON` | Seed with saved names (`tools.xdk.match --json`, or a `{"0xVA": "name"}` map) |
| `--xdk-min-confidence` | `high` (default), `medium` or `low`: the weakest match taken as a seed |
| `--rw-sigs` | Seed with the RenderWare names the RW catalogue finds (`tools/rw`, category `rw_named`) |
| `--rw-names JSON` | Seed with a saved `tools.rw scan --json` instead |

**Classification strategies:**

| Strategy | What It Detects |
|----------|----------------|
| **CRT identifier** | C runtime: malloc, free, memcpy, strcpy, printf, math functions |
| **RW identifier** | RenderWare engine: RwCamera*, RpWorld*, RwTexture*, RwStream* |
| **Immediate scanner** | Functions that reference known constants (vtable addresses, magic numbers) |
| **Vtable scanner** | Virtual method tables (arrays of function pointers) |
| **Stub classifier** | Empty/trivial functions (ret, xor eax,eax; ret) |
| **Clustering** | Groups similar functions by instruction patterns |

**Output:** Annotated function database with categories:

```
0x00011000  CRT     _mainCRTStartup
0x00011240  GAME    resource_loader
0x000636D0  GAME    physics_force_apply
0x001DD910  RW      RwCameraBeginUpdate
0x0034D530  RW      renderware_main_render (79KB!)
```

**RenderWare catalogue (`tools/rw`, tables in `rw/`).** Every new game is checked against it:

```bash
py -3 -m tools.xbe_parser game_files/default.xbe        # "RenderWare 3.6.0.3, release libraries [verified]"
py -3 -m tools.rw scan game_files/default.xbe --json work/rw.json --tsv work/rw_names.tsv
py -3 -m tools.func_id game_files/default.xbe --rw-names work/rw.json -v
```

The XBE report reads the exact RW version (rwLIBRARYCURRENTVERSION as the
library pushes and compares it) and whether the RW libraries are debug or
release. `tools.rw scan` matches every table of `rw/catalogue.toml`, the
title's own version first, and grades each name (tools/rw/catalogue.py:
high only for a byte match from the title's version and library kind that a
second title confirmed; debug and release never match each other). A
debug-RW title is also named from RW's own name strings (`tools.rw
debugnames`). `--tsv` writes the ports' known_names.tsv rows; `--json` is
what func_id `--rw-names` reads. New tables: `tools.rw sign` from a title
whose RW functions are named, then `tools.rw confirm` on other titles.

**Why this matters:** Knowing which functions are CRT vs RenderWare vs game code helps you prioritize. CRT functions usually "just work" in recompiled form. RenderWare functions may need manual overrides. Game functions need the most attention.

---

### 4. recomp — x86 to C Static Recompiler

The core tool. Translates every x86 instruction in every function into equivalent C code.

```bash
py -3 -m tools.recomp game_files/default.xbe --all --split 1000
```

**Options:**
| Flag | Description |
|------|-------------|
| `--all` | Recompile all detected functions |
| `--split N` | Split output into files of N functions each |
| `--func ADDR` | Recompile a single function (hex address) |
| `--output-dir DIR` | Output directory (default: `tools/recomp/output/`) |
| `--verbose` | Show per-function progress |

**Output files:**
| File | Contents |
|------|----------|
| `gen/recomp_0000.c` ... `recomp_NNNN.c` | Recompiled function bodies (split by --split) |
| `gen/recomp_dispatch.c` | Binary-search dispatch table (ICALL resolution) |
| `gen/recomp_funcs.h` | Forward declarations for all recompiled functions |
| `gen/recomp_stubs.c` | Stub functions for unresolvable targets |

**How it translates:**

```asm
; Original x86                    ; Generated C
push ebp                          PUSH32(esp, g_seh_ebp);
mov ebp, esp                      ebp_local = esp;
sub esp, 0x10                     esp -= 0x10;
mov eax, [ebp+8]                  eax = MEM32(ebp_local + 8);
add eax, [ebp+0xC]                eax += MEM32(ebp_local + 0xC);
mov [ebp-4], eax                  MEM32(ebp_local - 4) = eax;
mov esp, ebp                      esp = ebp_local;
pop ebp                           POP32(esp, g_seh_ebp);
ret                               esp += 4; return;
```

**What it handles:**
- All standard x86 instructions (MOV, ADD, SUB, CMP, TEST, JCC, CALL, RET, etc.)
- x87 FPU (FADD, FMUL, FSTP, etc.) via C `float`/`double`
- SSE/SSE2 (MOVSS, ADDSS, MULSS, COMISS, etc.) via C `float`
- MMX (basic operations, packed byte/word/dword)
- String operations (REP MOVSB, CMPSB, STOSB, SCASB)
- Indirect calls → RECOMP_ICALL() macro dispatch
- Switch/jump tables → C switch statements
- Stack frame simulation (PUSH/POP via simulated ESP)

**What needs manual attention:**
- **Indirect calls** — 90% resolve automatically via the dispatch table. The other 10% need investigation (corrupted vtables, function pointer arrays).
- **Self-modifying code** — not supported (Xbox games rarely use this).
- **Inline assembly** — translated mechanically, but semantics may need review.
- **Large functions** — very large functions (50KB+) may have issues with branch targets spanning too far. The recompiler handles this, but edge cases exist.

---

### 5. xmv — Xbox Media Video Demuxer

Extracts video/audio streams from Xbox XMV container files.

```bash
py -3 -m tools.xmv game_files/Video/intro.xmv
```

XMV is the Xbox's proprietary video container format used for FMV sequences, boot videos, and cutscenes. This tool splits the container into separate video and audio elementary streams that can be converted with FFmpeg or played with Media Foundation.

### 6. ghidra_naming — Optional function-name recovery (Ghidra headless)

Recovers real function names from an XBE via a headless Ghidra pass and merges
them into the recompiler's `functions.json` so the generated C uses meaningful
names instead of `sub_XXXXXXXX`. Optional and supplementary — the core pipeline
needs no disassembler.

```bash
# 1. analyze the XBE (builds a flat image, imports raw, runs FidDb analysis, exports JSON)
XBE=/path/to/default.xbe tools/ghidra_naming/run_ghidra.sh
# 2. build the {address: name} map and (optionally) apply it to functions.json
py -3 tools/ghidra_naming/merge_names.py            # preview
py -3 tools/ghidra_naming/merge_names.py --apply     # write into tools/disasm/output/functions.json (.bak first)
```

Set `GHIDRA_HOME` if Ghidra is not at the default path. Since retail XBEs are
stripped, the realistic yield is the statically-linked CRT/XDK/library functions
(FidDb signatures); proprietary engine code keeps `sub_` names unless you add
RTTI/vtable recovery or library signatures. See `tools/ghidra_naming/README.md`.

### 7. lockstep — Does the game's core still do the same thing?

A run with `RECOMP_DEBUG=lockstep=1` (one vblank per flip, the guest's clocks a
function of the ticks, pad scripts latched per tick) writes a hash of the
title's state at each tick. `compare.py` names the first tick and guest
address where two such runs part: two runs of one build must match, and so
must runs before and after a change that should not touch game logic. See
[docs/pipeline/lockstep.md](../docs/pipeline/lockstep.md).

```bash
python3 tools/lockstep/compare.py a.trace b.trace [--ignore LO-HI]
python3 tools/lockstep/compare.py --info a.trace
```

### 8. memscan — Which address holds that number?

`RECOMP_DEBUG=memscan=scan.txt` runs a value scanner on guest RAM while the
title plays (src/kernel/memscan.h): append `find u32 3`, change the value in
the game, append `next eq 2`, then `list`. Answers go to `scan.txt.out` and
stderr. `dump <path>` writes the RAM for offline narrowing:

```bash
python3 tools/memscan_diff.py --type u32 a.bin b.bin c.bin --start 3 --step eq=2 --step decby=1
```

Other debug views, all off by default: `RECOMP_TRACE=wait_prof[=file]` (the
blocking kernel calls by guest call site, written at exit) and
`RECOMP_TRACE=apu_binstat=levels.csv` (every mixbin's peak and RMS, per
video frame). `RECOMP_TRACE=help` lists them all.

### 9. The stub game — the whole chain with no game files

`tests/stubgame` is a tiny Xbox program written for the toolkit (`stub.asm`,
nasm), wrapped in an XBE header by `mkxbe.py`. It needs no game files and no
Microsoft code. It calls xboxkrnl ordinals the way an XDK title does (DbgPrint,
PsCreateSystemThreadEx for the main thread and a worker, NtWaitForSingleObject,
KeQueryPerformanceCounter, KeTickCount, KeDelayExecutionThread,
MmAllocateContiguousMemory, MmGetPhysicalAddress, NtCreateFile, NtWriteFile,
NtClose, HalReturnToFirmware). It also does integer, x87 and SSE maths, a jump-table
switch and calls through function pointers. It writes its own push buffer:
two frames, each a clear and two Gouraud triangles, kicked through DMA PUT.

`run.sh` runs the real pipeline over it (xbe_parser, disasm, func_id,
abi_analysis, recomp), builds the generated C against the runtime with clang,
runs it headless on the CPU backend (and on Vulkan when the build has it and a
device comes up), and checks three things with `check.py`:

- the result file it wrote must equal `expected_result.txt` byte for byte
  (`tools/ci/test_stubgame.py` recomputes every value in Python);
- the log must hold the kernel calls it expects and no crash or unresolved call;
- each frame must match a reference rasterised from `stub.asm`'s own triangle
  data. It compares every second pixel, skips 1.5 px around each edge, allows
  8 per channel, and lets at most 0.1% of the compared pixels fail. The CPU
  backend is within 1.

```bash
tests/stubgame/run.sh                 # about 10-15 s with the runtime build, 2 s after
tools/ci/stub.sh [--all]              # from a fresh clone; --all adds pytest and the
                                      # hardware-golden scenes (cpu); lists the apt packages
```

`tools/ci/stub.sh` is the nightly clean-clone job and the farm's `smoke` line
(`.t7-needs`).

`tools/ci/win.sh` is the same for Windows, cross-built from Linux with Zig:

```bash
tools/ci/win.sh --check-only          # src/ compiled for Windows (POSIX/Android files
                                      # excused by name); seconds once cached
tools/ci/win.sh                       # and stubgame.exe linked (SDL2, Vulkan, overlay) and packaged
WINE_DIR=<wine> tools/ci/win.sh       # and run under that Wine, and checked
```

It downloads nothing: `tools/win/deps.sh` lists the sources it needs (Zig, SDL2,
glslang, Vulkan-Headers) and where it looks. Without glslang's source the Vulkan
backend is linked but cannot draw, and the script says so. To test on a Windows
PC, copy `build/ci-win/pkg` there, run `run.cmd` in it, bring its `out` folder
back and give that to `tests/stubgame/check_win.sh`: the same result file and
log lines as on Linux, and the same CPU-backend frames to the bit
(`expected_frames.txt`).

### 10. difftest — the lifter against a reference CPU

`tools/difftest` runs x86 through the lifter (compiled with clang, run in a
small C harness) and through Unicorn (QEMU's x86, pip `unicorn`, a test-only
dependency: see NOTICE) from the same random states, and compares every
register, flag, x87/SSE/MMX register and written byte.

- **Instruction level** (`forms.py`, `forms_fp.py`): about 1,500 forms:
  integer ALU, shifts/rotates at the edge counts, mul/div with faults, bit
  ops, string ops with rep and DF, cmov/setcc/jcc on all 16 conditions,
  stack, lea, x87 under every PC/RC, SSE/SSE2 under MXCSR modes, MMX. The
  states mix special values (0, ±1, sign edges, NaN, inf, denormals, float
  midpoints). Flags are observed through pushfd, every setcc, every cmovcc
  and every jcc, also fused with the instruction. Undefined flags are masked
  per the SDM; AntBox's documented design limits (x87 RC, PC=64, exception
  flags, empty tags, no #DE) are counted, not compared; understood open
  classes are reported as "known" (`known.py`), each with census evidence.
- **Function level** (`funcs.py`): real leaf functions from a game's XBE run
  whole in both engines in a memory sandbox (the image's pages, a stack of
  random arguments, a heap they point into).
- **census**: how often game code reads a flag after each instruction form,
  to rank what a divergence can reach.
- **Sequences** (`seq.py`): the forms strung together and lifted as one
  function, so what lives between instructions in the lift is compared too
  (lazy flags carried past other instructions, partial flag writers, joins,
  sub-register writes, x87/SSE/MMX state kept in locals). Modes: `random`
  (mixes of integer/x87/SSE/MMX, flag readers favoured after a setter),
  `pairs` (every flag writer x flag readers), `triples` (writer, a
  flag-neutral instruction, reader), `neutral` (does each flag-neutral
  instruction keep the setter before it), `pairs-x87|sse|mmx`. A sequence's
  undefined results are not the union of its steps' masks: a differing case
  is re-run in Unicorn with each step's undefined flags, register bits,
  x87 condition bits and tolerances perturbed right after that step, and
  only what no perturbation reaches is a divergence. Each divergence is
  shrunk (steps dropped, then the state simplified) to a minimal repro
  (JSON with the lifted C). Joins whose readers the lift leaves on its
  `_flags` fallback are counted apart ("join"). Runs in shards on the farm
  or the cloud workers (generated code only).

```bash
python -m tools.difftest                      # every form, 8 states, -O2 (about 40 s)
python -m tools.difftest --long               # 64 states, -O2 and -O0 (about 5 min)
python -m tools.difftest -k '^shld' -n 64 -v  # some forms, with examples
python -m tools.difftest --list               # the catalogue
python -m tools.difftest funcs XBE functions.json [-n 8] [--max 200]
python -m tools.difftest census XBE functions.json [...]
python -m tools.difftest seq --mode pairs --cc gcc --opt=-O0 -n 4 --shard 0/8 --out DIR
python -m tools.difftest seq-report DIR... [--json groups.json]
python -m tools.difftest seq-replay repro.json [--show-c]
pytest tools/difftest                         # CI subset, seconds; skips without unicorn
```

The CI test also holds a regression for each lifter divergence difftest found
(`REGRESSIONS`) and a negative control; the text-level versions are
`tools/recomp/test_lifter_difftest_fixes.py`.

---

## After Recompilation

Once you have the generated C files:

1. **Create a game project** with CMake
2. **Link against xboxrecomp** (the runtime libraries)
3. **Add recomp_types.h** from `templates/runtime/` (or use the template as reference)
4. **Build** — MSVC compiles the generated code into a native .exe
5. **Run** — it will crash. That's normal.
6. **Debug iteratively** — see [docs/pipeline/06-debugging.md](../docs/pipeline/06-debugging.md)

The generated code is intentionally verbose and mechanical — it's not meant to be pretty, it's meant to be correct. Each function maps 1:1 to the original Xbox binary.

## Regeneration

If you regenerate the recompiled code (after fixing the recompiler or re-running with new options), you'll need to **re-apply manual patches** to the gen files. Keep a list of your patches — this is the most error-prone part of the workflow.

Recommended workflow:
1. Keep manual overrides in a separate file (`recomp_manual.c`)
2. Use `#if 0` / `#endif` to disable gen functions that have manual replacements
3. Keep a log of the gen patches in your port's repository

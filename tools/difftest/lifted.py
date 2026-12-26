"""The lifted side: translate snippets with tools/recomp exactly as a game
regen does (FunctionTranslator, register locals on, the same chunk header),
compile them with harness.c against templates/runtime, run them from the
states, read back what they left."""
import os
import shutil
import struct
import subprocess
from pathlib import Path

from tools.recomp import config
from tools.recomp.translator import FunctionTranslator

from .machine import STATE_SIZE, State

HERE = Path(__file__).resolve().parent
RUNTIME = HERE.parents[1] / "templates" / "runtime"


CLANG_BW_WORKAROUND = ["-mllvm", "--fixup-byte-word-insts=false"]


def find_cc():
    for cc in (os.environ.get("DIFFTEST_CC"), "clang-20", "clang", "gcc", "cc"):
        if cc and shutil.which(cc):
            return shutil.which(cc)
    return None


class Translation:
    """Snippets lifted from one code image."""

    def __init__(self, image, base, funcs, *, reg_locals=True, join_flags=False,
                 plain_mem=False, install=True, translator=None, fp_locals=None):
        self.base = base
        if install:
            config._install([config.Section(".text", base, len(image), 0,
                                            len(image), True)],
                            entry_point=base, kernel_thunk_addr=base,
                            origin="difftest")
        if translator is None:
            db = {a: {"start": hex(a), "end": e, "_addr": a, "size": e - a}
                  for a, e in funcs}
            translator = FunctionTranslator(bytes(image), db)
        self.t = translator
        self.t.reg_locals = reg_locals
        self.t.join_flags = join_flags
        self.t.plain_mem = plain_mem
        # --fp-locals, or DIFFTEST_FP_LOCALS=1 for the runners that do not
        # pass it (seq.py, cover.py).
        if fp_locals is None:
            fp_locals = os.environ.get("DIFFTEST_FP_LOCALS", "") == "1"
        self.t.fp_locals = fp_locals
        self.reg_locals = reg_locals
        self.plain_mem = plain_mem

    def lift(self, addr, info):
        before = {m: list(v) for m, v in self.t.lifter.unimplemented.items()}
        code = self.t.translate_function(addr, info)
        unimpl = sorted(m for m, v in self.t.lifter.unimplemented.items()
                        if len(v) != len(before.get(m, ())))
        return code, unimpl


def c_source(bodies, reg_locals=True, plain_mem=False, table=True):
    """bodies: list of (c_name, code). Returns the dt_funcs.c text (and, with
    table=False, the line each body starts at)."""
    lines = ["#define RECOMP_GENERATED_CODE"]
    if reg_locals:
        lines.append("#define RECOMP_REG_LOCALS")
    if plain_mem:
        lines.append("#define RECOMP_PLAIN_MEM")
    lines += ['#include "recomp_types.h"', "#include <math.h>", ""]
    names = []
    starts = []
    line_no = len(lines) + 1          # 1-based line the next body starts on
    for name, code in bodies:
        starts.append(line_no)
        lines.append(code)
        line_no += code.count("\n") + 1
        names.append(name)
    if not table:
        return "\n".join(lines) + "\n", starts
    lines.append("typedef void (*dt_fn)(void);")
    for n in names:
        lines.append(f"void {n}(void);")
    lines.append("dt_fn const dt_table[] = {" + ", ".join(names) + "};")
    lines.append(f"const unsigned dt_count = {len(names)}u;")
    return "\n".join(lines) + "\n"


def build(workdir, source, *, opt="-O2", cc=None, jobs=1):
    """Compile dt_funcs.c (split into parts for parallel builds) and the
    harness. Returns the executable path."""
    cc = cc or find_cc()
    if not cc:
        raise RuntimeError("no C compiler (set DIFFTEST_CC)")
    workdir = Path(workdir)
    workdir.mkdir(parents=True, exist_ok=True)
    # -ffp-contract=off as CMakeLists.txt builds the generated code (the
    # FP_CONTRACT note there); DIFFTEST_FP_CONTRACT=1 leaves the default
    flags = [opt, "-fwrapv", "-w", "-I", str(RUNTIME), "-fno-strict-aliasing"]
    if not os.environ.get("DIFFTEST_FP_CONTRACT"):
        flags.append("-ffp-contract=off")
    # And -fno-math-errno, as CMakeLists.txt does (its MATH_ERRNO note).
    flags.append("-fno-math-errno")
    if "clang" in Path(cc).name:
        flags.append("-ferror-limit=0")
        # As CMakeLists.txt builds the generated code: clang 20's byte/word
        # fixup turns `mov al, [eax]` into a zero extension (BW_FIXUP note
        # there). DIFFTEST_BW_FIXUP=1 builds without the workaround.
        if not os.environ.get("DIFFTEST_BW_FIXUP"):
            flags += CLANG_BW_WORKAROUND
    flags += os.environ.get("DIFFTEST_CFLAGS", "").split()
    srcs = []
    if isinstance(source, str):
        source = [source]
    for i, text in enumerate(source):
        p = workdir / f"dt_funcs_{i}.c"
        p.write_text(text)
        srcs.append(p)
    harness = HERE / "harness.c"
    objs = []
    procs = []
    for src in srcs + [harness]:
        obj = workdir / (src.stem + ".o")
        objs.append(obj)
        procs.append((src, subprocess.Popen([cc, *flags, "-c", str(src), "-o", str(obj)],
                                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                            text=True)))
        while sum(p.poll() is None for _, p in procs) >= max(1, jobs):
            procs[[p.poll() is None for _, p in procs].index(True)][1].wait()
    errors = []
    for src, p in procs:
        out, err = p.communicate()
        if p.returncode:
            errors.append(f"compile failed: {src}\n{err}")
    if errors:
        raise RuntimeError("\n".join(errors))
    exe = workdir / "harness"
    r = subprocess.run([cc, *[str(o) for o in objs], "-o", str(exe), "-lm"],
                       capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("link failed\n" + r.stderr[-4000:])
    return exe


def write_states(path, windows, states):
    with open(path, "wb") as f:
        f.write(struct.pack("<I", len(windows)))
        for a, sz in windows:
            f.write(struct.pack("<II", a, sz))
        f.write(struct.pack("<I", len(states)))
        for s in states:
            f.write(s.image())
            for a, sz in windows:
                b = bytes(s.mem[a])
                assert len(b) == sz, (hex(a), len(b), sz)
                f.write(b)


def write_jobs(path, jobs):
    with open(path, "wb") as f:
        f.write(struct.pack("<I", len(jobs)))
        for fn, st in jobs:
            f.write(struct.pack("<II", fn, st))


class LiftedResult:
    __slots__ = ("status", "unimpl", "state", "changes", "pages")


def read_results(path, n):
    data = Path(path).read_bytes()
    off = 0
    out = []
    for _ in range(n):
        r = LiftedResult()
        r.status, r.unimpl = struct.unpack_from("<II", data, off)
        off += 8
        r.state = State.from_image(data[off:off + STATE_SIZE])
        off += STATE_SIZE
        (nch,) = struct.unpack_from("<I", data, off)
        off += 4
        ch = {}
        for _k in range(nch):
            a, v = struct.unpack_from("<IB", data, off)
            ch[a] = v
            off += 5
        r.changes = ch
        (np_,) = struct.unpack_from("<I", data, off)
        off += 4
        r.pages = set(struct.unpack_from(f"<{np_}I", data, off))
        off += 4 * np_
        out.append(r)
    assert off == len(data), (off, len(data))
    return out


def run(exe, workdir, windows, states, jobs, timeout=600):
    workdir = Path(workdir)
    sp, jp, op_ = workdir / "states.bin", workdir / "jobs.bin", workdir / "out.bin"
    write_states(sp, windows, states)
    write_jobs(jp, jobs)
    r = subprocess.run([str(exe), str(sp), str(jp), str(op_)],
                       capture_output=True, text=True, timeout=timeout)
    if r.returncode:
        raise RuntimeError(f"harness failed ({r.returncode}): {r.stderr[-2000:]}")
    return read_results(op_, len(jobs))


def table_source(names):
    lines = ["typedef void (*dt_fn)(void);"]
    lines += [f"void {n}(void);" for n in names]
    lines.append("dt_fn const dt_table[] = {" + ", ".join(names) + "};")
    lines.append(f"const unsigned dt_count = {len(names)}u;")
    return "\n".join(lines) + "\n"


def build_robust(workdir, bodies, *, parts=1, opt="-O2", jobs=1, reg_locals=True,
                 plain_mem=False, rounds=8):
    """Compile the bodies; a body the compiler rejects is dropped (and
    returned with its first error) and the rest rebuilt. Returns (exe,
    names in table order, {name: error})."""
    import re
    rejected = {}
    for _ in range(rounds):
        live = [b for b in bodies if b[0] not in rejected]
        chunks = [live[i::parts] for i in range(parts)]
        texts, starts = [], []
        for c in chunks:
            t, st = c_source(c, reg_locals, plain_mem, table=False)
            texts.append(t)
            starts.append(st)
        names = [n for c in chunks for n, _ in c]
        try:
            return build(workdir, texts + [table_source(names)], opt=opt,
                         jobs=jobs), names, rejected
        except RuntimeError as e:
            msg = str(e)
            found = False
            for m in re.finditer(r"dt_funcs_(\d+)\.c:(\d+):\d+: error: (.*)", msg):
                part, line, text = int(m.group(1)), int(m.group(2)), m.group(3)
                if part >= len(chunks):
                    continue
                idx = max(i for i, st in enumerate(starts[part]) if st <= line)
                name = chunks[part][idx][0]
                rejected.setdefault(name, text)
                found = True
            if not found:
                raise
    raise RuntimeError("too many rounds of uncompilable lifted C")

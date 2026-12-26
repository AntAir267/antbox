"""Function level: real leaf functions from a game's XBE, run whole in both
engines from random states in a memory sandbox.

  python -m tools.difftest funcs XBE FUNCTIONS_JSON [-n STATES] [--max N]
                                 [--seed S] [--max-bytes B] [-v]

A function qualifies when, decoded linearly from its start to its end, it
calls nothing, jumps only inside itself, ends in ret, and uses nothing the
sandbox cannot give both engines alike: no fs: (TLS/SEH), no privileged or
port I/O, no cpuid/rdtsc, no indirect jump, no x87 transcendental (QEMU 5 is
not exact there, see forms_fp.py). The XBE's own bytes are read, never
written back or kept.

The sandbox, the same on both sides:
  - the XBE image (every section, at its VA) is mapped in Unicorn. On the
    lifted side the pages the function's instructions name (absolute
    addresses and immediates inside the image) are loaded as windows. A run
    in which the reference touched an image page that is not a window is
    skipped ("sandbox"), so the two never read different bytes;
  - a stack window (args: small ints, special values, heap pointers; a
    sentinel return address) and a heap window of random data that the
    pointers point into;
  - any other page reads as zero on first touch, on both sides.
Compared at return: the eight GPRs (esp after the ret, imm16 included), the
x87 TOP and live registers, XMM0-7, MXCSR bits 6-15, every byte written,
and the set of pages touched. EFLAGS are not: lazy flags are not
materialised at a return, and MSVC callers do not read them after a call.
"""
import json
import random
import struct
import tempfile
import time
from collections import Counter
from pathlib import Path

from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone import x86_const as XC

from tools.recomp import config
from tools.recomp.translator import FunctionTranslator

from . import lifted as L
from .compare import fp_equal, _nan_lanes_equal
from .machine import State, REGS, f80_to_f64
from . import values as V

PAGE = 0x1000
FSTACK, FSTACK_SIZE = 0x70000000, 0x2000
FHEAP, FHEAP_SIZE = 0x60000000, 0x4000
SENTINEL = 0x7E000000
MAX_IMAGE_WINDOWS = 14          # harness MAX_WIN is 16
DEBUG = bool(__import__("os").environ.get("DT_DEBUG"))

_BAD_MNEMONICS = {
    "cpuid", "rdtsc", "rdmsr", "wrmsr", "in", "out", "insb", "insd", "insw",
    "outsb", "outsd", "outsw", "cli", "sti", "hlt", "int", "int3", "into",
    "ud2", "iretd", "lidt", "lgdt", "sidt", "sgdt", "invlpg", "wbinvd",
    "invd", "lldt", "ltr", "sysenter", "sysexit", "enter", "bound", "lds",
    "les", "lfs", "lgs", "lss", "pushal", "popal", "pushfd", "popfd",
    "f2xm1", "fyl2x", "fyl2xp1", "fptan", "fpatan", "fsin", "fcos",
    "fsincos", "fprem", "fprem1", "fxtract", "fscale", "fbld", "fbstp",
    "fxsave", "fxrstor", "fnsave", "fsave", "frstor", "fldenv", "fnstenv",
    "fstenv", "ldmxcsr", "fldcw", "emms", "femms", "lock", "xlatb",
    # the P3's reciprocal tables are not QEMU's exact quotient (forms_fp.py
    # holds these to the SDM's error bound; a whole function cannot be)
    "rcpss", "rcpps", "rsqrtss", "rsqrtps",
}


def _image_fast(xbe):
    """The XBE's sections laid out at their VAs: (file bytes, lowest page,
    flat image from there, set of mapped pages)."""
    data = open(xbe, "rb").read()
    config.configure_from_xbe(xbe)
    lo = min(s.va for s in config._SECTIONS) & ~(PAGE - 1)
    hi = max(s.va + s.va_size for s in config._SECTIONS)
    hi = (hi + PAGE - 1) & ~(PAGE - 1)
    flat = bytearray(hi - lo)
    mapped = set()
    for s in config._SECTIONS:
        raw = data[s.raw_addr:s.raw_addr + min(s.raw_size, s.va_size)]
        flat[s.va - lo:s.va - lo + len(raw)] = raw
        for p in range(s.va & ~(PAGE - 1), s.va + s.va_size, PAGE):
            mapped.add(p)
    return data, lo, flat, mapped


def select(xbe_data, funcs, md, *, max_bytes=600, in_image=None):
    """The leaf functions difftest can run, as (start, end, insns)."""
    out = []
    for f in funcs:
        try:
            start = int(f["start"], 16)
            end = int(f["end"], 16) if isinstance(f["end"], str) else int(f["end"])
        except (KeyError, ValueError, TypeError):
            continue
        if not 4 <= end - start <= max_bytes:
            continue
        off = config.va_to_file_offset(start)
        if off is None or not config.is_code_address(start):
            continue
        code = xbe_data[off:off + (end - start)]
        insns = list(md.disasm(code, start))
        if not insns or sum(i.size for i in insns) != end - start:
            continue
        if insns[-1].mnemonic not in ("ret", "retn"):
            continue
        ok = True
        for i in insns:
            m = i.mnemonic
            if m in _BAD_MNEMONICS:
                ok = False
                break
            # esp written other than by push/pop/add/sub/and/lea/leave or the
            # epilogue's mov esp, ebp: _chkstk/_alloca_probe and friends
            # return on a stack they moved, which a lifted function (a C
            # function returning) does not model
            if i.operands and i.operands[0].type == XC.X86_OP_REG and \
                    i.operands[0].reg == XC.X86_REG_ESP and m in ("mov", "xchg") and \
                    not (m == "mov" and i.op_str == "esp, ebp"):
                ok = False
                break
            if m == "xchg" and "esp" in i.op_str:
                ok = False
                break
            if i.prefix[1] == 0x64 or "fs:" in i.op_str or "gs:" in i.op_str:
                ok = False
                break
            if i.group(XC.X86_GRP_CALL) or i.group(XC.X86_GRP_INT) \
                    or i.group(XC.X86_GRP_PRIVILEGE) or i.group(XC.X86_GRP_IRET):
                ok = False
                break
            if i.group(XC.X86_GRP_JUMP):
                op = i.operands[0]
                if op.type != XC.X86_OP_IMM or not start <= op.imm < end:
                    ok = False
                    break
        if ok and _pops_callers_frame(insns):
            ok = False
        if ok:
            out.append((start, end, insns))
    return out


def _pops_callers_frame(insns):
    """True for a fragment: decoded in order, the stack goes above where it
    was at entry before the first ret (functions.json starts some functions
    at a jump target inside another one's epilogue)."""
    depth, frame = 0, None
    for i in insns:
        m, ops = i.mnemonic, i.operands
        if m.startswith("ret"):
            return depth != 0 and frame is None
        if m == "push":
            depth += 4
        elif m == "pop":
            depth -= 4
        elif m == "pushfd":
            depth += 4
        elif m == "mov" and i.op_str == "ebp, esp":
            frame = depth
        elif m == "mov" and i.op_str == "esp, ebp":
            if frame is None:
                return True
            depth = frame
        elif m == "leave":
            if frame is None:
                return True
            depth = frame - 4
        elif m in ("add", "sub") and ops and ops[0].type == XC.X86_OP_REG \
                and ops[0].reg == XC.X86_REG_ESP:
            if ops[1].type != XC.X86_OP_IMM:
                return False            # a variable adjustment: leave it to the run
            depth += ops[1].imm if m == "sub" else -ops[1].imm
        if depth < 0:
            return True
    return False


def referenced_pages(insns, mapped):
    """Image pages an instruction names by absolute address or immediate
    (and the page after, for a read that crosses)."""
    pages = set()
    for i in insns:
        for op in i.operands:
            vals = []
            if op.type == XC.X86_OP_MEM:
                vals.append(op.mem.disp & 0xFFFFFFFF)
            elif op.type == XC.X86_OP_IMM:
                vals.append(op.imm & 0xFFFFFFFF)
            for v in vals:
                p = v & ~(PAGE - 1)
                if p in mapped:
                    pages.add(p)
                    if p + PAGE in mapped:
                        pages.add(p + PAGE)
    return pages


def _ranges(pages, limit):
    """Sorted pages as (addr, size) windows, at most `limit` of them (the
    lowest addresses first; the rest are then not windows, and a run that
    reads them is skipped)."""
    out = []
    for p in sorted(pages):
        if out and out[-1][0] + out[-1][1] == p:
            out[-1][1] += PAGE
        else:
            out.append([p, PAGE])
    return [tuple(r) for r in out[:limit]]


def make_state(rng, image_windows, flat, lo):
    s = State()
    heap_ptr = lambda: FHEAP + rng.choice((0x100, 0x800, 0x1000, 0x1800, 0x2000)) \
        + rng.choice((0, 0, 0, 4, 8, 0x10, 1, 2))
    def val():
        r = rng.random()
        if r < 0.35:
            return heap_ptr()
        if r < 0.65:
            return rng.choice((0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 0x40, 0x100))
        return rng.choice(V.U32) if rng.random() < 0.6 else rng.getrandbits(32)
    s.regs = [val() for _ in REGS]
    s.regs[4] = FSTACK + 0x1000
    s.eflags = 0x202 | rng.choice((0, 1, 0x40, 0x80, 0x800, 0x41))
    s.mxcsr = 0x1F80
    s.fcw = 0x027F
    s.fsw = 0
    s.fp = [0.0] * 8
    s.xmm = [bytes(V.lane_bytes(rng, "ps")) for _ in range(8)]
    s.mm = [0] * 8
    stack = bytearray(rng.getrandbits(8) for _ in range(FSTACK_SIZE))
    sp = s.regs[4] - FSTACK
    stack[sp:sp + 4] = struct.pack("<I", SENTINEL)
    for k in range(1, 17):
        stack[sp + 4 * k:sp + 4 * k + 4] = struct.pack("<I", val())
    s.mem[FSTACK] = stack
    heap = bytearray(FHEAP_SIZE)
    for k in range(0, FHEAP_SIZE, 4):
        r = rng.random()
        if r < 0.3:
            v = 0
        elif r < 0.5:
            v = heap_ptr()
        elif r < 0.7:
            v = struct.unpack("<I", struct.pack("<f", rng.choice((0.0, 1.0, -1.0, 0.5, 3.5, 1e-3, 100.0, -2.25))))[0]
        elif r < 0.85:
            v = rng.randrange(0, 64)
        else:
            v = rng.getrandbits(32)
        heap[k:k + 4] = struct.pack("<I", v)
    s.mem[FHEAP] = heap
    for a, size in image_windows:
        s.mem[a] = bytearray(flat[a - lo:a - lo + size])
    return s


class FuncReference:
    """Unicorn with the whole XBE image mapped; image pages a run writes are
    restored from the pristine copy before the next run. After a run that
    did not return to the sentinel the engine is built afresh: a wild jump
    can execute data that loads segment registers or leaves translated
    code behind, and Unicorn 2.1 then fails every later run (seen: a
    `mov eax,[x]; ret` returning to 0 thousands of runs later)."""

    def __init__(self, lo, flat, mapped):
        self.lo, self.flat = lo, bytes(flat)
        self._build()

    def _build(self):
        from unicorn import Uc, UC_ARCH_X86, UC_MODE_32, UC_PROT_ALL, \
            UC_HOOK_MEM_UNMAPPED, UC_HOOK_INTR, UC_HOOK_MEM_READ, \
            UC_HOOK_MEM_WRITE, UC_PROT_READ, UC_PROT_EXEC
        from .ref import Reference
        lo, flat = self.lo, self.flat
        self.uc = uc = Uc(UC_ARCH_X86, UC_MODE_32)
        uc.mem_map(lo, len(flat), UC_PROT_ALL)
        uc.mem_write(lo, flat)
        for a, size in ((FSTACK, FSTACK_SIZE), (FHEAP, FHEAP_SIZE)):
            uc.mem_map(a, size, UC_PROT_ALL)
        # read/execute only: a run that writes there is not comparable
        uc.mem_map(SENTINEL, PAGE, UC_PROT_ALL)
        uc.mem_write(SENTINEL, b"\xcc" * PAGE)
        uc.mem_protect(SENTINEL, PAGE, UC_PROT_READ | UC_PROT_EXEC)
        self.touched, self.written = set(), set()
        # from a little below the image: an access that starts below it and
        # runs into it touches it too
        uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, self._access,
                    begin=lo - 16, end=lo + len(flat) - 1)
        # reuse Reference's unmapped/interrupt handling and state transfer
        self.r = Reference.__new__(Reference)
        self.r.uc = uc
        self.r.extra = []
        self.r._intno = -1
        self.r.windows = ((FSTACK, FSTACK_SIZE), (FHEAP, FHEAP_SIZE))
        uc.hook_add(UC_HOOK_MEM_UNMAPPED, self._unmapped)
        uc.hook_add(UC_HOOK_INTR, self.r._intr)

    def _unmapped(self, uc, access, addr, size, value, user):
        """Data pages are mapped on demand; a fetch from an unmapped page (a
        wild jump) is a fault. Mapping it would let Unicorn 2.1 cache code
        on a page that the next run unmaps, which crashes it in
        cpu_ldub_code."""
        from unicorn import UC_MEM_FETCH_UNMAPPED
        if access == UC_MEM_FETCH_UNMAPPED:
            return False
        return self.r._unmapped(uc, access, addr, size, value, user)

    def _access(self, uc, access, addr, size, value, user):
        from unicorn import UC_MEM_WRITE
        pages = {p for p in (addr & ~(PAGE - 1), (addr + size - 1) & ~(PAGE - 1))
                 if p >= self.lo}
        self.touched |= pages
        if access == UC_MEM_WRITE:
            self.written |= pages

    def run(self, start, s, max_insns=200000):
        for p in self.written:
            self.uc.mem_write(p, self.flat[p - self.lo:p - self.lo + PAGE])
            self.uc.ctl_remove_cache(p, p + PAGE)
        self.touched, self.written = set(), set()
        res = self.r.run(start, SENTINEL, s, max_insns=max_insns)
        for p in self.written:
            now = self.uc.mem_read(p, PAGE)
            was = self.flat[p - self.lo:p - self.lo + PAGE]
            for k in range(PAGE):
                if now[k] != was[k]:
                    res.changes[p + k] = now[k]
        res.touched = set(self.touched)
        # a stray write into the sentinel page: put it back, and the run is
        # not comparable (the lifted side has no such page mapped)
        res.sentinel_hit = "WRITE_PROT" in getattr(res, "error", "")
        if res.status:
            for p in self.r.extra:
                self.uc.mem_unmap(p, PAGE)
            self.r.extra = []
            self._build()
        # An access that runs past 4 GiB: Unicorn maps page 0x100000000, x86
        # wraps to address 0, the harness has a separate tail page. Not
        # comparable; the caller skips it.
        res.wrapped = any(p >= 1 << 32 for p in res.pages)
        return res


def _design(d, insns):
    """A divergence that is one of AntBox's documented x87 limits."""
    if not d:
        return None
    names = {i.mnemonic for i in insns}
    fields = {f for f, *_ in d}
    # x87 exception flags (ZE, OE, PE ...) are not modelled; fnstsw ax
    # exposes them in eax's low byte (bits 0-5 and ES, 7)
    if fields == {"eax"} and names & {"fnstsw", "fstsw"}:
        _, want, have = d[0]
        if not (int(want, 16) ^ int(have, 16)) & ~0xBF:
            return "design: x87 exception flags not modelled (fnstsw)"
    # the stack holds doubles: an intermediate past double's exponent range
    # (x*x of 1e200 inside an x87 hypot) becomes inf or 0 where the x87's
    # 15-bit exponent keeps it
    for f, want, have in d:
        if f.startswith("st.") and isinstance(want, float) and isinstance(have, float):
            if (have in (float("inf"), float("-inf"), 0.0) and want == want
                    and want not in (float("inf"), float("-inf"))):
                return "design: x87 intermediate beyond double's range"
    return None


def _byte(addr, changes, s_in):
    if addr in changes:
        return changes[addr]
    for base, buf in s_in.mem.items():
        if base <= addr < base + len(buf):
            return buf[addr - base]
    return 0


def _both_nan(addr, rch, gch, s_in):
    """The float (or double) stored around addr is a NaN on both sides:
    which NaN an operation passes on differs between the x87 and the host's
    SSE (sign, payload), as in compare.py's register checks."""
    for size, exp_mask, frac_mask in ((4, 0x7F800000, 0x007FFFFF),
                                      (8, 0x7FF0000000000000, 0x000FFFFFFFFFFFFF)):
        for a in range(addr - size + 1, addr + 1):      # stores need not be aligned
            r = int.from_bytes(bytes(_byte(a + k, rch, s_in) for k in range(size)), "little")
            g = int.from_bytes(bytes(_byte(a + k, gch, s_in) for k in range(size)), "little")
            if all(v & exp_mask == exp_mask and v & frac_mask for v in (r, g)):
                return True
    return False


def compare_func(ref, got, s_in):
    """Field differences between the reference and the lifted run."""
    out = []
    rs, gs = ref.state, got.state
    if ref.status or got.status:
        if got.status and not ref.status:
            out.append(("fault", ref.status, got.status))
        return out
    for i, r in enumerate(REGS):
        if rs.regs[i] != gs.regs[i]:
            out.append((r, hex(rs.regs[i]), hex(gs.regs[i])))
    if rs.top != gs.top:
        out.append(("x87 TOP", rs.top, gs.top))
    for reg in range(8):
        if (ref.ftag >> (2 * reg)) & 3 == 3:
            continue
        want = f80_to_f64(*ref.f80[reg])
        if not fp_equal(want, gs.fp[reg], 0):
            out.append((f"st.phys{reg}", want, gs.fp[reg]))
    for i in range(8):
        if rs.xmm[i] != gs.xmm[i] and not _nan_lanes_equal(rs.xmm[i], gs.xmm[i]):
            out.append((f"xmm{i}", rs.xmm[i].hex(), gs.xmm[i].hex()))
    if (rs.mxcsr ^ gs.mxcsr) & 0xFFC0:
        out.append(("mxcsr", hex(rs.mxcsr), hex(gs.mxcsr)))
    if ref.changes != got.changes:
        keys = sorted(set(ref.changes) | set(got.changes))
        bad = [k for k in keys if ref.changes.get(k) != got.changes.get(k)]
        bad = [k for k in bad if not _both_nan(k, ref.changes, got.changes, s_in)]
        if bad:
            out.append(("mem", [hex(k) for k in bad[:4]],
                        [(ref.changes.get(k), got.changes.get(k)) for k in bad[:4]]))
    if set(ref.pages) != set(got.pages):
        out.append(("pages", sorted(map(hex, ref.pages)), sorted(map(hex, got.pages))))
    return out


def run(xbe, functions_json, *, n=8, seed=1, max_funcs=200, max_bytes=600,
        jobs=4, opt="-O2", workdir=None, log=print, verbose=False, only=None):
    t0 = time.time()
    rng = random.Random(seed)
    data, lo, flat, mapped = _image_fast(xbe)
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    funcs = json.load(open(functions_json))
    if isinstance(funcs, dict):
        funcs = list(funcs.values())
    cands = select(data, funcs, md, max_bytes=max_bytes)
    rng.shuffle(cands)
    if only:
        cands = [c for c in cands if c[0] in only]
    cands = cands[:max_funcs]
    cands.sort()
    db = {a: {"start": hex(a), "end": e, "_addr": a, "size": e - a} for a, e, _ in cands}
    tr = L.Translation(b"", 0, [], install=False,
                       translator=FunctionTranslator(data, db))
    bodies, live, unimpl = [], [], Counter()
    for a, e, insns in cands:
        try:
            code, un = tr.lift(a, db[a])
        except Exception as ex:          # a lifter crash is a finding
            log(f"  lift crash sub_{a:08X}: {type(ex).__name__}: {ex}")
            continue
        if not code or un:
            for u in un:
                unimpl[u] += 1
            continue
        bodies.append((f"sub_{a:08X}", code))
        live.append((a, e, insns))
    t_lift = time.time() - t0
    tmp = None
    if workdir is None:
        tmp = tempfile.TemporaryDirectory(prefix="difftest-funcs-")
        workdir = tmp.name
    workdir = Path(workdir)
    parts = max(1, min(jobs * 2, len(bodies) // 40 + 1))
    exe, names, rejected = L.build_robust(workdir, bodies, parts=parts, opt=opt,
                                          jobs=jobs, reg_locals=True)
    index_of = {nm: i for i, nm in enumerate(names)}
    t_build = time.time() - t0 - t_lift
    # the Pentium III's reading of 66-prefixed MMX opcodes (ref.pentium3_code)
    from .ref import pentium3_code
    flat = pentium3_code(flat, lo, [i.address for _a, _e, insns in live for i in insns])
    ref = FuncReference(lo, flat, mapped)
    stats = Counter()
    divergent = []
    notes = Counter()
    for a, e, insns in live:
        name = f"sub_{a:08X}"
        if name not in index_of:
            continue
        wins = _ranges(referenced_pages(insns, mapped), MAX_IMAGE_WINDOWS)
        winset = {p for w, size in wins for p in range(w, w + size, PAGE)}
        windows = [(FSTACK, FSTACK_SIZE), (FHEAP, FHEAP_SIZE)] + list(wins)
        # per function, so --only reproduces a run of the whole sweep
        frng = random.Random(f"{seed}:{a:x}")
        states = [make_state(frng, wins, flat, lo) for _ in range(n)]
        got = L.run(exe, workdir, windows, states,
                    [(index_of[name], k) for k in range(n)])
        bad = 0
        example = None
        for s_in, g in zip(states, got):
            r = ref.run(a, s_in)
            stats["runs"] += 1
            if DEBUG and r.status:
                log(f"DBG {a:#x} ref {r.status} int {r.intno} lifted {g.status} "
                    f"{getattr(r, 'error', '')}")
            if r.wrapped:
                notes["sandbox: an access ran past 4 GiB"] += 1
                continue
            if r.sentinel_hit:
                notes["sandbox: wrote the sentinel return page"] += 1
                continue
            if not r.touched <= winset:
                notes["sandbox: reference touched an image page outside the windows"] += 1
                continue
            if g.status == 4:
                # the lifted run hit its alarm: fine only if the reference
                # also ran out of its instruction budget (status 2)
                if r.status == 2:
                    notes["both ran past their budget"] += 1
                    continue
            if r.status == 2 and getattr(r, "error", "").startswith("Invalid memory fetch"):
                # it "returned" to a stack slot that was not the sentinel: a
                # fragment (functions.json splits some functions at a jump
                # target) or a function that pops its caller's frame, which
                # a lifted C function cannot express
                notes["not a whole function: returned elsewhere"] += 1
                continue
            if r.status and not g.status:
                notes["reference faulted, lifted did not (#DE etc.)"] += 1
            d = compare_func(r, g, s_in)
            why = _design(d, insns)
            if why:
                notes[why] += 1
                continue
            if d:
                bad += 1
                if example is None:
                    example = d
                    if verbose:
                        sp = s_in.regs[4] - FSTACK
                        args = struct.unpack("<8I", bytes(s_in.mem[FSTACK][sp:sp + 32]))
                        log(f"  sub_{a:08X} input: " + " ".join(
                            f"{r}={v:08x}" for r, v in zip(REGS, s_in.regs))
                            + " stack " + " ".join(f"{v:08x}" for v in args))
                        log(f"    {d}")
        stats["funcs"] += 1
        if bad:
            divergent.append((a, e, bad, example))
    t_all = time.time() - t0
    if tmp:
        tmp.cleanup()
    log(f"== {xbe}: {len(cands)} leaf functions chosen, {len(bodies)} lifted whole "
        f"({sum(unimpl.values())} with RECOMP_UNIMPL), {len(rejected)} uncompilable, "
        f"{stats['funcs']} run x {n} states = {stats['runs']} runs, "
        f"{len(divergent)} divergent")
    log(f"time: lift {t_lift:.1f}s, build {t_build:.1f}s, total {t_all:.1f}s")
    for k, v in notes.most_common():
        log(f"  note: {k}: {v}")
    for u, v in unimpl.most_common(8):
        log(f"  unimplemented in candidates: {u}: {v}")
    for a, e, bad, ex in divergent:
        log(f"DIVERGES sub_{a:08X} ({e - a} bytes): {bad}/{n} runs; e.g. {ex[:4]}")
    return divergent, stats


def main(argv):
    import argparse
    ap = argparse.ArgumentParser(prog="python -m tools.difftest funcs")
    ap.add_argument("xbe")
    ap.add_argument("functions_json")
    ap.add_argument("-n", type=int, default=8, help="states per function")
    ap.add_argument("--max", type=int, default=200, help="functions to run")
    ap.add_argument("--max-bytes", type=int, default=600)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("-j", type=int, default=4)
    ap.add_argument("--opt", default="-O2")
    ap.add_argument("--workdir")
    ap.add_argument("--only", action="append", default=[],
                    help="function start (hex), repeatable")
    ap.add_argument("-v", action="store_true", help="print each divergence's input")
    a = ap.parse_args(argv)
    divergent, _ = run(a.xbe, a.functions_json, n=a.n, seed=a.seed,
                       max_funcs=a.max, max_bytes=a.max_bytes, jobs=a.j,
                       opt=a.opt, workdir=a.workdir, verbose=a.v,
                       only={int(x, 16) for x in a.only} or None)
    return 1 if divergent else 0

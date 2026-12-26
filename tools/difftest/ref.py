"""The reference: run guest bytes in Unicorn from a State.

Unicorn is QEMU's TCG x86 in a library. It is used here only as a test
oracle, never linked into or shipped with AntBox (see NOTICE).
"""
import bisect
from dataclasses import dataclass, field

from .machine import State, f64_to_f80, f80_to_f64, REGS

try:
    from unicorn import (Uc, UcError, UC_ARCH_X86, UC_MODE_32, UC_HOOK_INTR,
                         UC_HOOK_MEM_UNMAPPED, UC_PROT_ALL)
    from unicorn import x86_const as X
    HAVE_UNICORN = True
except ImportError:          # pragma: no cover - the tests skip instead
    HAVE_UNICORN = False

PAGE = 0x1000


def pentium3_code(code, base, starts=None):
    """`code` as the Xbox's Pentium III runs it, for a reference CPU with SSE2.

    Unicorn reads a 66-prefixed MMX opcode as SSE2 (or, 66 0F 77, as no
    instruction); the Pentium III has no SSE2 and runs the MMX instruction,
    ignoring the prefix (L133, tools/recomp/pentium3.py; the lifter decodes
    it the same way). Each such instruction's prefixes become a NOP for
    every 66 followed by the other prefixes: same length, so every address,
    branch and step boundary stays where it was. `starts`: the instruction
    addresses, when known (a game function's); otherwise `code` is decoded
    linearly from `base` (difftest's snippet images are code only).
    """
    from tools.recomp.pentium3 import opsize_as_nops
    code = bytes(code)
    out = bytearray(code)
    if starts is None:
        starts = _linear_starts(code, base)
    offs = sorted({a - base for a in starts if 0 <= a - base < len(code)})
    ranges = [(off, off + _size_at(code, off)) for off in offs]
    rewrites = {}
    for off in offs:
        pre = opsize_as_nops(code[off:off + 15])
        if pre is not None:
            rewrites[off] = pre
    # A rewrite that touches bytes another start decodes differently (a start
    # inside its prefixes, or an instruction around it from another entry
    # path) has no single right answer: it is left as it is, so the function
    # shows up as divergent rather than run one way silently.
    for off, pre in rewrites.items():
        lo, hi = off, off + len(pre)
        if any(s != off and s < hi and e > lo for s, e in ranges):
            continue
        out[off:off + len(pre)] = pre            # the prefixes only
    return bytes(out)


def _size_at(code, off):
    """The length of the instruction at code[off], read the Pentium III way
    (66 0F 77 is emms); 1 for bytes that are no instruction."""
    from capstone import Cs, CS_ARCH_X86, CS_MODE_32
    from tools.recomp.pentium3 import mmx_without_opsize
    global _MD
    if _MD is None:
        _MD = Cs(CS_ARCH_X86, CS_MODE_32)
    raw = code[off:off + 15]
    ins = next(_MD.disasm_lite(raw, 0, 1), None)
    if ins is not None:
        return ins[1]
    plain = mmx_without_opsize(raw)
    ins = next(_MD.disasm_lite(plain, 0, 1), None) if plain else None
    return ins[1] + len(raw) - len(plain) if ins is not None else 1


_MD = None


def _linear_starts(code, base):
    """Instruction starts of a linear decode of `code`. Where Capstone stops,
    an encoding only the Pentium III reading makes an instruction (66 0F 77)
    is one; any other rejected bytes are stepped over whole: one with LOCK,
    F2 or F3 on an otherwise valid instruction (lock 66 paddb) by its length
    without them (67 kept, so the displacement is measured right), anything
    else with its prefix run, so a prefix inside it never starts one."""
    from capstone import Cs, CS_ARCH_X86, CS_MODE_32
    from tools.recomp.pentium3 import LEGACY_PREFIXES, mmx_without_opsize
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    code = bytes(code)
    starts = []
    off = 0
    while off < len(code):
        end = off
        for addr, size, _m, _o in md.disasm_lite(code[off:], base + off):
            starts.append(addr)
            end = addr - base + size
        if end >= len(code):
            break
        raw = code[end:end + 15]
        plain = mmx_without_opsize(raw)
        alt = next(md.disasm_lite(plain, 0, 1), None) if plain else None
        if alt is not None:
            starts.append(base + end)
            off = end + alt[1] + len(raw) - len(plain)
            continue
        j = end
        while j < len(code) and code[j] in LEGACY_PREFIXES:
            j += 1
        bare = bytes(b for b in code[end:j] if b not in (0xF0, 0xF2, 0xF3)) + code[j:j + 15]
        ins = next(md.disasm_lite(bare, 0, 1), None) if j > end else None
        if ins is not None:
            off = end + ins[1] + (j - end) - (len(bare) - len(code[j:j + 15]))
        else:
            off = max(j, end + 1)
    return starts


@dataclass
class RefResult:
    status: int                       # 0 ran to the end, 1 #DE, 2 other fault
    state: State = None
    f80: list = field(default_factory=list)    # physical regs as (m, se)
    ftag: int = 0xFFFF
    changes: dict = field(default_factory=dict)  # addr -> byte written
    pages: set = field(default_factory=set)      # pages mapped on demand
    intno: int = -1
    insns: int = 0


class Reference:
    """One Unicorn instance with the code image mapped once; windows and
    on-demand pages are reset between runs."""

    def __init__(self, code_base, code, windows):
        self.code_base = code_base
        self.code = pentium3_code(code, code_base)
        self.windows = tuple(windows)
        self.uc = Uc(UC_ARCH_X86, UC_MODE_32)
        size = (len(self.code) + PAGE - 1) & ~(PAGE - 1)
        self.uc.mem_map(code_base, max(size, PAGE), UC_PROT_ALL)
        self.uc.mem_write(code_base, self.code)
        for addr, wsize in self.windows:
            lo = addr & ~(PAGE - 1)
            hi = (addr + wsize + PAGE - 1) & ~(PAGE - 1)
            self.uc.mem_map(lo, hi - lo, UC_PROT_ALL)
        self.extra = []
        self.uc.hook_add(UC_HOOK_MEM_UNMAPPED, self._unmapped)
        self.uc.hook_add(UC_HOOK_INTR, self._intr)
        self._intno = -1

    def _unmapped(self, uc, access, addr, size, value, user):
        mapped = False
        for page in {addr & ~(PAGE - 1), (addr + size - 1) & ~(PAGE - 1)}:
            if page in self.extra:
                continue
            if len(self.extra) >= 64:
                return False
            uc.mem_map(page, PAGE, UC_PROT_ALL)
            self.extra.append(page)
            mapped = True
        return mapped

    def _intr(self, uc, intno, user):
        self._intno = intno
        uc.emu_stop()

    def _set_state(self, s):
        uc = self.uc
        for i, r in enumerate(REGS):
            uc.reg_write(getattr(X, "UC_X86_REG_" + r.upper()), s.regs[i])
        uc.reg_write(X.UC_X86_REG_EFLAGS, s.eflags)
        uc.reg_write(X.UC_X86_REG_FPCW, s.fcw)
        uc.reg_write(X.UC_X86_REG_FPSW, s.fsw)
        tag = 0
        depth = s.depth()
        for reg in range(8):
            live = depth and reg >= s.top
            tag |= (0 if live else 3) << (2 * reg)
        for reg in range(8):
            uc.reg_write(X.UC_X86_REG_FP0 + reg, f64_to_f80(s.fp[reg]))
        uc.reg_write(X.UC_X86_REG_FPTAG, tag)
        uc.reg_write(X.UC_X86_REG_MXCSR, s.mxcsr)
        for i in range(8):
            uc.reg_write(X.UC_X86_REG_XMM0 + i,
                         int.from_bytes(s.xmm[i], "little"))

    def _set_mmx(self, s):
        # MMX aliases the x87 registers' mantissas; written after the x87
        # file, so only for forms that ask for it.
        # (UC_X86_REG_MM0.. are deprecated no-ops in Unicorn 2.1: write the
        # mantissa as an MMX write leaves it, exponent all ones.)
        for i in range(8):
            self.uc.reg_write(X.UC_X86_REG_FP0 + i, (s.mm[i], 0xFFFF))

    def _reset(self, s, mmx):
        uc = self.uc
        for page in self.extra:
            uc.mem_unmap(page, PAGE)
        self.extra = []
        for addr, size in self.windows:
            uc.mem_write(addr, bytes(s.mem[addr]))
        self._set_state(s)
        if mmx:
            self._set_mmx(s)
        self._intno = -1

    def _go(self, start, end, max_insns):
        """Run start..end; (status, error text)."""
        status = 0
        err = ""
        try:
            self.uc.emu_start(start, end, count=max_insns)
        except UcError as ex:
            status = 2
            err = str(ex)
        eip = self.uc.reg_read(X.UC_X86_REG_EIP)
        if self._intno >= 0:
            status = 1 if self._intno == 0 else 2
        elif status == 0 and eip != end:
            status = 2
        return status, err

    def snapshot(self):
        """The machine now, as (State with the windows' bytes, f80, ftag)."""
        uc = self.uc
        out = State()
        out.regs = [uc.reg_read(getattr(X, "UC_X86_REG_" + r.upper()))
                    for r in REGS]
        out.eflags = uc.reg_read(X.UC_X86_REG_EFLAGS)
        out.fcw = uc.reg_read(X.UC_X86_REG_FPCW)
        out.fsw = uc.reg_read(X.UC_X86_REG_FPSW)
        out.mxcsr = uc.reg_read(X.UC_X86_REG_MXCSR)
        f80 = [uc.reg_read(X.UC_X86_REG_FP0 + i) for i in range(8)]
        out.fp = [f80_to_f64(m, se) for m, se in f80]
        out.xmm = [uc.reg_read(X.UC_X86_REG_XMM0 + i).to_bytes(16, "little")
                   for i in range(8)]
        out.mm = [m for m, _ in f80]
        out.mem = {addr: bytearray(uc.mem_read(addr, size))
                   for addr, size in self.windows}
        return out, f80, uc.reg_read(X.UC_X86_REG_FPTAG)

    def _result(self, s, status, err):
        uc = self.uc
        out, f80, ftag = self.snapshot()
        res = RefResult(status, out, f80, ftag, intno=self._intno)
        res.error = err
        for addr, size in self.windows:
            now = out.mem[addr]
            was = s.mem[addr]
            if now != was:
                for k in range(size):
                    if now[k] != was[k]:
                        res.changes[addr + k] = now[k]
        out.mem = {}
        for page in self.extra:
            data = uc.mem_read(page, PAGE)
            if any(data):
                for k, v in enumerate(data):
                    if v:
                        res.changes[page + k] = v
        res.pages = set(self.extra)
        return res

    def run(self, start, end, s, *, mmx=False, max_insns=100000):
        self._reset(s, mmx)
        status, err = self._go(start, end, max_insns)
        return self._result(s, status, err)

    def run_steps(self, start, bounds, end, s, *, mmx=False, max_insns=100000,
                  at_bound=None):
        """Run a sequence start..end stopping at each address in bounds (the
        end of each step). at_bound(k, self) is called after step k (it may
        read a snapshot or change the machine: seq.py's perturbations).
        Returns (RefResult, index of the step that faulted or None)."""
        if at_bound is None:
            return self.run(start, end, s, mmx=mmx, max_insns=max_insns), None
        self._reset(s, mmx)
        pc = start
        for k, b in enumerate(bounds):
            # QEMU builds the stop at `until` into the translated block: a
            # block cached from a run with another stop address runs past
            # this one (a jcc landing on a step boundary then went on through
            # the observers and the ret). Drop the snippet's blocks each time.
            self._flush(start, end)
            status, err = self._go(pc, b, max_insns)
            if status:
                return self._result(s, status, err), k
            if at_bound is not None:
                at_bound(k, self)
            pc = b
        self._flush(start, end)
        status, err = (0, "") if pc == end else self._go(pc, end, max_insns)
        self._flush(start, end)
        return self._result(s, status, err), None

    def _flush(self, start, end):
        try:
            self.uc.ctl_remove_cache(start, end + 16)
        except AttributeError:          # older bindings
            self.uc.ctl_flush_tb()

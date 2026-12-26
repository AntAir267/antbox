"""The instruction forms the difftest runs, with what the architecture leaves
undefined for each.

A Form is the bytes under test plus three hooks:

  prep(state, rng)       make a random state fit the form: point the
                         registers a memory operand uses into the data window,
                         pick a shift count, keep a rep count short, give the
                         x87 stack the depth the form needs
  mask(state_in, ref)    what not to compare for this input (a Mask): flags
                         and results the Intel SDM calls undefined, and the
                         documented limits of AntBox's model (see MASKS.md
                         notes in README and the comments here)
  obs                    which observation chains to append (OBSERVERS)

Undefined-flag rules are from the Intel SDM vol. 2 (instruction reference),
the "Flags Affected" section of each instruction; they are cited per family
below.
"""
import struct
from dataclasses import dataclass, field

from . import encode as E
from .encode import Mem, op, imm8, imm16, imm32, modrm
from .machine import (CF, PF, AF, ZF, SF, OF, DF, ARITH, DATA, DATA_SIZE,
                      STACK, STACK_SIZE, OUT)
from . import values as V

# AF is never compared: AntBox does not model it (no lifted instruction
# computes it; pushfd reports the AF of the last popfd image). The only
# readers are the BCD adjusts (daa/das/aaa/aas, which the lifter does not
# lift) and pushfd/lahf images. Documented in README.
ALWAYS_MASKED = AF

# Condition codes in opcode order, and the flags each one reads.
CC = ("o", "no", "b", "ae", "e", "ne", "be", "a",
      "s", "ns", "p", "np", "l", "ge", "le", "g")
CC_READS = (OF, OF, CF, CF, ZF, ZF, CF | ZF, CF | ZF,
            SF, SF, PF, PF, SF | OF, SF | OF, ZF | SF | OF, ZF | SF | OF)


@dataclass
class Mask:
    flags: int = 0            # EFLAGS bits not compared
    regs: dict = field(default_factory=dict)   # reg index -> bits not compared
    xmm: dict = field(default_factory=dict)    # xmm index -> lane kind/tol
    fp_tol: int = 0           # ulps allowed on x87 values
    fp_abs: float = 0.0       # and an absolute error allowed besides
    fp_skip: bool = False     # don't compare the x87 file at all
    fsw_mask: int = 0         # status-word bits not compared
    mem: set = field(default_factory=set)      # addresses not compared
    skip: str = ""            # whole case not compared (the reason)
    note: str = ""            # a design-limit tolerance was applied

    def merge(self, other):
        if other is None:
            return self
        self.flags |= other.flags
        for k, v in other.regs.items():
            self.regs[k] = self.regs.get(k, 0) | v
        self.xmm.update(other.xmm)
        self.fp_tol = (min if self.fp_tol < 0 or other.fp_tol < 0 else max)(
            self.fp_tol, other.fp_tol)
        self.fp_abs = max(self.fp_abs, other.fp_abs)
        self.fp_skip = self.fp_skip or other.fp_skip
        self.fsw_mask |= other.fsw_mask
        self.mem |= other.mem
        self.skip = self.skip or other.skip
        self.note = self.note or other.note
        return self


@dataclass
class Form:
    name: str
    code: bytes
    group: str
    undef: int = 0                  # flags the SDM leaves undefined, always
    mask: object = None             # (state_in, ref) -> Mask or None
    prep: object = None             # (state, rng) -> None
    obs: tuple = ("flags",)
    x87: object = None              # (need, push): stack depth bounds
    sse: bool = False
    mmx: bool = False
    fp_rc: bool = False             # honours the x87 RC (fist, frndint)
    sse_rc: bool = False            # honours MXCSR.RC (cvt*2si)
    sse_arith: str = ""             # "ss"/"ps"/"sd"/"pd": result lanes
    approx: str = ""                # "rcp" or "rsqrt": P3 table, not exact
    weight: float = 1.0             # relative share of states

    def all_masks(self, s_in, ref):
        m = Mask(flags=self.undef | ALWAYS_MASKED)
        if self.mask:
            m.merge(self.mask(s_in, ref))
        return m


FORMS = []


def add(*a, **k):
    f = Form(*a, **k)
    FORMS.append(f)
    return f


# ---- prep helpers -----------------------------------------------------------

def chain(*fns):
    fns = [f for f in fns if f]

    def run(s, rng):
        for f in fns:
            f(s, rng)
    return run


def pin(reg, lo=0x100, hi=0xE00, align=1, window=DATA):
    """Point reg into a window so [reg+disp] stays mapped."""
    def run(s, rng):
        s.regs[reg] = window + (rng.randrange(lo, hi) & ~(align - 1))
    return run


def small(reg, lo=0, hi=64):
    def run(s, rng):
        s.regs[reg] = rng.randrange(lo, hi)
    return run


def setreg(reg, pool, keep_high=False):
    def run(s, rng):
        v = rng.choice(pool)
        if keep_high:
            s.regs[reg] = (s.regs[reg] & ~0xFF) | (v & 0xFF)
        else:
            s.regs[reg] = v
    return run


def mem_operands(m):
    """prep for a Mem operand: base into the data window, index small."""
    steps = []
    if m is None or not isinstance(m, Mem):
        return None
    if m.base is not None:
        steps.append(pin(m.base, 0x200, 0x800, 1))
    if m.index is not None:
        steps.append(small(m.index, 0, 64))
    return chain(*steps)


def cc_mask(undef):
    """setcc/jcc/cmov conditions reading an undefined flag are skipped by
    the comparison (compare.py masks the observer bytes)."""
    return undef


# ---- integer ALU ------------------------------------------------------------
# SDM: ADD/ADC/SUB/SBB/CMP/NEG set OF SF ZF AF CF PF per the result; AND/OR/
# XOR/TEST clear OF and CF, set SF ZF PF, and leave AF undefined.

ALU = ("add", "or", "adc", "sbb", "and", "sub", "xor", "cmp")
LOGIC = {"and", "or", "xor"}

MB = Mem(E.EBX, None, 1, 0x10)          # [ebx+0x10]
MSIB = Mem(E.ESI, E.ECX, 4, -0x40)      # [esi+ecx*4-0x40]
MABS = Mem(disp=DATA + 0x300)           # [abs32]
MESP = Mem(E.ESP, None, 1, 8)           # [esp+8]
MEBP = Mem(E.EBP, None, 1, -8)          # [ebp-8]

IMM8S = (0, 1, 2, 0x7F, 0x80, 0xFF, 0x40, 0x0F)
IMM32S = (0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x12345678, 0x0000FFFF,
          0xFFFF8000)


def _alu():
    for i, name in enumerate(ALU):
        undef = AF if name in LOGIC else 0
        obs = ("flags", "cond", "jcc", "fuse")
        base = i * 8
        # register forms
        add(f"{name} ecx,edx", op(base + 1, E.EDX, E.ECX), "alu", undef, obs=obs)
        add(f"{name} eax,eax", op(base + 1, E.EAX, E.EAX), "alu", undef, obs=obs)
        add(f"{name} esi,edi(r,rm)", op(base + 3, E.ESI, E.EDI), "alu", undef, obs=obs)
        add(f"{name} ebp,ebx", op(base + 1, E.EBX, E.EBP), "alu", undef, obs=obs)
        add(f"{name} cx,dx", op(base + 1, E.EDX, E.ECX, p66=True), "alu", undef, obs=obs)
        add(f"{name} cl,dh", op(base + 0, 6, 1), "alu", undef, obs=obs)
        add(f"{name} ah,bl", op(base + 0, 3, 4), "alu", undef, obs=obs)
        add(f"{name} bh,bh", op(base + 2, 7, 7), "alu", undef, obs=obs)
        for v in IMM32S:
            add(f"{name} edx,{v:#x}", op(0x81, i, E.EDX, tail=imm32(v)), "alu", undef, obs=obs)
        for v in (0, 1, 0x7F, 0x80, 0xFF):
            add(f"{name} esi,imm8 {v:#x}", op(0x83, i, E.ESI, tail=imm8(v)), "alu", undef, obs=obs)
            add(f"{name} di,imm8 {v:#x}", op(0x83, i, E.EDI, p66=True, tail=imm8(v)), "alu", undef, obs=obs)
            add(f"{name} bl,{v:#x}", op(0x80, i, E.EBX, tail=imm8(v)), "alu", undef, obs=obs)
            add(f"{name} ch,{v:#x}", op(0x80, i, 5, tail=imm8(v)), "alu", undef, obs=obs)
        add(f"{name} eax,imm32", bytes([base + 5]) + imm32(0x80000001), "alu", undef, obs=obs)
        add(f"{name} al,imm8", bytes([base + 4]) + imm8(0x81), "alu", undef, obs=obs)
        add(f"{name} ax,imm16", b"\x66" + bytes([base + 5]) + imm16(0x8001), "alu", undef, obs=obs)
        # memory forms
        for m, mname in ((MB, "[ebx+10]"), (MSIB, "[esi+ecx*4-40]"), (MABS, "[abs]")):
            p = mem_operands(m)
            add(f"{name} {mname},eax", op(base + 1, E.EAX, m), "alu-mem", undef, prep=p, obs=obs)
            add(f"{name} edx,{mname}", op(base + 3, E.EDX, m), "alu-mem", undef, prep=p, obs=obs)
        p = mem_operands(MB)
        add(f"{name} byte [ebx+10],cl", op(base + 0, E.ECX, MB), "alu-mem", undef, prep=p, obs=obs)
        add(f"{name} word [ebx+10],dx", op(base + 1, E.EDX, MB, p66=True), "alu-mem", undef, prep=p, obs=obs)
        add(f"{name} dword [ebx+10],imm8", op(0x83, i, MB, tail=imm8(0xF0)), "alu-mem", undef, prep=p, obs=obs)
        add(f"{name} dword [ebx+10],imm32", op(0x81, i, MB, tail=imm32(0x7FFFFFFF)), "alu-mem", undef, prep=p, obs=obs)
        add(f"{name} byte [ebx+10],imm8", op(0x80, i, MB, tail=imm8(0x80)), "alu-mem", undef, prep=p, obs=obs)
        add(f"{name} dword [esp+8],imm8", op(0x83, i, MESP, tail=imm8(1)), "alu-mem", undef, obs=obs)
    # The stack adjustments every function has.
    add("add esp,0x10", op(0x83, 0, E.ESP, tail=imm8(0x10)), "alu", obs=("flags",))
    add("sub esp,0x10", op(0x83, 5, E.ESP, tail=imm8(0x10)), "alu", obs=("flags",))
    add("sub esp,0x200", op(0x81, 5, E.ESP, tail=imm32(0x200)), "alu", obs=("flags",))


def _incdec():
    obs = ("flags", "cond", "jcc", "fuse")
    for n, sub in (("inc", 0), ("dec", 1)):
        for r in (E.EAX, E.EBP, E.EDI):
            add(f"{n} {E.R32[r]}", bytes([0x40 + 8 * sub + r]), "incdec", obs=obs)
        add(f"{n} cx", b"\x66" + bytes([0x40 + 8 * sub + E.ECX]), "incdec", obs=obs)
        add(f"{n} dl", op(0xFE, sub, E.EDX), "incdec", obs=obs)
        add(f"{n} bh", op(0xFE, sub, 7), "incdec", obs=obs)
        add(f"{n} dword [ebx+10]", op(0xFF, sub, MB), "incdec", prep=mem_operands(MB), obs=obs)
        add(f"{n} byte [esi+ecx*4-40]", op(0xFE, sub, MSIB), "incdec", prep=mem_operands(MSIB), obs=obs)
        add(f"{n} word [ebx+10]", op(0xFF, sub, MB, p66=True), "incdec", prep=mem_operands(MB), obs=obs)


def _unary():
    obs = ("flags", "cond", "jcc", "fuse")
    for n, sub in (("not", 2), ("neg", 3)):
        o = obs if n == "neg" else ("flags",)
        add(f"{n} ecx", op(0xF7, sub, E.ECX), "unary", obs=o)
        add(f"{n} si", op(0xF7, sub, E.ESI, p66=True), "unary", obs=o)
        add(f"{n} al", op(0xF6, sub, E.EAX), "unary", obs=o)
        add(f"{n} dh", op(0xF6, sub, 6), "unary", obs=o)
        add(f"{n} dword [ebx+10]", op(0xF7, sub, MB), "unary", prep=mem_operands(MB), obs=o)
        add(f"{n} byte [ebx+10]", op(0xF6, sub, MB), "unary", prep=mem_operands(MB), obs=o)


def _test():
    obs = ("flags", "cond", "jcc", "fuse")
    add("test ecx,edx", op(0x85, E.EDX, E.ECX), "test", AF, obs=obs)
    add("test eax,eax", op(0x85, E.EAX, E.EAX), "test", AF, obs=obs)
    add("test cl,cl", op(0x84, E.ECX, E.ECX), "test", AF, obs=obs)
    add("test ah,dl", op(0x84, E.EDX, 4), "test", AF, obs=obs)
    add("test di,si", op(0x85, E.ESI, E.EDI, p66=True), "test", AF, obs=obs)
    for v in (1, 0x80, 0xFF, 0x80000000, 0x7FFFFFFF):
        add(f"test eax,{v:#x}", b"\xA9" + imm32(v), "test", AF, obs=obs)
        add(f"test ebx,{v:#x}", op(0xF7, 0, E.EBX, tail=imm32(v)), "test", AF, obs=obs)
    for v in (1, 0x80, 0x44, 0x05, 0x41):
        add(f"test al,{v:#x}", b"\xA8" + imm8(v), "test", AF, obs=obs)
        add(f"test ah,{v:#x}", op(0xF6, 0, 4, tail=imm8(v)), "test", AF, obs=obs)
    add("test [ebx+10],ecx", op(0x85, E.ECX, MB), "test", AF, prep=mem_operands(MB), obs=obs)
    add("test byte [ebx+10],0x20", op(0xF6, 0, MB, tail=imm8(0x20)), "test", AF, prep=mem_operands(MB), obs=obs)
    add("test word [ebx+10],0x8001", op(0xF7, 0, MB, p66=True, tail=imm16(0x8001)), "test", AF, prep=mem_operands(MB), obs=obs)


# ---- multiply / divide -----------------------------------------------------
# SDM MUL/IMUL: CF and OF defined; SF ZF AF PF undefined. DIV/IDIV: all six
# undefined; #DE on a zero divisor or a quotient that does not fit.

MUL_UNDEF = SF | ZF | AF | PF
DIV_UNDEF = ARITH


def _divprep(width, signed, divisor_reg, divisor_hi=False):
    def run(s, rng):
        # mostly quotients that fit; sometimes zero divisors and overflows
        roll = rng.random()
        mask = (1 << width) - 1
        if divisor_reg is None:
            d = None
        else:
            d = s.regs[divisor_reg] >> (8 if divisor_hi else 0) & mask
        if roll < 0.08 and divisor_reg is not None:
            if divisor_hi:
                s.regs[divisor_reg] &= ~0xFF00
            else:
                s.regs[divisor_reg] &= ~mask
            return
        if roll < 0.15:
            return          # whatever the state holds: often #DE
        if d == 0 or d is None:
            return
        if width == 8:
            # dividend ax: keep ah < divisor (unsigned) so it fits
            hi = rng.randrange(0, d) if not signed else rng.randrange(0, max(1, d // 2))
            s.regs[0] = (s.regs[0] & ~0xFF00) | (hi << 8)
        elif width == 16:
            hi = rng.randrange(0, d) if not signed else rng.randrange(0, max(1, d // 2))
            s.regs[2] = (s.regs[2] & ~0xFFFF) | hi
        else:
            if signed:
                sd = d - (1 << 32) if d & 0x80000000 else d
                a = rng.randrange(-abs(sd) * 0x7FFFFFFF // 2, abs(sd) * 0x7FFFFFFF // 2 + 1)
                a &= (1 << 64) - 1
                s.regs[0] = a & 0xFFFFFFFF
                s.regs[2] = a >> 32
            else:
                s.regs[2] = rng.randrange(0, d)
    return run


def _muldiv():
    obs = ("flags", "cond", "fuse")
    for n, sub in (("mul", 4), ("imul", 5)):
        add(f"{n} ecx", op(0xF7, sub, E.ECX), "mul", MUL_UNDEF, obs=obs)
        add(f"{n} bx", op(0xF7, sub, E.EBX, p66=True), "mul", MUL_UNDEF, obs=obs)
        add(f"{n} dl", op(0xF6, sub, E.EDX), "mul", MUL_UNDEF, obs=obs)
        add(f"{n} ah", op(0xF6, sub, 4), "mul", MUL_UNDEF, obs=obs)
        add(f"{n} dword [ebx+10]", op(0xF7, sub, MB), "mul", MUL_UNDEF, prep=mem_operands(MB), obs=obs)
        add(f"{n} byte [ebx+10]", op(0xF6, sub, MB), "mul", MUL_UNDEF, prep=mem_operands(MB), obs=obs)
    add("imul esi,edi", op(b"\x0f\xaf", E.ESI, E.EDI), "mul", MUL_UNDEF, obs=obs)
    add("imul eax,eax", op(b"\x0f\xaf", E.EAX, E.EAX), "mul", MUL_UNDEF, obs=obs)
    add("imul cx,dx", op(b"\x0f\xaf", E.ECX, E.EDX, p66=True), "mul", MUL_UNDEF, obs=obs)
    add("imul edx,[ebx+10]", op(b"\x0f\xaf", E.EDX, MB), "mul", MUL_UNDEF, prep=mem_operands(MB), obs=obs)
    for v in (3, 0x7FFFFFFF, 0xFFFFFFFF, 0x10000, 0x80000000):
        add(f"imul ecx,ebx,{v:#x}", op(0x69, E.ECX, E.EBX, tail=imm32(v)), "mul", MUL_UNDEF, obs=obs)
    for v in (3, 0x7F, 0x80, 0xFF):
        add(f"imul edi,esi,imm8 {v:#x}", op(0x6B, E.EDI, E.ESI, tail=imm8(v)), "mul", MUL_UNDEF, obs=obs)
        add(f"imul ax,bx,imm8 {v:#x}", op(0x6B, E.EAX, E.EBX, p66=True, tail=imm8(v)), "mul", MUL_UNDEF, obs=obs)
    add("imul eax,[ebx+10],0x64", op(0x69, E.EAX, MB, tail=imm32(100)), "mul", MUL_UNDEF, prep=mem_operands(MB), obs=obs)
    for n, sub, signed in (("div", 6, False), ("idiv", 7, True)):
        add(f"{n} ecx", op(0xF7, sub, E.ECX), "div", DIV_UNDEF,
            prep=_divprep(32, signed, E.ECX), obs=("flags",))
        add(f"{n} ebx(edx:eax)", op(0xF7, sub, E.EBX), "div", DIV_UNDEF,
            prep=_divprep(32, signed, E.EBX), obs=("flags",))
        add(f"{n} si", op(0xF7, sub, E.ESI, p66=True), "div", DIV_UNDEF,
            prep=_divprep(16, signed, E.ESI), obs=("flags",))
        add(f"{n} cl", op(0xF6, sub, E.ECX), "div", DIV_UNDEF,
            prep=_divprep(8, signed, E.ECX), obs=("flags",))
        add(f"{n} bh", op(0xF6, sub, 7), "div", DIV_UNDEF,
            prep=_divprep(8, signed, E.EBX, divisor_hi=True), obs=("flags",))
        add(f"{n} dword [ebx+10]", op(0xF7, sub, MB), "div", DIV_UNDEF,
            prep=mem_operands(MB), obs=("flags",))
    add("cdq", b"\x99", "conv")
    add("cwd", b"\x66\x99", "conv")
    add("cwde", b"\x98", "conv")
    add("cbw", b"\x66\x98", "conv")


# ---- shifts and rotates ----------------------------------------------------
# SDM SAL/SAR/SHL/SHR: count masked to 5 bits; a masked count of 0 changes no
# flags. OF is defined only for 1-bit shifts; AF is undefined for a non-zero
# count; CF is undefined for SHL/SHR when the count >= the operand size.
# ROL/ROR/RCL/RCR: count masked to 5 bits (RCL/RCR then mod 9/17 at 8/16
# bits; ROL/ROR mod 8/16); OF defined only for 1-bit rotates; SF ZF AF PF
# unaffected. SHLD/SHRD: count masked to 5 bits, 0 changes nothing; OF only
# for count 1; AF undefined; count > operand size (16-bit forms): the result
# and all flags undefined.

SHIFTS = ("rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar")
COUNTS = (0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 0x41, 0xFF)


def shift_mask(kind, width, count, reg=None):
    c = count & 31
    m = Mask()
    if c == 0:
        return m
    if kind in ("shl", "shr", "sal", "sar"):
        m.flags |= AF
        if c != 1:
            m.flags |= OF
        if kind != "sar" and c >= width:
            m.flags |= CF
    elif kind in ("rol", "ror", "rcl", "rcr"):
        if c != 1:
            m.flags |= OF
    return m


def _count_of(s_in, src):
    if src == "cl":
        return s_in.regs[E.ECX] & 0xFF
    return src


def _shifts():
    obs = ("flags", "cond", "jcc")
    for sub, kind in enumerate(SHIFTS):
        if kind == "sal":
            continue     # the same encoding as shl in capstone's eyes (/6 is undocumented)
        for width, reg, rname in ((32, E.EDX, "edx"), (16, E.ESI, "si"),
                                  (8, E.EBX, "bl"), (8, 4, "ah")):
            p66 = width == 16
            opc_1, opc_cl, opc_i = ((0xD0, 0xD2, 0xC0) if width == 8 else
                                    (0xD1, 0xD3, 0xC1))
            add(f"{kind} {rname},1", op(opc_1, sub, reg, p66=p66), "shift",
                mask=lambda s, r, k=kind, w=width: shift_mask(k, w, 1), obs=obs)
            add(f"{kind} {rname},cl", op(opc_cl, sub, reg, p66=p66), "shift",
                mask=lambda s, r, k=kind, w=width: shift_mask(k, w, s.regs[E.ECX] & 0xFF),
                prep=setreg(E.ECX, COUNTS, keep_high=True), obs=obs)
            for c in (0, 1, 4, 8, 16, 31) if width != 32 else (0, 1, 2, 5, 16, 31):
                add(f"{kind} {rname},{c}", op(opc_i, sub, reg, p66=p66, tail=imm8(c)),
                    "shift", mask=lambda s, r, k=kind, w=width, c=c: shift_mask(k, w, c),
                    obs=obs)
        add(f"{kind} dword [ebx+10],cl", op(0xD3, sub, MB), "shift",
            mask=lambda s, r, k=kind: shift_mask(k, 32, s.regs[E.ECX] & 0xFF),
            prep=chain(mem_operands(MB), setreg(E.ECX, COUNTS, keep_high=True)), obs=obs)
        add(f"{kind} byte [ebx+10],3", op(0xC0, sub, MB, tail=imm8(3)), "shift",
            mask=lambda s, r, k=kind: shift_mask(k, 8, 3), prep=mem_operands(MB), obs=obs)
    for name, opi, opc in (("shld", b"\x0f\xa4", b"\x0f\xa5"),
                           ("shrd", b"\x0f\xac", b"\x0f\xad")):
        def dmask(s, r, width, cnt, regs=None):
            c = cnt & 31
            m = Mask()
            if c == 0:
                return m
            m.flags |= AF
            if c != 1:
                m.flags |= OF
            if c > width:
                m.flags |= ARITH
                if regs is not None:
                    m.regs[regs] = 0xFFFF
            return m
        add(f"{name} eax,edx,cl", op(opc, E.EDX, E.EAX), "dshift",
            mask=lambda s, r: dmask(s, r, 32, s.regs[E.ECX] & 0xFF),
            prep=setreg(E.ECX, COUNTS, keep_high=True), obs=obs)
        add(f"{name} ax,dx,cl", op(opc, E.EDX, E.EAX, p66=True), "dshift",
            mask=lambda s, r: dmask(s, r, 16, s.regs[E.ECX] & 0xFF, E.EAX),
            prep=setreg(E.ECX, COUNTS, keep_high=True), obs=obs)
        for c in (0, 1, 7, 16, 31):
            add(f"{name} esi,edi,{c}", op(opi, E.EDI, E.ESI, tail=imm8(c)), "dshift",
                mask=lambda s, r, c=c: dmask(s, r, 32, c), obs=obs)
        add(f"{name} [ebx+10],ecx,cl", op(opc, E.ECX, MB), "dshift",
            mask=lambda s, r: dmask(s, r, 32, s.regs[E.ECX] & 0xFF),
            prep=chain(mem_operands(MB), setreg(E.ECX, COUNTS, keep_high=True)), obs=obs)


# ---- bit operations --------------------------------------------------------
# SDM BT/BTS/BTR/BTC: CF = the bit; ZF unaffected; OF SF AF PF undefined.
# BSF/BSR: ZF = (source == 0); CF OF SF AF PF undefined; the destination is
# undefined when the source is 0 (Intel and AMD leave it unchanged).

BT_UNDEF = OF | SF | AF | PF


def _bits():
    obs = ("flags", "cond")
    for n, sub, rr in (("bt", 4, 0xA3), ("bts", 5, 0xAB), ("btr", 6, 0xB3), ("btc", 7, 0xBB)):
        add(f"{n} ecx,edx", op(b"\x0f" + bytes([rr]), E.EDX, E.ECX), "bit", BT_UNDEF, obs=obs)
        add(f"{n} si,di", op(b"\x0f" + bytes([rr]), E.EDI, E.ESI, p66=True), "bit", BT_UNDEF, obs=obs)
        for b in (0, 5, 31, 33):
            add(f"{n} ebx,{b}", op(b"\x0f\xba", sub, E.EBX, tail=imm8(b)), "bit", BT_UNDEF, obs=obs)
        add(f"{n} dword [ebx+10],7", op(b"\x0f\xba", sub, MB, tail=imm8(7)), "bit", BT_UNDEF,
            prep=mem_operands(MB), obs=obs)
        # bit string: a register offset reaches past the addressed dword,
        # negative offsets included
        add(f"{n} [ebx+10],eax(bitstring)", op(b"\x0f" + bytes([rr]), E.EAX, MB), "bit", BT_UNDEF,
            prep=chain(mem_operands(MB), lambda s, rng: s.regs.__setitem__(
                0, rng.randrange(-0x800, 0x800) & 0xFFFFFFFF)), obs=obs)
    for n, opc in (("bsf", 0xBC), ("bsr", 0xBD)):
        def bmask(s, r, src, width=32, dst=None):
            v = s.regs[src] & ((1 << width) - 1) if isinstance(src, int) else None
            m = Mask()
            if v == 0:
                m.regs[dst] = (1 << width) - 1
            return m
        add(f"{n} eax,ecx", op(b"\x0f" + bytes([opc]), E.EAX, E.ECX), "bit",
            CF | OF | SF | AF | PF, mask=lambda s, r: bmask(s, r, E.ECX, 32, E.EAX),
            obs=obs, prep=lambda s, rng: s.regs.__setitem__(
                E.ECX, 0 if rng.random() < 0.2 else s.regs[E.ECX]))
        add(f"{n} dx,si", op(b"\x0f" + bytes([opc]), E.EDX, E.ESI, p66=True), "bit",
            CF | OF | SF | AF | PF, mask=lambda s, r: bmask(s, r, E.ESI, 16, E.EDX), obs=obs)
        add(f"{n} edi,[ebx+10]", op(b"\x0f" + bytes([opc]), E.EDI, MB), "bit",
            CF | OF | SF | AF | PF,
            mask=lambda s, r: Mask(regs={E.EDI: 0xFFFFFFFF}) if not any(
                s.mem[DATA][s.regs[E.EBX] - DATA + 0x10:s.regs[E.EBX] - DATA + 0x14]) else None,
            prep=mem_operands(MB), obs=obs)
    for r in (E.EAX, E.ECX, E.EBP, E.EDI):
        add(f"bswap {E.R32[r]}", b"\x0f" + bytes([0xC8 + r]), "bit")


# ---- moves and conversions -------------------------------------------------

def _moves():
    add("mov ecx,edx", op(0x89, E.EDX, E.ECX), "mov")
    add("mov ah,bl", op(0x88, E.EBX, 4), "mov")
    add("mov dl,ch", op(0x8A, E.EDX, 5), "mov")
    add("mov si,di", op(0x89, E.EDI, E.ESI, p66=True), "mov")
    add("mov eax,imm", b"\xB8" + imm32(0xDEADBEEF), "mov")

    # A byte load into the register that addresses it: clang 20's byte/word
    # fixup made `mov al, [eax]` a zero extension (difftest funcs, Black
    # sub_001B6B30; CMakeLists.txt BW_FIXUP). eax/ecx point into DATA.
    def ptr_in(reg):
        def run(s, rng):
            s.regs[reg] = DATA + rng.randrange(0x100, 0xE00)
        return run
    add("mov al,[eax]", b"\x8a\x00", "mov", prep=ptr_in(E.EAX))
    add("mov cl,[ecx+1]", b"\x8a\x49\x01", "mov", prep=ptr_in(E.ECX))
    add("mov ax,[eax]", b"\x66\x8b\x00", "mov", prep=ptr_in(E.EAX))
    add("mov ah,[eax]", b"\x8a\x20", "mov", prep=ptr_in(E.EAX))
    add("mov bh,imm", b"\xB7\x99", "mov")
    add("mov cx,imm", b"\x66\xB9" + imm16(0xBEEF), "mov")
    for m, mn in ((MB, "[ebx+10]"), (MSIB, "[esi+ecx*4-40]"), (MESP, "[esp+8]")):
        p = mem_operands(m)
        add(f"mov {mn},edx", op(0x89, E.EDX, m), "mov", prep=p)
        add(f"mov edi,{mn}", op(0x8B, E.EDI, m), "mov", prep=p)
        add(f"mov {mn},ah", op(0x88, 4, m), "mov", prep=p)
        add(f"mov cl,{mn}", op(0x8A, E.ECX, m), "mov", prep=p)
        add(f"mov word {mn},imm", op(0xC7, 0, m, p66=True, tail=imm16(0x1234)), "mov", prep=p)
        add(f"mov dword {mn},imm", op(0xC7, 0, m, tail=imm32(0xCAFEF00D)), "mov", prep=p)
        add(f"mov byte {mn},imm", op(0xC6, 0, m, tail=imm8(0x5A)), "mov", prep=p)
        add(f"mov bx,{mn}", op(0x8B, E.EBX, m, p66=True), "mov", prep=p)
    add("mov eax,[abs]", b"\xA1" + imm32(DATA + 0x400), "mov")
    add("mov [abs],eax", b"\xA3" + imm32(DATA + 0x404), "mov")
    add("mov al,[abs]", b"\xA0" + imm32(DATA + 0x401), "mov")
    add("mov [abs],ax", b"\x66\xA3" + imm32(DATA + 0x402), "mov")
    for name, opc, p66 in (("movzx", 0xB6, False), ("movzx16", 0xB7, False),
                           ("movsx", 0xBE, False), ("movsx16", 0xBF, False)):
        add(f"{name} eax,cl/cx", op(b"\x0f" + bytes([opc]), E.EAX, E.ECX), "ext")
        add(f"{name} edx,dh/si", op(b"\x0f" + bytes([opc]), E.EDX, 6), "ext")
        add(f"{name} edi,[ebx+10]", op(b"\x0f" + bytes([opc]), E.EDI, MB), "ext",
            prep=mem_operands(MB))
        add(f"{name} ecx,ecx", op(b"\x0f" + bytes([opc]), E.ECX, E.ECX), "ext")
    add("movzx ax,bl", op(b"\x0f\xb6", E.EAX, E.EBX, p66=True), "ext")
    add("movsx si,ah", op(b"\x0f\xbe", E.ESI, 4, p66=True), "ext")
    # lea: every addressing shape
    for m, mn in ((Mem(E.EAX, E.EBX, 4, 0x10), "[eax+ebx*4+10]"),
                  (Mem(None, E.ECX, 8, 0), "[ecx*8]"),
                  (Mem(None, E.ECX, 2, -5), "[ecx*2-5]"),
                  (Mem(E.ESP, None, 1, 0x20), "[esp+20]"),
                  (Mem(E.EBP, None, 1, -0x100), "[ebp-100]"),
                  (Mem(E.EDX, E.EDX, 2, 0), "[edx+edx*2]"),
                  (Mem(E.ESI, None, 1, 0x7FFFFFF0), "[esi+7ffffff0]"),
                  (Mem(E.EDI, E.EAX, 1, 1), "[edi+eax+1]"),
                  (Mem(disp=0x12345678), "[abs]")):
        add(f"lea eax,{mn}", op(0x8D, E.EAX, m), "lea")
        add(f"lea ecx,{mn}", op(0x8D, E.ECX, m), "lea")
    add("lea dx,[eax+ebx*4+10]", op(0x8D, E.EDX, Mem(E.EAX, E.EBX, 4, 0x10), p66=True), "lea")
    # xchg / cmpxchg / xadd. CMPXCHG and XADD set the flags as CMP and ADD.
    add("xchg ecx,edx", op(0x87, E.EDX, E.ECX), "xchg")
    add("xchg eax,esi", bytes([0x90 + E.ESI]), "xchg")
    add("xchg ah,bl", op(0x86, E.EBX, 4), "xchg")
    add("xchg cx,dx", op(0x87, E.EDX, E.ECX, p66=True), "xchg")
    add("xchg [ebx+10],ecx", op(0x87, E.ECX, MB), "xchg", prep=mem_operands(MB))
    add("xchg [ebx+10],dl", op(0x86, E.EDX, MB), "xchg", prep=mem_operands(MB))
    obs = ("flags", "cond", "jcc")

    def eq(reg_a, mem=False):
        """cmpxchg is interesting when the compare succeeds: make it half."""
        def run(s, rng):
            if rng.random() < 0.5:
                if mem:
                    a = s.regs[E.EBX] + 0x10 - DATA
                    s.mem[DATA][a:a + 4] = struct.pack("<I", s.regs[0])
                else:
                    s.regs[reg_a] = s.regs[0]
        return run
    add("cmpxchg ecx,edx", op(b"\x0f\xb1", E.EDX, E.ECX), "xchg", prep=eq(E.ECX), obs=obs)
    add("cmpxchg eax,edx", op(b"\x0f\xb1", E.EDX, E.EAX), "xchg", obs=obs)
    add("cmpxchg bl,cl", op(b"\x0f\xb0", E.ECX, E.EBX), "xchg", prep=eq(E.EBX), obs=obs)
    add("cmpxchg [ebx+10],esi", op(b"\x0f\xb1", E.ESI, MB), "xchg",
        prep=chain(mem_operands(MB), eq(None, True)), obs=obs)
    add("lock cmpxchg [ebx+10],esi", b"\xf0" + op(b"\x0f\xb1", E.ESI, MB), "xchg",
        prep=chain(mem_operands(MB), eq(None, True)), obs=obs)
    add("xadd ecx,edx", op(b"\x0f\xc1", E.EDX, E.ECX), "xchg", obs=obs)
    add("xadd ecx,ecx", op(b"\x0f\xc1", E.ECX, E.ECX), "xchg", obs=obs)
    add("xadd dl,bh", op(b"\x0f\xc0", 7, E.EDX), "xchg", obs=obs)
    add("lock xadd [ebx+10],eax", b"\xf0" + op(b"\x0f\xc1", E.EAX, MB), "xchg",
        prep=mem_operands(MB), obs=obs)
    add("xadd [ebx+10],eax", op(b"\x0f\xc1", E.EAX, MB), "xchg", prep=mem_operands(MB), obs=obs)

    def eq8(s, rng):
        if rng.random() < 0.5:
            a = s.regs[E.ESI] - DATA
            s.mem[DATA][a:a + 8] = struct.pack("<II", s.regs[0], s.regs[2])
    # CMPXCHG8B: ZF defined; CF PF AF SF OF unaffected.
    add("cmpxchg8b [esi]", op(b"\x0f\xc7", 1, Mem(E.ESI)), "xchg",
        prep=chain(pin(E.ESI, 0x200, 0x800, 8), eq8), obs=obs)
    add("lock cmpxchg8b [esi]", b"\xf0" + op(b"\x0f\xc7", 1, Mem(E.ESI)), "xchg",
        prep=chain(pin(E.ESI, 0x200, 0x800, 8), eq8), obs=obs)
    for n, i in (("add", 0), ("or", 1), ("and", 4), ("sub", 5), ("xor", 6)):
        add(f"lock {n} [ebx+10],ecx", b"\xf0" + op(i * 8 + 1, E.ECX, MB), "lock",
            AF if n in LOGIC else 0, prep=mem_operands(MB), obs=obs)
        add(f"lock {n} byte [ebx+10],0x81", b"\xf0" + op(0x80, i, MB, tail=imm8(0x81)), "lock",
            AF if n in LOGIC else 0, prep=mem_operands(MB), obs=obs)
    add("lock inc [ebx+10]", b"\xf0" + op(0xFF, 0, MB), "lock", prep=mem_operands(MB), obs=obs)
    add("lock dec [ebx+10]", b"\xf0" + op(0xFF, 1, MB), "lock", prep=mem_operands(MB), obs=obs)
    add("lock dec word [ebx+10]", b"\xf0" + op(0xFF, 1, MB, p66=True), "lock", prep=mem_operands(MB), obs=obs)


# ---- conditions read from the incoming EFLAGS ------------------------------

def _conds():
    for i, c in enumerate(CC):
        add(f"set{c} dl(entry flags)", op(b"\x0f" + bytes([0x90 + i]), 0, E.EDX), "cond",
            mask=lambda s, r: None)
        add(f"set{c} [ebx+10](entry flags)", op(b"\x0f" + bytes([0x90 + i]), 0, MB), "cond",
            prep=mem_operands(MB))
        add(f"cmov{c} ecx,edx(entry flags)", op(b"\x0f" + bytes([0x40 + i]), E.ECX, E.EDX), "cond")
        add(f"cmov{c} si,di(entry flags)", op(b"\x0f" + bytes([0x40 + i]), E.ESI, E.EDI, p66=True), "cond")
        add(f"cmov{c} eax,[ebx+10](entry flags)", op(b"\x0f" + bytes([0x40 + i]), E.EAX, MB), "cond",
            prep=mem_operands(MB))
        # j<cc> over a store, at entry
        add(f"j{c}(entry flags)", bytes([0x70 + i, 0x07]) + b"\xC6\x05" + imm32(OUT + 0x30) + b"\x01",
            "cond")
    # flag instructions
    for n, b in (("clc", 0xF8), ("stc", 0xF9), ("cmc", 0xF5), ("cld", 0xFC), ("std", 0xFD)):
        add(n, bytes([b]), "flagop", obs=("flags", "cond"))
    add("sahf", b"\x9e", "flagop", obs=("flags", "cond"))
    add("lahf", b"\x9f", "flagop", mask=lambda s, r: Mask(regs={E.EAX: 0x1000}))
    add("salc-free: setc al; sbb eax,eax", b"\x0f\x92\xc0\x19\xc0", "flagop", obs=("flags", "cond"))


# ---- stack -----------------------------------------------------------------

def _stack():
    for r in (E.EAX, E.EBX, E.EBP, E.ESP):
        add(f"push {E.R32[r]}", bytes([0x50 + r]), "stack")
    for r in (E.ECX, E.EBP):
        add(f"pop {E.R32[r]}", bytes([0x58 + r]), "stack")

    def stack_ptr_on_top(s, rng):
        a = s.regs[E.ESP] - STACK
        s.mem[STACK][a:a + 4] = struct.pack("<I", STACK + 0x400 + 4 * rng.randrange(0, 0x100))
    add("pop esp", b"\x5c", "stack", prep=stack_ptr_on_top)
    add("push imm32", b"\x68" + imm32(0x87654321), "stack")
    add("push imm8", b"\x6A\x80", "stack")
    add("push [ebx+10]", op(0xFF, 6, MB), "stack", prep=mem_operands(MB))
    add("push [esp+8]", op(0xFF, 6, MESP), "stack")
    add("pop [ebx+10]", op(0x8F, 0, MB), "stack", prep=mem_operands(MB))
    add("pop [esp+8]", op(0x8F, 0, MESP), "stack")
    add("push cx", b"\x66\x51", "stack")
    add("pop dx", b"\x66\x5A", "stack")
    add("pushfd", b"\x9c", "stack", mask=lambda s, r: Mask(mem={a for a in range(s.regs[4] - 4, s.regs[4])}))
    add("pushad", b"\x60", "stack")
    add("popad", b"\x61", "stack")

    def popf_prep(s, rng):
        a = s.regs[E.ESP] - STACK
        v = struct.unpack_from("<I", s.mem[STACK], a)[0]
        v &= ~(0x100 | 0x200 | 0x4000 | 0x3000 | 0x40000 | 0x10000 | 0x20000)
        s.mem[STACK][a:a + 4] = struct.pack("<I", v | 0x202)
    add("popfd", b"\x9d", "stack", prep=popf_prep, obs=("flags", "cond", "jcc"))
    add("pushfd;popfd roundtrip", b"\x9c\x9d", "stack", obs=("flags", "cond"))
    add("leave", b"\xc9", "stack", prep=pin(E.EBP, 0x400, 0xC00, 4, STACK))
    add("enter-free: push ebp;mov ebp,esp;sub esp,8", b"\x55\x89\xe5\x83\xec\x08", "stack")


# ---- string operations -----------------------------------------------------
# DF from the incoming EFLAGS; the pointers are kept inside the data window
# whichever way the copy runs.

def _strprep(rep, df_any=True, ecx_hi=24, compare=False):
    def run(s, rng):
        s.regs[E.ESI] = DATA + rng.randrange(0x400, 0xA00)
        s.regs[E.EDI] = DATA + rng.randrange(0x400, 0xA00)
        if rep:
            s.regs[E.ECX] = rng.randrange(0, ecx_hi)
        if df_any:
            if rng.random() < 0.3:
                s.eflags |= DF
            else:
                s.eflags &= ~DF
        if compare and rng.random() < 0.7:
            # make the two strings share a prefix so the compare runs
            n = rng.randrange(0, 40)
            a, b = s.regs[E.ESI] - DATA, s.regs[E.EDI] - DATA
            lo = min(a, b) - 40
            src = bytes(s.mem[DATA][a - 40:a + 40])
            s.mem[DATA][b - 40:b + 40] = src
            if n < 40 and rng.random() < 0.5:
                s.mem[DATA][b + n] ^= 0x5A
    return run


def _strings():
    obs = ("flags", "cond")
    for n, b in (("movsb", 0xA4), ("movsd", 0xA5), ("stosb", 0xAA), ("stosd", 0xAB),
                 ("lodsb", 0xAC), ("lodsd", 0xAD)):
        add(n, bytes([b]), "string", prep=_strprep(False))
        if not n.startswith("lods"):
            add(f"rep {n}", bytes([0xF3, b]), "string", prep=_strprep(True))
        add(f"{n[:-1]}w", bytes([0x66, b | 1]), "string", prep=_strprep(False))
        if not n.startswith("lods"):
            add(f"rep {n[:-1]}w", bytes([0xF3, 0x66, b | 1]), "string", prep=_strprep(True))
    for n, b in (("cmpsb", 0xA6), ("cmpsd", 0xA7), ("scasb", 0xAE), ("scasd", 0xAF)):
        add(n, bytes([b]), "string", prep=_strprep(False, compare=True), obs=obs)
        add(f"repe {n}", bytes([0xF3, b]), "string", prep=_strprep(True, compare=True), obs=obs)
        add(f"repne {n}", bytes([0xF2, b]), "string", prep=_strprep(True, compare=True), obs=obs)
    add("cmpsw", b"\x66\xa7", "string", prep=_strprep(False, compare=True), obs=obs)
    add("repe cmpsw", b"\xf3\x66\xa7", "string", prep=_strprep(True, compare=True), obs=obs)

    def xprep(s, rng):
        s.regs[E.EBX] = DATA + rng.randrange(0x100, 0xE00)
    add("xlatb", b"\xd7", "string", prep=xprep)


def build():
    if FORMS:
        return FORMS
    _alu()
    _incdec()
    _unary()
    _test()
    _muldiv()
    _shifts()
    _bits()
    _moves()
    _conds()
    _stack()
    _strings()
    from . import forms_fp
    forms_fp.build(add, Mask)
    return FORMS

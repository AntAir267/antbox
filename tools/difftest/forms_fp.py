"""x87, SSE and MMX forms.

What is compared, and what is masked (cited where the SDM is the reason, and
named "design" where it is a documented limit of AntBox's model, see
templates/runtime/recomp_types.h):

x87
  - TOP is always compared; the registers the reference tags as non-empty
    are compared as doubles (the reference's 80-bit value rounded to the
    nearest double: AntBox's stack is double-backed).
  - Status word: exception flags, SF, ES and B are masked (design: "Exception
    flags, ES and B are not recorded by any lifted operation"). C0..C3 are
    compared only for the instructions that define them (FCOM family, FTST,
    FXAM, FPREM/FPREM1, the trig ops' C2); the SDM leaves C0/C2/C3 undefined
    after arithmetic, and C1 there means "rounded up", which is not modelled
    (design).
  - PC=64 (CW bits 8-9 = 11): one ulp of double allowed (design: the stack
    holds doubles; a value the x87 keeps in 64 bits is double-rounded).
    PC=24: one ulp of single allowed (design: RECOMP_FP_PC rounds the
    double result to 24 bits, twice-rounding values near a midpoint).
  - Reference limits of QEMU 5 (Unicorn 2.1), where the lift follows the SDM
    and the reference does not, each counted as "reference: ..." or held to a
    tolerance: FCOM leaves C1 (SDM: 0; states start with C1 clear); FXTRACT
    of NaN/inf; FPREM/FPREM1 formed in doubles (|st0|*2^-50), partial past
    2^53, FPREM1's quotient sometimes not rounded to nearest; FYL2X does not
    pop when invalid; FYL2XP1 loses tiny x; FSCALE rounded to PC; FCOMI
    keeps OF/SF/AF (Bochs clears them; not compared); a zero FPREM/FPREM1
    remainder is +0 where the SDM gives the dividend's sign.
  - A result in double's subnormal range that no double equals: one double
    ulp (design: the x87 holds it normal in the extended exponent range,
    the double-backed stack cannot).
  - Transcendental operands stay in the SDM domain of each instruction.
  - RC other than nearest: arithmetic compared to one ulp at the precision
    in force (design: "the host's rounding mode, which the guest's fldcw never
    reaches"); FIST/FISTP/FRNDINT honour RC and are compared exactly.
  - Transcendentals (F2XM1 FYL2X FYL2XP1 FPTAN FPATAN FSIN FCOS FSINCOS):
    compared to 2^-40 relative, not bit-exact: QEMU 5 (Unicorn 2.1) computes
    them through host double libm (f2xm1 as pow(2,x)-1), so the reference is
    itself only that good.
  - Stack overflow/underflow faults (the QNaN indefinite and IE/SF the real
    x87 produces) are not modelled (design); the states keep the stack depth
    in the range each form can run without one.
SSE
  - MXCSR exception flags (bits 0-5) are masked (design: "The exception flags
    are not modelled"). Arithmetic under MXCSR.RC != nearest or FZ=1 is
    skipped and counted (design: "the host's MXCSR is never changed");
    CVTSS2SI/CVTSD2SI/CVTPS2PI, which honour RC, are compared under every RC.
  - RCPSS/RCPPS/RSQRTSS/RSQRTPS: the Pentium III's tables are not what QEMU
    computes (it divides exactly), so the result is held to the SDM's bound,
    |relative error| <= 1.5 * 2^-12, against the exact value.
MMX
  - MMX registers alias the x87 file on hardware, not in AntBox (design); the
    x87 state is not compared after an MMX form.
"""
import math
import struct

from . import encode as E
from .encode import Mem, op, imm8, imm16, imm32
from .machine import CF, PF, AF, ZF, SF, OF, ARITH, DATA
from . import values as V

FSW_EXC = 0x80FF          # B, ES, SF, PE UE OE ZE DE IE
C0, C1, C2, C3 = 0x0100, 0x0200, 0x0400, 0x4000
CCS = C0 | C1 | C2 | C3
MB = Mem(E.EBX, None, 1, 0x10)


def _poke(addr_fn, kind):
    """prep: write a special value of `kind` at the operand address."""
    def run(s, rng):
        a = addr_fn(s) - DATA
        if kind == "f32":
            data = struct.pack("<I", V.f32b(rng))
        elif kind == "f64":
            data = struct.pack("<d", V.f64(rng))
        elif kind == "f80":
            from .machine import f64_to_f80
            m, se = f64_to_f80(V.f64(rng))
            if rng.random() < 0.3:
                m ^= rng.getrandbits(11)      # bits a double cannot hold
                m |= 1 << 63 if se & 0x7FFF else 0
            data = struct.pack("<QH", m, se)
        elif kind == "i16":
            data = struct.pack("<H", rng.choice((0, 1, 0x7FFF, 0x8000, 0xFFFF, 100, rng.getrandbits(16))))
        elif kind == "i32":
            data = struct.pack("<I", V.u32(rng))
        elif kind == "i64":
            data = struct.pack("<Q", rng.choice((0, 1, 1 << 63, (1 << 63) - 1, (1 << 64) - 1,
                                                 1 << 53, (1 << 53) + 1, rng.getrandbits(64))))
        elif kind == "fcw":
            data = struct.pack("<H", V.weighted(rng, V.FCWS))
        elif kind == "mxcsr":
            data = struct.pack("<I", V.weighted(rng, V.MXCSRS))
        elif kind == "ps":
            data = V.lane_bytes(rng, "ps")
        elif kind == "pd":
            data = V.lane_bytes(rng, "pd")
        else:
            raise ValueError(kind)
        s.mem[DATA][a:a + len(data)] = data
    return run


def _pin_mb(align=16):
    def run(s, rng):
        s.regs[E.EBX] = DATA + ((rng.randrange(0x200, 0x800) & ~(align - 1)) - 0x10)
    return run


def _chain(*fns):
    def run(s, rng):
        for f in fns:
            if f:
                f(s, rng)
    return run


def _st_idx(s, i):
    return (s.top + i) & 7


def _st_fix(i, ok, make):
    """prep: if st(i) fails ok(x), replace it with make(rng)."""
    def run(s, rng):
        k = _st_idx(s, i)
        if not ok(s.fp[k]):
            s.fp[k] = make(rng)
    return run


def _finite(x):
    return not (math.isnan(x) or math.isinf(x))


def _uniform(lo, hi, specials=()):
    def make(rng):
        if specials and rng.random() < 0.25:
            return rng.choice(specials)
        return rng.uniform(lo, hi)
    return make


def _subnormal_unrepresentable(r):
    """True when a register the reference tags non-empty holds a value in
    double's subnormal range that no double equals: the x87 keeps it normal
    in the extended exponent range (53-bit significand under PC=53), the
    double-backed stack (design) has fewer bits there, so the two round
    differently by up to one double ulp."""
    from .machine import f80_to_fraction, f80_to_f64
    from fractions import Fraction
    if r is None or not getattr(r, "f80", None):
        return False
    for reg, (m80, se) in enumerate(r.f80):
        if (r.ftag >> (2 * reg)) & 3 == 3 or (se & 0x7FFF) == 0x7FFF or m80 == 0:
            continue
        d = f80_to_f64(m80, se)
        if abs(d) < 2.2250738585072014e-308 and Fraction(d) != f80_to_fraction(m80, se):
            return True
    return False


def _mb_addr(s):
    return s.regs[E.EBX] + 0x10


def build(add, Mask):
    PC = 0x300
    RC = 0xC00

    def x87_mask(cmp_bits=0, rc=False, trans=False, extra_fsw=0):
        """cmp_bits: the C bits this form defines (compared)."""
        def run(s, r):
            m = Mask(fsw_mask=FSW_EXC | (CCS & ~cmp_bits) | extra_fsw)
            pc = (s.fcw & PC) >> 8
            if pc == 3:
                m.fp_tol = 1
                m.note = "design: PC=64 double-backed"
            elif pc == 0 and not trans:
                # RECOMP_FP_PC narrows the double result to 24 bits: a value
                # near a 24-bit midpoint is rounded twice (the pool has them).
                m.fp_tol = 1
                m.note = "design: PC=24 double-rounded"
            if (s.fcw & RC) and not rc:
                m.fp_tol = max(m.fp_tol, 1)
                m.note = "design: x87 RC not applied to arithmetic"
            if trans:
                m.fp_tol = -40          # relative 2^-40, see module notes
            elif _subnormal_unrepresentable(r):
                m.fp_tol = max(m.fp_tol, 1)
                m.note = "design: x87 result in double's subnormal range"
            return m
        return run

    def x87(name, code, need=0, push=0, cmp_bits=0, rc=False, trans=False,
            prep=None, obs=("fpsw",), undef=0, group="x87", extra_fsw=0, mask=None):
        mk = x87_mask(cmp_bits, rc, trans, extra_fsw)
        if mask is not None:
            base = mk

            def mk(s, r, base=base):
                return base(s, r).merge(mask(s, r))
        add(name, code, group, undef, mask=mk, prep=prep, obs=obs,
            x87=(need, push), fp_rc=rc)

    # ---- loads and stores
    x87("fld m32", op(0xD9, 0, MB), 0, 1, prep=_chain(_pin_mb(4), _poke(_mb_addr, "f32")))
    x87("fld m64", op(0xDD, 0, MB), 0, 1, prep=_chain(_pin_mb(8), _poke(_mb_addr, "f64")))
    x87("fld m80", op(0xDB, 5, MB), 0, 1, prep=_chain(_pin_mb(8), _poke(_mb_addr, "f80")))
    for i in (0, 1, 3):
        x87(f"fld st({i})", bytes([0xD9, 0xC0 + i]), i + 1, 1)
    x87("fild m16", op(0xDF, 0, MB), 0, 1, prep=_chain(_pin_mb(2), _poke(_mb_addr, "i16")))
    x87("fild m32", op(0xDB, 0, MB), 0, 1, prep=_chain(_pin_mb(4), _poke(_mb_addr, "i32")))
    x87("fild m64", op(0xDF, 5, MB), 0, 1, prep=_chain(_pin_mb(8), _poke(_mb_addr, "i64")))
    for n, o, sub, need, pop in (("fst m32", 0xD9, 2, 1, 0), ("fstp m32", 0xD9, 3, 1, 1),
                                 ("fst m64", 0xDD, 2, 1, 0), ("fstp m64", 0xDD, 3, 1, 1),
                                 ("fstp m80", 0xDB, 7, 1, 1)):
        # FST m32 rounds by RC (SDM FST); the lift narrows with the host's
        # nearest (design: "the host's rounding mode, which the guest's fldcw
        # never reaches").
        x87(n, op(o, sub, MB), need, 0, prep=_pin_mb(8),
            mask=(lambda s, r: Mask(skip="design: x87 RC not applied to arithmetic")
                  if s.fcw & RC else None) if "m32" in n else None)
    for i in (0, 1, 2):
        x87(f"fst st({i})", bytes([0xDD, 0xD0 + i]), max(1, i + 1), 0)
        x87(f"fstp st({i})", bytes([0xDD, 0xD8 + i]), max(1, i + 1), 0)
    # FIST: RC honoured; out of range stores the integer indefinite.
    for n, o, sub, w in (("fist m16", 0xDF, 2, 2), ("fistp m16", 0xDF, 3, 2),
                         ("fist m32", 0xDB, 2, 4), ("fistp m32", 0xDB, 3, 4),
                         ("fistp m64", 0xDF, 7, 8)):
        x87(n, op(o, sub, MB), 1, 0, rc=True, prep=_pin_mb(8), extra_fsw=0)
    x87("fld1", b"\xd9\xe8", 0, 1)
    x87("fldz", b"\xd9\xee", 0, 1)
    x87("fldpi", b"\xd9\xeb", 0, 1, rc=True)
    x87("fldl2e", b"\xd9\xea", 0, 1, rc=True)
    x87("fldl2t", b"\xd9\xe9", 0, 1, rc=True)
    x87("fldlg2", b"\xd9\xec", 0, 1, rc=True)
    x87("fldln2", b"\xd9\xed", 0, 1, rc=True)

    # ---- arithmetic: D8 st0 op= sti / m32; DC sti op= st0 / m64; DE ..p
    names = ("fadd", "fmul", None, None, "fsub", "fsubr", "fdiv", "fdivr")
    for sub, n in enumerate(names):
        if n is None:
            continue
        x87(f"{n} m32", op(0xD8, sub, MB), 1, 0, prep=_chain(_pin_mb(4), _poke(_mb_addr, "f32")))
        x87(f"{n} m64", op(0xDC, sub, MB), 1, 0, prep=_chain(_pin_mb(8), _poke(_mb_addr, "f64")))
        for i in (0, 1, 2):
            x87(f"{n} st0,st({i})", bytes([0xD8, 0xC0 | (sub << 3) | i]), i + 1, 0)
        for i in (1, 3):
            x87(f"{n}(DC) st({i}),st0", bytes([0xDC, 0xC0 | (sub << 3) | i]), i + 1, 0)
            x87(f"{n}p(DE) st({i}),st0", bytes([0xDE, 0xC0 | (sub << 3) | i]), i + 1, 0)
        x87(f"fi{n[1:]} m32", op(0xDA, sub, MB), 1, 0, prep=_chain(_pin_mb(4), _poke(_mb_addr, "i32")))
        x87(f"fi{n[1:]} m16", op(0xDE, sub, MB), 1, 0, prep=_chain(_pin_mb(2), _poke(_mb_addr, "i16")))

    # ---- one-operand
    x87("fchs", b"\xd9\xe0", 1)
    x87("fabs", b"\xd9\xe1", 1)
    x87("fsqrt", b"\xd9\xfa", 1)
    x87("frndint", b"\xd9\xfc", 1, rc=True)
    # PC governs only FADD/FSUB/FMUL/FDIV/FSQRT (SDM 8.1.5.2); QEMU 5 rounds
    # FSCALE to it as well, so under PC 24 the reference is held to 2^-22.
    x87("fscale", b"\xd9\xfd", 2,
        mask=lambda s, r: Mask(fp_tol=-22) if (s.fcw & PC) == 0 else None)
    # QEMU 5's fxtract of a NaN or an infinity returns the encoding's bits as
    # a number (SDM: NaN propagates; inf gives inf, +inf): finite inputs only
    # (reference limit).
    x87("fxtract", b"\xd9\xf4", 1, 1,
        prep=_st_fix(0, _finite, _uniform(-1e30, 1e30)))

    def fprem_mask(s, r):
        m = _fprem_mask(s, r)
        if m is None or not m.skip:
            # QEMU 5 forms the remainder as st0 - q*st1 in doubles; the lift's
            # fmod/remainder is exact, as the x87 is. Error up to |st0|*2^-52.
            a = s.fp[_st_idx(s, 0)]
            m = (m or Mask()).merge(Mask(fp_abs=abs(a) * 2.0 ** -50 if _finite(a) else 0.0))
        return m

    def _fprem_mask(s, r):
        """C0..C3 are not defined after an invalid FPREM (NaN or infinite
        operand, zero divisor: SDM FPREM, "#IA"). QEMU 5 reduces in one step
        only up to an exponent difference of 53 and reports C2=1 (partial)
        beyond it; the lift always completes (design: the CRT's fprem loop
        ends with the same remainder), so those are skipped."""
        a, b = s.fp[_st_idx(s, 0)], s.fp[_st_idx(s, 1)]
        if not (_finite(a) and _finite(b)) or b == 0:
            return Mask(fsw_mask=CCS)
        # A zero remainder takes the dividend's sign (SDM FPREM/FPREM1
        # result tables: -F rem F = -0); QEMU 5 gives +0 (seen:
        # -4.9e-322 rem 5e-324).
        if r is not None and getattr(r, "f80", None) and a != 0:
            m80, se = r.f80[_st_idx(s, 0)]
            if m80 == 0 and (se & 0x7FFF) == 0 and bool(se & 0x8000) != (a < 0):
                return Mask(skip="reference: QEMU 5 FPREM zero remainder sign")
        if a != 0 and math.frexp(a)[1] - math.frexp(b)[1] >= 53:
            return Mask(skip="design: fprem completes in one step (QEMU partial past 2^53)")
        # QEMU 5 takes the quotient from a double division, so 1.0/0.1
        # (exactly 9.99..., C3 C1 C0 = 9) gives 10; checked exactly here.
        from fractions import Fraction
        q = Fraction(a) / Fraction(b)
        if math.trunc(a / b) != math.trunc(q) or round(a / b) != round(q):
            return Mask(skip="reference: QEMU 5 FPREM quotient from a double division")
        return None

    x87("fprem", b"\xd9\xf8", 2, cmp_bits=CCS, mask=fprem_mask)
    def fprem1_mask(s, r):
        """QEMU 5 sometimes picks the wrong quotient for FPREM1 (seen:
        -500.18 rem 904.91 left unchanged; IEEE remainder, which the SDM
        specifies and the lift computes, gives 404.73). Those runs are
        skipped as a reference defect, checked against math.remainder."""
        m = fprem_mask(s, r)
        a, b = s.fp[_st_idx(s, 0)], s.fp[_st_idx(s, 1)]
        if m.skip or not (_finite(a) and _finite(b)) or b == 0:
            return m
        from .machine import f80_to_f64
        got = f80_to_f64(*r.f80[_st_idx(s, 0)])
        if abs(got - math.remainder(a, b)) > abs(a) * 2.0 ** -50:
            m.skip = "reference: QEMU 5 FPREM1 quotient not round-to-nearest"
        return m
    x87("fprem1", b"\xd9\xf5", 2, cmp_bits=CCS, mask=fprem1_mask)
    x87("ftst", b"\xd9\xe4", 1, cmp_bits=C0 | C2 | C3)
    x87("fxam", b"\xd9\xe5", 1, cmp_bits=CCS)
    # An empty register is not represented (recomp_fxam: "Empty stack tags
    # ... are not represented by this stack model"): design.
    x87("fxam(empty)", b"\xd9\xe5", 0, cmp_bits=CCS,
        prep=lambda s, rng: setattr(s, "fsw", s.fsw & 0x47FF),
        mask=lambda s, r: Mask(skip="design: empty x87 tags not modelled"))
    # Operands are kept in each instruction's SDM domain: F2XM1 |x| <= 1,
    # FYL2X x > 0, FYL2XP1 |x| < 1 - sqrt(2)/2 (results outside are
    # undefined, or invalid; QEMU 5 does not pop after an invalid FYL2X),
    # trig |x| < 2^63 (past it C2=1 and nothing changes).
    fin = _finite
    y_ok = _st_fix(1, fin, _uniform(-1e6, 1e6, (0.0, -0.0, 1.0, -1.0)))
    k = 1 - math.sqrt(2) / 2
    domain = {
        "f2xm1": _st_fix(0, lambda x: abs(x) <= 1,
                         _uniform(-1, 1, (0.0, -0.0, 1.0, -1.0, 1e-300))),
        # x a normal number: QEMU 5 treats a denormal x as invalid (no pop)
        "fyl2x": _chain(_st_fix(0, lambda x: fin(x) and x >= 2.2250738585072014e-308,
                                _uniform(1e-30, 1e30, (1.0, 2.0, 0.5, 2.2250738585072014e-308))),
                        y_ok),
        "fyl2xp1": _chain(_st_fix(0, lambda x: abs(x) < k,
                                  _uniform(-k, k, (0.0, -0.0, 1e-300))), y_ok),
        "fpatan": None,
    }
    trig = _st_fix(0, lambda x: fin(x) and abs(x) < 2.0 ** 63,
                   _uniform(-1e6, 1e6, (0.0, -0.0, math.pi, -math.pi / 2, 1e-300)))

    def tiny_mask(s, r):
        """QEMU 5 computes FYL2XP1 as log2(1 + x) in doubles, so a tiny x
        is lost (the instruction exists for exactly that case); skipped as a
        reference defect below 2^-20."""
        x = s.fp[_st_idx(s, 0)]
        if 0 < abs(x) < 2.0 ** -20:
            return Mask(skip="reference: QEMU 5 FYL2XP1 loses tiny x")
        # Above it the same rounding of 1 + x (half an ulp of 1, so 2^-53 in
        # log2's argument, 2^-53 / ln 2 out of it) times y: x = 1e-5,
        # y = -542 differ by 5e-14 (tools/difftest seq, 2026-12-11).
        y = s.fp[_st_idx(s, 1)]
        return Mask(fp_abs=2.0 ** -51 * max(1.0, abs(y)))

    def trig_mask(name):
        """The lift reduces like the x87 (a 66-bit pi), QEMU through libm:
        the two part by |x| * 2^-50, times 1 + tan^2 for FPTAN."""
        def run(s, r):
            x = s.fp[_st_idx(s, 0)]
            grow = 1 + math.tan(x) ** 2 if name == "fptan" else 1
            return Mask(fp_abs=2.0 ** -50 * max(1.0, abs(x)) * grow)
        return run
    for n, b, need, push in (("f2xm1", 0xF0, 1, 0), ("fyl2x", 0xF1, 2, 0),
                             ("fptan", 0xF2, 1, 1), ("fpatan", 0xF3, 2, 0),
                             ("fyl2xp1", 0xF9, 2, 0), ("fsincos", 0xFB, 1, 1),
                             ("fsin", 0xFE, 1, 0), ("fcos", 0xFF, 1, 0)):
        is_trig = n in ("fptan", "fsin", "fcos", "fsincos")
        x87(n, bytes([0xD9, b]), need, push, trans=True,
            cmp_bits=C2 if is_trig else 0,
            prep=trig if is_trig else domain[n],
            mask=trig_mask(n) if is_trig else tiny_mask if n == "fyl2xp1" else None)
    x87("fincstp", b"\xd9\xf7", 0)
    x87("fdecstp", b"\xd9\xf6", 0, 0, prep=lambda s, rng: None)
    for i in (1, 2, 7):
        x87(f"fxch st({i})", bytes([0xD9, 0xC8 + i]), i + 1)
    x87("ffree st(1)", b"\xdd\xc1", 2)
    x87("fninit", b"\xdb\xe3", 0)
    x87("fnclex", b"\x9b\xdb\xe2"[1:], 0)

    # ---- compares
    cmpb = C0 | C1 | C2 | C3
    # FCOM/FUCOM/FICOM set C1 to 0 (SDM); QEMU 5 leaves it as it was, so the
    # states start with C1 clear and both agree on the SDM's answer.
    c1 = lambda s, rng: setattr(s, "fsw", s.fsw & ~C1)
    x87("fcom m32", op(0xD8, 2, MB), 1, cmp_bits=cmpb, prep=_chain(c1, _pin_mb(4), _poke(_mb_addr, "f32")))
    x87("fcomp m64", op(0xDC, 3, MB), 1, cmp_bits=cmpb, prep=_chain(c1, _pin_mb(8), _poke(_mb_addr, "f64")))
    x87("fcom st(1)", b"\xd8\xd1", 2, cmp_bits=cmpb, prep=c1)
    x87("fcomp st(2)", b"\xd8\xda", 3, cmp_bits=cmpb, prep=c1)
    x87("fcompp", b"\xde\xd9", 2, cmp_bits=cmpb, prep=c1)
    x87("fucom st(1)", b"\xdd\xe1", 2, cmp_bits=cmpb, prep=c1)
    x87("fucomp st(1)", b"\xdd\xe9", 2, cmp_bits=cmpb, prep=c1)
    x87("fucompp", b"\xda\xe9", 2, cmp_bits=cmpb, prep=c1)
    x87("ficom m16", op(0xDE, 2, MB), 1, cmp_bits=cmpb, prep=_chain(c1, _pin_mb(2), _poke(_mb_addr, "i16")))
    x87("ficomp m32", op(0xDA, 3, MB), 1, cmp_bits=cmpb, prep=_chain(c1, _pin_mb(4), _poke(_mb_addr, "i32")))
    # FCOMI family: ZF PF CF; OF SF AF cleared (SDM FCOMI).
    for n, code in (("fcomi st(1)", b"\xdb\xf1"), ("fucomi st(2)", b"\xdb\xea"),
                    ("fcomip st(1)", b"\xdf\xf1"), ("fucomip st(1)", b"\xdf\xe9")):
        # OF/SF/AF: QEMU 5 keeps them (helper_fcomi); Bochs clears them.
        # Not compared; no game reads them after an fcomi (census).
        x87(n, code, 3 if "2" in n else 2, obs=("flags", "cond", "jcc", "fpsw"),
            cmp_bits=0, undef=OF | SF | AF)
    # MSVC's compare idioms
    x87("fcomp m32; fnstsw ax; test ah,41", op(0xD8, 3, MB) + b"\xdf\xe0\xf6\xc4\x41",
        1, prep=_chain(c1, _pin_mb(4), _poke(_mb_addr, "f32")), obs=("flags", "cond", "jcc", "fuse"),
        undef=AF)
    x87("fcomp m32; fnstsw ax; test ah,5; jp", op(0xD8, 3, MB) + b"\xdf\xe0\xf6\xc4\x05",
        1, prep=_chain(c1, _pin_mb(4), _poke(_mb_addr, "f32")), obs=("flags", "cond", "jcc", "fuse"),
        undef=AF)
    x87("fcom st(1); fnstsw ax; sahf", b"\xd8\xd1\xdf\xe0\x9e", 2,
        obs=("flags", "cond", "jcc"), cmp_bits=cmpb, prep=c1)
    x87("fucompp; fnstsw ax; test ah,44", b"\xda\xe9\xdf\xe0\xf6\xc4\x44", 2,
        prep=c1,
        obs=("flags", "cond", "jcc", "fuse"), undef=AF)
    x87("ftst; fnstsw ax; and ah,45; cmp ah,40", b"\xd9\xe4\xdf\xe0\x80\xe4\x45\x80\xfc\x40", 1,
        obs=("flags", "cond", "jcc", "fuse"))
    # FCMOVcc: read CF ZF PF from the incoming EFLAGS.
    for n, code in (("fcmovb", b"\xda\xc1"), ("fcmove", b"\xda\xc9"), ("fcmovbe", b"\xda\xd1"),
                    ("fcmovu", b"\xda\xd9"), ("fcmovnb", b"\xdb\xc1"), ("fcmovne", b"\xdb\xc9"),
                    ("fcmovnbe", b"\xdb\xd1"), ("fcmovnu", b"\xdb\xd9")):
        x87(f"{n} st0,st1", code, 2)

    # ---- control / status
    x87("fnstsw ax", b"\xdf\xe0", 0, obs=("flags",),
        mask=lambda s, r: Mask(regs={0: 0x80FF}))
    x87("fnstsw m16", op(0xDD, 7, MB), 0, prep=_pin_mb(2),
        mask=lambda s, r: Mask(mem={s.regs[E.EBX] + 0x10}))
    x87("fnstcw m16", op(0xD9, 7, MB), 0, prep=_pin_mb(2))
    x87("fldcw m16", op(0xD9, 5, MB), 0, prep=_chain(_pin_mb(2), _poke(_mb_addr, "fcw")))
    # fldcw then arithmetic: the precision control takes effect
    x87("fldcw m16; fdiv st0,st1", op(0xD9, 5, MB) + b"\xd8\xf1", 2,
        prep=_chain(_pin_mb(2), _poke(_mb_addr, "fcw")),
        mask=lambda s, r: _after_fldcw(s, Mask))
    x87("fldcw m16; fistp m32", op(0xD9, 5, MB) + op(0xDB, 3, Mem(E.EBX, None, 1, 0x20)), 1,
        rc=True, prep=_chain(_pin_mb(2), _poke(_mb_addr, "fcw")))
    x87("fldcw m16; frndint", op(0xD9, 5, MB) + b"\xd9\xfc", 1,
        rc=True, prep=_chain(_pin_mb(2), _poke(_mb_addr, "fcw")))

    # ---- stack edge cases inside the model: the deepest legal stack
    x87("fld1 at depth 7", b"\xd9\xe8", 7, 1)
    x87("fstp st(0) to empty", b"\xdd\xd8", 1, 0,
        prep=lambda s, rng: setattr(s, "fsw", (s.fsw & 0xC7FF) | (7 << 11)))
    x87("fincstp wrap", b"\xd9\xf7", 1, 0,
        prep=lambda s, rng: setattr(s, "fsw", (s.fsw & 0xC7FF) | (7 << 11)))
    x87("fdecstp wrap", b"\xd9\xf6", 0, 1,
        prep=lambda s, rng: setattr(s, "fsw", s.fsw & 0xC7FF))
    # the x87 faults themselves: counted as design, not compared
    add("fld1 onto a full stack (stack fault)", b"\xd9\xe8", "x87-fault",
        mask=lambda s, r: Mask(skip="design: x87 stack overflow not modelled"),
        obs=("fpsw",), x87=(8, 0))
    add("fadd st0,st1 on an empty stack (stack fault)", b"\xd8\xc1", "x87-fault",
        mask=lambda s, r: Mask(skip="design: x87 stack underflow not modelled"),
        obs=("fpsw",), x87=(0, 0))

    _sse(add, Mask)
    _mmx(add, Mask)


def _after_fldcw(s, Mask):
    # the loaded word, not the incoming one, decides the tolerance
    a = s.regs[E.EBX] + 0x10 - DATA
    cw = struct.unpack_from("<H", s.mem[DATA], a)[0]
    m = Mask(fsw_mask=FSW_EXC | CCS)
    if (cw & 0x300) == 0x300:
        m.fp_tol, m.note = 1, "design: PC=64 double-backed"
    if cw & 0xC00:
        m.fp_tol, m.note = max(m.fp_tol, 1), "design: x87 RC not applied to arithmetic"
    return m


# ---- SSE --------------------------------------------------------------------

def _x(reg_field, rm, opc, prefix=b"", tail=b""):
    return prefix + b"\x0f" + bytes([opc]) + E.modrm(reg_field, rm) + tail


def _sse(add, Mask):
    def sse_mask(dst=None, rc=False, arith=True, approx="", lanes="ps", flags=False,
                 src_of=None):
        def run(s, r):
            m = Mask(fsw_mask=0xFFFF, fp_skip=True)
            if arith and not rc and (s.mxcsr & 0x6000 or s.mxcsr & 0x8000):
                m.skip = "design: MXCSR RC/FZ not applied to SSE arithmetic"
            elif arith and s.mxcsr & 0x0040:
                # DAZ: the random states never set it, but an ldmxcsr in a
                # sequence loads whatever is in memory (tools/difftest seq)
                m.skip = "design: MXCSR DAZ not applied to SSE arithmetic"
            if approx and dst is not None:
                m.xmm[dst] = (approx, lanes, src_of(s))
            return m
        return run

    def sse(name, code, dst=None, rc=False, arith=True, approx="", lanes="ps",
            prep=None, obs=("flags",), undef=0, mask=None, group="sse"):
        src = name.split(",")[-1]

        def src_of(s):
            """The source operand's 16 bytes (the approximations need it)."""
            if src.startswith("xmm"):
                return bytes(s.xmm[int(src[3:])])
            a = _mb_addr(s) - DATA
            return bytes(s.mem[DATA][a:a + 16])
        mk = sse_mask(dst, rc, arith, approx, lanes, src_of=src_of)
        if mask is not None:
            base = mk

            def mk(s, r, base=base):
                return base(s, r).merge(mask(s, r))
        add(name, code, group, undef, mask=mk, prep=prep, obs=obs, sse=True,
            sse_rc=rc, approx=approx)

    mb16 = _chain(_pin_mb(16), _poke(_mb_addr, "ps"))
    mb16d = _chain(_pin_mb(16), _poke(_mb_addr, "pd"))
    mb4 = _chain(_pin_mb(4), _poke(_mb_addr, "f32"))
    mb8 = _chain(_pin_mb(8), _poke(_mb_addr, "f64"))
    # moves
    sse("movss xmm1,xmm2", _x(1, 2, 0x10, b"\xf3"), arith=False)
    sse("movss xmm3,m32", _x(3, MB, 0x10, b"\xf3"), arith=False, prep=mb4)
    sse("movss m32,xmm4", _x(4, MB, 0x11, b"\xf3"), arith=False, prep=_pin_mb(4))
    sse("movaps xmm0,xmm7", _x(0, 7, 0x28), arith=False)
    sse("movaps xmm5,m128", _x(5, MB, 0x28), arith=False, prep=mb16)
    sse("movaps m128,xmm6", _x(6, MB, 0x29), arith=False, prep=_pin_mb(16))
    sse("movups xmm2,m128", _x(2, Mem(E.EBX, None, 1, 0x13), 0x10), arith=False, prep=_pin_mb(16))
    sse("movups m128,xmm1", _x(1, Mem(E.EBX, None, 1, 0x11), 0x11), arith=False, prep=_pin_mb(16))
    sse("movntps m128,xmm3", _x(3, MB, 0x2B), arith=False, prep=_pin_mb(16))
    sse("movlps xmm1,m64", _x(1, MB, 0x12), arith=False, prep=mb8)
    sse("movlps m64,xmm2", _x(2, MB, 0x13), arith=False, prep=_pin_mb(8))
    sse("movhps xmm3,m64", _x(3, MB, 0x16), arith=False, prep=mb8)
    sse("movhps m64,xmm4", _x(4, MB, 0x17), arith=False, prep=_pin_mb(8))
    sse("movhlps xmm5,xmm6", _x(5, 6, 0x12), arith=False)
    sse("movlhps xmm7,xmm0", _x(7, 0, 0x16), arith=False)
    sse("movmskps eax,xmm3", _x(0, 3, 0x50), arith=False)
    # arithmetic, packed and scalar
    for n, o in (("add", 0x58), ("mul", 0x59), ("sub", 0x5C), ("min", 0x5D),
                 ("div", 0x5E), ("max", 0x5F), ("sqrt", 0x51)):
        sse(f"{n}ps xmm1,xmm2", _x(1, 2, o), 1)
        sse(f"{n}ps xmm3,m128", _x(3, MB, o), 3, prep=mb16)
        sse(f"{n}ss xmm4,xmm5", _x(4, 5, o, b"\xf3"), 4)
        sse(f"{n}ss xmm6,m32", _x(6, MB, o, b"\xf3"), 6, prep=mb4)
        sse(f"{n}ss xmm0,xmm0", _x(0, 0, o, b"\xf3"), 0)
        sse(f"{n}sd xmm2,xmm7", _x(2, 7, o, b"\xf2"), 2, group="sse2")
        sse(f"{n}sd xmm1,m64", _x(1, MB, o, b"\xf2"), 1, prep=mb8, group="sse2")
        # ADDPD..MAXPD are not lifted (RECOMP_UNIMPL): SSE2 is not on the
        # Xbox's Pentium III, so no title runs them. Not in the catalogue.
    for n, o in (("rcp", 0x53), ("rsqrt", 0x52)):
        sse(f"{n}ps xmm1,xmm2", _x(1, 2, o), 1, approx=n, lanes="ps")
        sse(f"{n}ss xmm3,xmm4", _x(3, 4, o, b"\xf3"), 3, approx=n, lanes="ss")
        sse(f"{n}ss xmm5,m32", _x(5, MB, o, b"\xf3"), 5, approx=n, lanes="ss", prep=mb4)
    for n, o in (("and", 0x54), ("andn", 0x55), ("or", 0x56), ("xor", 0x57)):
        sse(f"{n}ps xmm1,xmm2", _x(1, 2, o), 1, arith=False)
        sse(f"{n}ps xmm3,m128", _x(3, MB, o), 3, arith=False, prep=mb16)
    sse("xorps xmm4,xmm4", _x(4, 4, 0x57), arith=False)
    sse("xorpd xmm2,xmm3", _x(2, 3, 0x57, b"\x66"), arith=False, group="sse2")
    sse("unpcklps xmm1,xmm2", _x(1, 2, 0x14), arith=False)
    sse("unpckhps xmm3,m128", _x(3, MB, 0x15), arith=False, prep=mb16)
    for imm in (0x00, 0x1B, 0xE4, 0x4E, 0xB1, 0xFF):
        sse(f"shufps xmm1,xmm2,{imm:#x}", _x(1, 2, 0xC6, tail=imm8(imm)), arith=False)
    sse("shufps xmm3,xmm3,0x93", _x(3, 3, 0xC6, tail=imm8(0x93)), arith=False)
    for p in range(8):
        sse(f"cmpps xmm1,xmm2,{p}", _x(1, 2, 0xC2, tail=imm8(p)), arith=False)
        sse(f"cmpss xmm3,xmm4,{p}", _x(3, 4, 0xC2, b"\xf3", tail=imm8(p)), arith=False)
    sse("cmpss xmm5,m32,1", _x(5, MB, 0xC2, b"\xf3", tail=imm8(1)), arith=False, prep=mb4)
    # compares into EFLAGS: ZF PF CF; OF SF AF cleared (SDM COMISS).
    cobs = ("flags", "cond", "jcc", "fuse")
    sse("comiss xmm1,xmm2", _x(1, 2, 0x2F), arith=False, obs=cobs)
    sse("ucomiss xmm3,xmm4", _x(3, 4, 0x2E), arith=False, obs=cobs)
    sse("comiss xmm5,m32", _x(5, MB, 0x2F), arith=False, obs=cobs, prep=mb4)
    sse("comisd xmm6,xmm7", _x(6, 7, 0x2F, b"\x66"), arith=False, obs=cobs, group="sse2")
    sse("ucomisd xmm0,m64", _x(0, MB, 0x2E, b"\x66"), arith=False, obs=cobs, prep=mb8, group="sse2")
    # conversions
    sse("cvtsi2ss xmm1,eax", _x(1, E.EAX, 0x2A, b"\xf3"), 1)
    sse("cvtsi2ss xmm2,m32", _x(2, MB, 0x2A, b"\xf3"), 2, prep=_chain(_pin_mb(4)))
    sse("cvttss2si eax,xmm3", _x(E.EAX, 3, 0x2C, b"\xf3"), arith=False)
    sse("cvttss2si ecx,m32", _x(E.ECX, MB, 0x2C, b"\xf3"), arith=False, prep=mb4)
    sse("cvtss2si edx,xmm4", _x(E.EDX, 4, 0x2D, b"\xf3"), rc=True)
    sse("cvtss2si esi,m32", _x(E.ESI, MB, 0x2D, b"\xf3"), rc=True, prep=mb4)
    sse("cvtsi2sd xmm5,ecx", _x(5, E.ECX, 0x2A, b"\xf2"), 5, group="sse2")
    sse("cvttsd2si edi,xmm6", _x(E.EDI, 6, 0x2C, b"\xf2"), arith=False, group="sse2")
    sse("cvtsd2si eax,xmm7", _x(E.EAX, 7, 0x2D, b"\xf2"), rc=True, group="sse2")
    sse("cvtss2sd xmm1,xmm2", _x(1, 2, 0x5A, b"\xf3"), 1, group="sse2")
    sse("cvtsd2ss xmm3,xmm4", _x(3, 4, 0x5A, b"\xf2"), 3, group="sse2")
    sse("cvtsd2ss xmm0,m64", _x(0, MB, 0x5A, b"\xf2"), 0, prep=mb8, group="sse2")
    # SSE2 movq. The 66-prefixed MMX opcodes (movd xmm, pand/pandn/por/pxor/
    # pcmpgtd xmm here before) are the Pentium III's MMX instructions, not
    # SSE2 (L133): _mmx's "(66)" forms.
    sse("movq xmm4,xmm5", _x(4, 5, 0x7E, b"\xf3"), arith=False, group="sse2")
    sse("movq xmm6,m64", _x(6, MB, 0x7E, b"\xf3"), arith=False, prep=_pin_mb(8), group="sse2")
    sse("movq m64,xmm7", _x(7, MB, 0xD6, b"\x66"), arith=False, prep=_pin_mb(8), group="sse2")
    sse("movapd xmm2,xmm3", _x(2, 3, 0x28, b"\x66"), arith=False, group="sse2")
    sse("movupd xmm4,m128", _x(4, MB, 0x10, b"\x66"), arith=False, prep=mb16d, group="sse2")
    sse("movsd xmm5,m64(sse)", _x(5, MB, 0x10, b"\xf2"), arith=False, prep=mb8, group="sse2")
    sse("movsd m64,xmm6(sse)", _x(6, MB, 0x11, b"\xf2"), arith=False, prep=_pin_mb(8), group="sse2")
    sse("movsd xmm1,xmm2(sse)", _x(1, 2, 0x10, b"\xf2"), arith=False, group="sse2")
    # MXCSR
    sse("stmxcsr m32", _x(3, MB, 0xAE), arith=False, prep=_pin_mb(4),
        mask=lambda s, r: Mask(mem={s.regs[E.EBX] + 0x10}))
    sse("ldmxcsr m32", _x(2, MB, 0xAE), arith=False,
        prep=_chain(_pin_mb(4), _poke(_mb_addr, "mxcsr")))
    sse("ldmxcsr m32; cvtss2si eax,xmm1", _x(2, MB, 0xAE) + _x(E.EAX, 1, 0x2D, b"\xf3"),
        rc=True, prep=_chain(_pin_mb(4), _poke(_mb_addr, "mxcsr")))
    # P3 MMX<->SSE conversions
    sse("cvtpi2ps xmm1,mm2", _x(1, 2, 0x2A), 1, group="mmx-sse")
    sse("cvtps2pi mm3,xmm4", _x(3, 4, 0x2D), rc=True, group="mmx-sse")
    sse("cvttps2pi mm5,xmm6", _x(5, 6, 0x2C), arith=False, group="mmx-sse")


def _mmx(add, Mask):
    from tools.recomp.pentium3 import mmx_without_opsize

    def mm(name, code, prep=None):
        add(name, code, "mmx", 0,
            mask=lambda s, r: Mask(fsw_mask=0xFFFF, fp_skip=True), prep=prep,
            obs=("flags",), mmx=True)
        # The same instruction behind a 66 prefix, which the Pentium III
        # ignores (L133, tools/recomp/pentium3.py); the reference runs it
        # without the 66 (ref.pentium3_code).
        if mmx_without_opsize(b"\x66" + code) is not None:
            add(name + "(66)", b"\x66" + code, "mmx", 0,
                mask=lambda s, r: Mask(fsw_mask=0xFFFF, fp_skip=True), prep=prep,
                obs=("flags",), mmx=True)

    B = {
        "paddb": 0xFC, "paddw": 0xFD, "paddd": 0xFE, "psubb": 0xF8, "psubw": 0xF9,
        "psubd": 0xFA, "paddsb": 0xEC, "paddsw": 0xED, "psubsb": 0xE8, "psubsw": 0xE9,
        "paddusb": 0xDC, "paddusw": 0xDD, "psubusb": 0xD8, "psubusw": 0xD9,
        "pmullw": 0xD5, "pmulhw": 0xE5, "pmaddwd": 0xF5, "pavgb": 0xE0, "pavgw": 0xE3,
        "pminsw": 0xEA, "pmaxsw": 0xEE, "pminub": 0xDA, "pmaxub": 0xDE, "pmulhuw": 0xE4,
        "pcmpeqb": 0x74, "pcmpeqw": 0x75, "pcmpeqd": 0x76, "pcmpgtb": 0x64,
        "pcmpgtw": 0x65, "pcmpgtd": 0x66, "punpcklbw": 0x60, "punpcklwd": 0x61,
        "punpckldq": 0x62, "punpckhbw": 0x68, "punpckhwd": 0x69, "punpckhdq": 0x6A,
        "packsswb": 0x63, "packuswb": 0x67, "packssdw": 0x6B, "psadbw": 0xF6,
        "pand": 0xDB, "pandn": 0xDF, "por": 0xEB, "pxor": 0xEF,
    }
    for n, o in B.items():
        mm(f"{n} mm1,mm2", _x(1, 2, o))
    mm("paddw mm3,m64", _x(3, MB, 0xFD), prep=_pin_mb(8))
    for n, o, sub, oi in (("psllw", 0xF1, 6, 0x71), ("psrlw", 0xD1, 2, 0x71), ("psraw", 0xE1, 4, 0x71),
                          ("pslld", 0xF2, 6, 0x72), ("psrld", 0xD2, 2, 0x72), ("psrad", 0xE2, 4, 0x72),
                          ("psllq", 0xF3, 6, 0x73), ("psrlq", 0xD3, 2, 0x73)):
        mm(f"{n} mm1,mm2", _x(1, 2, o))
        for c in (0, 1, 15, 16, 33):
            mm(f"{n} mm3,{c}", _x(sub, 3, oi, tail=imm8(c)))
    mm("movd mm1,eax", _x(1, E.EAX, 0x6E))
    mm("movd ecx,mm2", _x(2, E.ECX, 0x7E))
    mm("movd mm3,m32", _x(3, MB, 0x6E), prep=_pin_mb(4))
    mm("movq mm4,mm5", _x(4, 5, 0x6F))
    mm("movq mm6,m64", _x(6, MB, 0x6F), prep=_pin_mb(8))
    mm("movq m64,mm7", _x(7, MB, 0x7F), prep=_pin_mb(8))
    mm("movntq m64,mm1", _x(1, MB, 0xE7), prep=_pin_mb(8))
    for imm in (0x00, 0x1B, 0xE4, 0xB1):
        mm(f"pshufw mm1,mm2,{imm:#x}", _x(1, 2, 0x70, tail=imm8(imm)))
    for i in (0, 3, 5):
        mm(f"pextrw eax,mm3,{i}", _x(E.EAX, 3, 0xC5, tail=imm8(i)))
        mm(f"pinsrw mm4,ecx,{i}", _x(4, E.ECX, 0xC4, tail=imm8(i)))
    mm("pmovmskb edx,mm5", _x(E.EDX, 5, 0xD7))
    mm("emms", b"\x0f\x77")

"""Compare a reference run with a lifted run under a form's masks."""
import math
import struct

from .machine import (REGS, OUT, CF, PF, ZF, SF, OF, DF, ARITH, ulps,
                      f80_to_f64, f64_bits)
from .forms import CC, CC_READS

OBS_FLAGS = OUT + 0x00
OBS_SETCC = OUT + 0x10
OBS_JCC = OUT + 0x20
OBS_FPSW = OUT + 0x40
OBS_CMOV_SRC = OUT + 0x80
OBS_CMOV = OUT + 0xC0

COMPARED_FLAGS = CF | PF | ZF | SF | OF | DF


def _byte(changes, init, a):
    return changes.get(a, init(a))


def _dword(changes, init, a):
    return struct.unpack("<I", bytes(_byte(changes, init, a + k) for k in range(4)))[0]


def _word(changes, init, a):
    return _byte(changes, init, a) | (_byte(changes, init, a + 1) << 8)


def fp_equal(exp, got, tol, prec_bits=53, abs_tol=0.0):
    """tol 0: identical (any NaN matches any NaN: x87 and SSE pick different
    NaN operands to propagate, see README); tol > 0: ulps at the precision
    in force; tol < 0: relative 2**tol, absolute 2**-50 near zero."""
    if math.isnan(exp) or math.isnan(got):
        return math.isnan(exp) and math.isnan(got)
    if abs_tol and not math.isinf(exp) and not math.isinf(got) \
            and abs(exp - got) <= abs_tol:
        return True
    if tol == 0:
        return f64_bits(exp) == f64_bits(got)
    if tol > 0:
        return ulps(exp, got) <= tol * (1 << (53 - prec_bits))
    if math.isinf(exp) or math.isinf(got):
        return exp == got
    return abs(exp - got) <= max(abs(exp) * 2.0 ** tol, 2.0 ** -50)


def _f32(b):
    return struct.unpack("<f", b)[0]


def approx_ok(kind, exact_bits, got_bits, src_bits):
    """RCP/RSQRT against the exact value QEMU computes: |rel err| <=
    1.5*2^-12 (SDM RCPSS/RSQRTSS); tiny results may be flushed to 0 by the
    hardware where QEMU keeps a denormal."""
    e = _f32(struct.pack("<I", exact_bits))
    g = _f32(struct.pack("<I", got_bits))
    s = _f32(struct.pack("<I", src_bits))
    if s != 0 and abs(s) < 1.1754943508222875e-38 and math.isinf(g) \
            and (g > 0) == (s > 0):
        return True          # a denormal source reads as 0 on Intel parts
    if math.isnan(e) or math.isnan(g):
        return math.isnan(e) and math.isnan(g)
    if math.isinf(e) or e == 0:
        return e == g or (math.isinf(e) and math.isinf(g) and (e > 0) == (g > 0))
    if abs(e) < 1.1754943508222875e-38:          # tiny: flushed on a P3
        return g == 0 or abs(g - e) <= abs(e) * 1.5 * 2 ** -12
    return abs(g - e) <= abs(e) * 1.5 * 2 ** -12


class Divergence:
    __slots__ = ("field", "expected", "got")

    def __init__(self, field, expected, got):
        self.field, self.expected, self.got = field, expected, got

    def __repr__(self):
        def fmt(v):
            if isinstance(v, int):
                return f"{v:#x}"
            return repr(v)
        return f"{self.field}: expected {fmt(self.expected)} got {fmt(self.got)}"


def compare(form, variant, s_in, ref, got, mask, unimpl_names=()):
    """List of Divergence (empty when they agree). unimpl_names: what the
    lifter reported unimplemented in this snippet; a pushfd that could not
    rebuild the setter's flags is reported as its own field."""
    pushfd_only = bool(unimpl_names) and all(n.startswith("pushfd") for n in unimpl_names)
    out = []
    if ref.status or got.status:
        # Both faulting is agreement (which fault is not compared: the host
        # reports a lifted #DE as SIGFPE, a stray access as SIGSEGV). The
        # reference faulting alone is the #DE a quotient overflow raises,
        # which lifted code does not (design: AntBox delivers no #DE to the
        # guest, and a title that raised one would have crashed on the
        # console); the caller counts it. The lifted code faulting alone is
        # a divergence.
        if got.status and not ref.status:
            out.append(Divergence("fault", ref.status, got.status))
        return out
    if got.unimpl and not pushfd_only:
        out.append(Divergence("unimpl", 0, got.unimpl))

    def init(a):
        for base, data in s_in.mem.items():
            if base <= a < base + len(data):
                return data[a - base]
        return 0

    rs, gs = ref.state, got.state
    # registers (the lifted run returned through its ret: esp is 4 higher)
    eax_unsure = False
    if "cond" in variant:
        eax_unsure = _check_cmov(out, ref, got, init, mask)
    for i, name in enumerate(REGS):
        want, have = rs.regs[i], gs.regs[i]
        if name == "esp":
            have = (have - 4) & 0xFFFFFFFF
        m = mask.regs.get(i, 0)
        if i == 0 and eax_unsure:
            m = 0xFFFFFFFF
        if (want ^ have) & ~m & 0xFFFFFFFF:
            out.append(Divergence(name, want, have))
    # observers
    flags_mask = ~(mask.flags) & COMPARED_FLAGS
    if "flags" in variant:
        want = _dword(ref.changes, init, OBS_FLAGS)
        have = _dword(got.changes, init, OBS_FLAGS)
        if (want ^ have) & flags_mask:
            out.append(Divergence("pushfd-unrebuilt" if pushfd_only else "eflags",
                                  want & flags_mask, have & flags_mask))
    if "cond" in variant:
        for k, c in enumerate(CC):
            if CC_READS[k] & mask.flags:
                continue
            want = _byte(ref.changes, init, OBS_SETCC + k)
            have = _byte(got.changes, init, OBS_SETCC + k)
            if want != have:
                out.append(Divergence(f"set{c}", want, have))
    if "jcc" in variant:
        for k, c in enumerate(CC):
            if CC_READS[k] & mask.flags:
                continue
            want = _byte(ref.changes, init, OBS_JCC + k)
            have = _byte(got.changes, init, OBS_JCC + k)
            if want != have:
                out.append(Divergence(f"j{c}", want != 1, have != 1))
    if variant and variant[0] == "fuse":
        k = variant[1]
        if not CC_READS[k] & mask.flags:
            want = _byte(ref.changes, init, OBS_JCC)
            have = _byte(got.changes, init, OBS_JCC)
            if want != have:
                out.append(Divergence(f"j{CC[k]}(fused)", want != 1, have != 1))
    if "fpsw" in variant:
        want = _word(ref.changes, init, OBS_FPSW)
        have = _word(got.changes, init, OBS_FPSW)
        m = ~mask.fsw_mask & 0xFFFF
        if (want ^ have) & m:
            out.append(Divergence("fnstsw", want & m, have & m))
    # memory, outside the observer bytes. OUT+0x30..0x3F is no observer's:
    # the j<cc>(entry flags) forms store there, so it is compared (it was
    # not before 2026-12-11, and those forms checked nothing).
    def _observer(a):
        return OUT <= a < OUT + 0x30 or OUT + 0x40 <= a < OUT + 0x100
    # pushfd's image is left just below esp: compared through the observer
    residue = set()
    if "flags" in variant:
        residue = set(range(rs.regs[4] - 4, rs.regs[4]))
    for a in sorted(set(ref.changes) | set(got.changes)):
        if _observer(a) or a in mask.mem or a in residue:
            continue
        want = ref.changes.get(a, init(a))
        have = got.changes.get(a, init(a))
        if want != have:
            out.append(Divergence(f"mem[{a:#010x}]", want, have))
            if len([d for d in out if d.field.startswith("mem")]) > 8:
                break
    if ref.pages != got.pages:
        out.append(Divergence("pages", sorted(ref.pages), sorted(got.pages)))
    # x87
    if not mask.fp_skip:
        ttop, gtop = (rs.fsw >> 11) & 7, (gs.fsw >> 11) & 7
        if ttop != gtop:
            out.append(Divergence("x87 TOP", ttop, gtop))
        cm = 0x4700 & ~mask.fsw_mask
        if (rs.fsw ^ gs.fsw) & cm:
            out.append(Divergence("x87 C3..C0", rs.fsw & cm, gs.fsw & cm))
        if (rs.fcw ^ gs.fcw) & 0x0F3F:
            out.append(Divergence("x87 CW", rs.fcw, gs.fcw))
        prec = 24 if (gs.fcw & 0x300) == 0 else 53
        for reg in range(8):
            if (ref.ftag >> (2 * reg)) & 3 == 3:
                continue
            m80, se = ref.f80[reg]
            want = f80_to_f64(m80, se)
            have = gs.fp[reg]
            if not fp_equal(want, have, mask.fp_tol, prec, mask.fp_abs):
                out.append(Divergence(f"st.phys{reg}", want, have))
    # SSE
    for i in range(8):
        a, b = rs.xmm[i], gs.xmm[i]
        if a == b:
            continue
        if i in mask.xmm:
            kind, lanes, src = mask.xmm[i]
            n = 1 if lanes == "ss" else 4
            ok = all(approx_ok(kind, int.from_bytes(a[4 * k:4 * k + 4], "little"),
                               int.from_bytes(b[4 * k:4 * k + 4], "little"),
                               int.from_bytes(src[4 * k:4 * k + 4], "little"))
                     for k in range(n)) and a[4 * n:] == b[4 * n:]
            if ok:
                continue
        if _nan_lanes_equal(a, b):
            continue
        out.append(Divergence(f"xmm{i}", a.hex(), b.hex()))
    if (rs.mxcsr ^ gs.mxcsr) & 0xFFC0:
        out.append(Divergence("mxcsr", rs.mxcsr, gs.mxcsr))
    if form.mmx or form.group == "mmx-sse":
        for i in range(8):
            if rs.mm[i] != gs.mm[i]:
                out.append(Divergence(f"mm{i}", rs.mm[i], gs.mm[i]))
    return out


def _nan_lanes_equal(a, b):
    """Equal but for which NaN a lane holds (both NaN): float lanes only.
    Tried as float32 lanes, then as float64 lanes."""
    for fmt, n in (("<4f", 4), ("<2d", 2)):
        x, y = struct.unpack(fmt, a), struct.unpack(fmt, b)
        xi = struct.unpack(fmt.replace("f", "I").replace("d", "Q"), a)
        yi = struct.unpack(fmt.replace("f", "I").replace("d", "Q"), b)
        if all(p == q or (math.isnan(u) and math.isnan(v))
               for p, q, u, v in zip(xi, yi, x, y)):
            return True
    return False


def _check_cmov(out, ref, got, init, mask):
    """Each cmov loads a sentinel into eax first, so each result is its own
    answer. eax is left holding the last one (cmovg's)."""
    for k, c in enumerate(CC):
        if CC_READS[k] & mask.flags:
            continue
        want = _dword(ref.changes, init, OBS_CMOV + 4 * k)
        have = _dword(got.changes, init, OBS_CMOV + 4 * k)
        if want != have:
            out.append(Divergence(f"cmov{c}", want, have))
    return bool(CC_READS[15] & mask.flags)

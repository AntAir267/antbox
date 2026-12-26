"""The machine state both sides start from and end in, and its byte image.

The image (STATE_SIZE bytes) is what harness.c reads and writes; the offsets
here and there must agree:

    0   u32 eax ecx edx ebx esp ebp esi edi
    32  u32 eflags
    36  u32 mxcsr
    40  u16 x87 control word
    42  u16 x87 status word (TOP and C3..C0 are what either side models)
    44  u32 reserved
    48  f64 x87 registers, physical order (st(i) is reg (TOP+i)&7)
    112 16 bytes x 8: xmm0..xmm7
    240 u64 x 8: mm0..mm7
"""
import math
import struct
from dataclasses import dataclass, field
from fractions import Fraction

STATE_SIZE = 304

REGS = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")

# Guest memory windows for instruction-level runs. CODE is Unicorn's only.
CODE = 0x01000000
DATA = 0x00200000
DATA_SIZE = 0x1000
STACK = 0x00300000
STACK_SIZE = 0x1000
OUT = 0x00400000
OUT_SIZE = 0x100
WINDOWS = ((DATA, DATA_SIZE), (STACK, STACK_SIZE), (OUT, OUT_SIZE))

# EFLAGS bits
CF, PF, AF, ZF, SF, TF, IF, DF, OF = (1 << 0, 1 << 2, 1 << 4, 1 << 6, 1 << 7,
                                      1 << 8, 1 << 9, 1 << 10, 1 << 11)
ARITH = CF | PF | AF | ZF | SF | OF
FLAG_NAMES = ((CF, "CF"), (PF, "PF"), (AF, "AF"), (ZF, "ZF"), (SF, "SF"),
              (DF, "DF"), (OF, "OF"))


@dataclass
class State:
    regs: list = field(default_factory=lambda: [0] * 8)
    eflags: int = 0x202
    mxcsr: int = 0x1F80
    fcw: int = 0x027F
    fsw: int = 0
    fp: list = field(default_factory=lambda: [0.0] * 8)   # physical regs
    xmm: list = field(default_factory=lambda: [bytes(16)] * 8)
    mm: list = field(default_factory=lambda: [0] * 8)
    mem: dict = field(default_factory=dict)                # addr -> bytearray

    @property
    def top(self):
        return (self.fsw >> 11) & 7

    def depth(self):
        """Live x87 registers under AntBox's tag model: TOP=0 is empty, else
        the registers from TOP up to 7 are in use (recomp_fp_tag)."""
        return 0 if self.top == 0 else 8 - self.top

    def copy(self):
        return State(list(self.regs), self.eflags, self.mxcsr, self.fcw,
                     self.fsw, list(self.fp), list(self.xmm), list(self.mm),
                     {a: bytearray(b) for a, b in self.mem.items()})

    def image(self):
        b = struct.pack("<8I", *[r & 0xFFFFFFFF for r in self.regs])
        b += struct.pack("<IIHHI", self.eflags, self.mxcsr, self.fcw,
                         self.fsw, 0)
        b += struct.pack("<8d", *self.fp)
        b += b"".join(bytes(x) for x in self.xmm)
        b += struct.pack("<8Q", *self.mm)
        assert len(b) == STATE_SIZE
        return b

    @classmethod
    def from_image(cls, b):
        s = cls()
        s.regs = list(struct.unpack_from("<8I", b, 0))
        s.eflags, s.mxcsr, s.fcw, s.fsw, _ = struct.unpack_from("<IIHHI", b, 32)
        s.fp = list(struct.unpack_from("<8d", b, 48))
        s.xmm = [bytes(b[112 + 16 * i:128 + 16 * i]) for i in range(8)]
        s.mm = list(struct.unpack_from("<8Q", b, 240))
        return s


# ---- 80-bit extended <-> double ------------------------------------------

def f64_bits(x):
    return struct.unpack("<Q", struct.pack("<d", x))[0]


def bits_f64(q):
    return struct.unpack("<d", struct.pack("<Q", q & 0xFFFFFFFFFFFFFFFF))[0]


def f64_to_f80(x):
    """(mantissa with explicit integer bit, sign|exponent) for a double;
    exact, as every double is an extended value."""
    q = f64_bits(x)
    sign = (q >> 63) << 15
    exp = (q >> 52) & 0x7FF
    frac = q & ((1 << 52) - 1)
    if exp == 0x7FF:
        if frac == 0:
            return (1 << 63, sign | 0x7FFF)
        return ((1 << 63) | (frac << 11), sign | 0x7FFF)
    if exp == 0:
        if frac == 0:
            return (0, sign)
        # double subnormal: normal in extended
        shift = 64 - frac.bit_length()
        m = frac << shift
        e = -1022 - 52 + 63 - shift + 16383
        return (m, sign | e)
    return ((1 << 63) | (frac << 11), sign | (exp - 1023 + 16383))


def f80_to_fraction(m, se):
    exp = se & 0x7FFF
    sign = -1 if se & 0x8000 else 1
    if exp == 0x7FFF:
        return None
    e = (exp if exp else 1) - 16383 - 63
    return sign * Fraction(m) * (Fraction(2) ** e)


def f80_to_f64(m, se):
    """Round an extended value to the nearest double (ties to even), the
    rounding fst m64 does. NaNs keep their top 52 fraction bits (quieted, as
    a store does); unnormals and pseudo-denormals read as their value."""
    exp = se & 0x7FFF
    neg = bool(se & 0x8000)
    if exp == 0x7FFF:
        if (m & ((1 << 63) - 1)) == 0:
            return -math.inf if neg else math.inf
        frac = (m >> 11) & ((1 << 52) - 1)
        return bits_f64(((1 << 63) if neg else 0) | (0x7FF << 52) | frac
                        | (1 << 51))
    if m == 0:
        return -0.0 if neg else 0.0
    v = f80_to_fraction(m, se)
    try:
        d = v.numerator / v.denominator     # correctly rounded
    except OverflowError:
        d = -math.inf if v < 0 else math.inf
    if d == 0.0 and neg:
        return -0.0
    return d


def f80_to_f32_bits(m, se):
    d = f80_to_f64(m, se)
    return struct.unpack("<I", struct.pack("<f", d))[0] if not math.isnan(d) \
        else 0x7FC00000


def ulps(a, b):
    """Distance between two doubles in units in the last place (inf when
    they differ in NaN-ness or sign of infinity)."""
    if math.isnan(a) or math.isnan(b):
        return 0 if (math.isnan(a) and math.isnan(b)) else math.inf
    if math.isinf(a) or math.isinf(b):
        return 0 if a == b else math.inf

    def key(x):
        q = f64_bits(x)
        return -(q & ((1 << 63) - 1)) if q >> 63 else q
    return abs(key(a) - key(b))

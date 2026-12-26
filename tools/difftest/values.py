"""Random machine states, biased toward the values instructions get wrong:
zero, the sign boundaries, all-ones, the 8/16-bit edges inside a dword,
signed zeros, denormals, infinities, NaNs, ties for rounding."""
import math
import struct

from .machine import (State, DATA, DATA_SIZE, STACK, STACK_SIZE, OUT,
                      OUT_SIZE, WINDOWS, CF, PF, AF, ZF, SF, DF, OF, f64_bits,
                      bits_f64)

U32 = (0, 1, 2, 3, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF,
       0x10000, 0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFE, 0xFFFFFFFF,
       0x0000FF00, 0x00FF00FF, 0xFF00FF00, 0x12345678, 0x87654321,
       0x000000FE, 0x0000FFFE, 0x7FFFFF80, 0xFFFFFF80, 0xFFFF7FFF)

F64 = (0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 1.5, 2.5, -2.5, 3.0, -3.5, 0.1,
       1e10, -1e10, 1e-10, math.pi, -math.e, 1e300, -1e300, 2.2250738585072014e-308,
       5e-324, -4.9e-322, math.inf, -math.inf, math.nan, -math.nan,
       2147483647.5, -2147483648.5, 2147483648.0, -2147483649.0, 4294967295.0,
       9.223372036854775e18, -9.223372036854776e18, 65535.5, -32768.5, 32767.5,
       0.49999999999999994, 1.0000000000000002, 3.4028234663852886e38,
       1.401298464324817e-45, 1.1754943508222875e-38, 16777217.0, 1e-5,
       123456.789, -0.75)

# float32 bit patterns
F32B = (0x00000000, 0x80000000, 0x3F800000, 0xBF800000, 0x3F000000,
        0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7FA00000,
        0xFFA00001, 0x00000001, 0x80000001, 0x007FFFFF, 0x00800000,
        0x7F7FFFFF, 0xFF7FFFFF, 0x40490FDB, 0x4B000000, 0x4EFFFFFF,
        0x4F000000, 0xCF000000, 0xCF000001, 0x3EFFFFFF, 0x3FC00000,
        0x40200000, 0xC0200000, 0x34000000, 0x5F000000, 0x47FFFF80)

# x87 control words: PC (bits 8-9) and RC (bits 10-11), exceptions masked.
FCWS = ((0x027F, 50), (0x007F, 15), (0x037F, 10), (0x067F, 6), (0x0A7F, 6),
        (0x0E7F, 6), (0x0C7F, 3), (0x047F, 2), (0x0B7F, 2))
# MXCSR: exceptions masked; RC variants; FZ. No DAZ: the console's Pentium
# III has none (LDMXCSR with DAZ set faults there).
MXCSRS = ((0x1F80, 70), (0x3F80, 7), (0x5F80, 7), (0x7F80, 7), (0x9F80, 5),
          (0x1FBF, 4))


def weighted(rng, pairs):
    total = sum(w for _, w in pairs)
    x = rng.random() * total
    for v, w in pairs:
        x -= w
        if x < 0:
            return v
    return pairs[-1][0]


def u32(rng):
    r = rng.random()
    if r < 0.45:
        return rng.choice(U32)
    if r < 0.6:
        v = rng.choice(U32)
        return (v + rng.choice((-1, 1, -2, 2))) & 0xFFFFFFFF
    if r < 0.75:
        return rng.randrange(0, 0x100)
    return rng.getrandbits(32)


def f64(rng):
    r = rng.random()
    if r < 0.55:
        return rng.choice(F64)
    if r < 0.7:
        # a float-exact value, so PC=24 arithmetic stays interesting
        return struct.unpack("<f", struct.pack("<I", rng.getrandbits(32) & 0xBFFFFFFF))[0]
    if r < 0.85:
        return rng.uniform(-1000, 1000)
    q = rng.getrandbits(64)
    if (q >> 52) & 0x7FF == 0x7FF:
        q &= ~(1 << 62)
    return bits_f64(q)


def f32b(rng):
    r = rng.random()
    if r < 0.5:
        return rng.choice(F32B)
    if r < 0.8:
        return struct.unpack("<I", struct.pack("<f", rng.uniform(-1000, 1000)))[0]
    return rng.getrandbits(32)


def f64b(rng):
    return f64_bits(f64(rng))


def lane_bytes(rng, kind="any"):
    """16 bytes for an xmm register."""
    if kind == "any":
        kind = rng.choice(("ps", "ps", "pd", "int"))
    if kind == "ps":
        return struct.pack("<4I", *(f32b(rng) for _ in range(4)))
    if kind == "pd":
        return struct.pack("<2Q", f64b(rng), f64b(rng))
    return struct.pack("<4I", *(u32(rng) for _ in range(4)))


def fill_data(rng, size):
    out = bytearray()
    while len(out) < size:
        r = rng.random()
        if r < 0.3:
            out += struct.pack("<I", u32(rng))
        elif r < 0.55:
            out += struct.pack("<I", f32b(rng))
        elif r < 0.75:
            out += struct.pack("<d", f64(rng))
        elif r < 0.85:
            out += bytes(4)
        else:
            out += rng.getrandbits(32).to_bytes(4, "little")
    return out[:size]


def random_state(rng, *, x87_depth=None, need_x87=False):
    s = State()
    s.regs = [u32(rng) for _ in range(8)]
    s.regs[4] = STACK + 0x800 + rng.randrange(-0x40, 0x40) * 4
    s.eflags = 0x202
    for bit in (CF, PF, AF, ZF, SF, OF):
        if rng.random() < 0.5:
            s.eflags |= bit
    if rng.random() < 0.1:
        s.eflags |= DF
    s.fcw = weighted(rng, FCWS) if need_x87 else 0x027F
    s.mxcsr = weighted(rng, MXCSRS)
    depth = x87_depth if x87_depth is not None else rng.randrange(0, 4)
    top = (8 - depth) & 7
    cc = 0
    for bit in (0x100, 0x200, 0x400, 0x4000):
        if rng.random() < 0.5:
            cc |= bit
    s.fsw = (top << 11) | cc
    s.fp = [f64(rng) for _ in range(8)]
    s.xmm = [lane_bytes(rng) for _ in range(8)]
    s.mm = [rng.getrandbits(64) if rng.random() < 0.5 else
            int.from_bytes(struct.pack("<4H", *(rng.choice((0, 1, 0x7FFF, 0x8000, 0xFFFF, 0xFF, 0x80, 0x7F))
                                               for _ in range(4))), "little")
            for _ in range(8)]
    s.mem = {DATA: fill_data(rng, DATA_SIZE),
             STACK: fill_data(rng, STACK_SIZE),
             OUT: bytearray(b"\xCC" * OUT_SIZE)}
    # cmov observer sources: distinct, recognisable values
    for cc in range(16):
        struct.pack_into("<I", s.mem[OUT], 0x80 + 4 * cc, 0xC0DE0000 + cc)
    return s

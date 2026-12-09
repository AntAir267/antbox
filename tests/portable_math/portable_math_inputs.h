/* The fixed input set the portable-maths vector test hashes and the
 * benchmark times: the edge values first, then a generated stream that
 * covers every exponent, the ranges titles use, and the points where the
 * algorithms switch paths (multiples of pi/4, 1 for log2, -1 for log1p, the
 * expm1 overflow edge). Integer arithmetic only, so every host builds the
 * same inputs bit for bit. */
#ifndef PORTABLE_MATH_INPUTS_H
#define PORTABLE_MATH_INPUTS_H

#include <stdint.h>
#include <string.h>

static uint64_t pm_bits(double d) { uint64_t u; memcpy(&u, &d, sizeof u); return u; }
static double pm_double(uint64_t u) { double d; memcpy(&d, &u, sizeof d); return d; }

static uint64_t pm_next(uint64_t *state) { /* splitmix64 */
    uint64_t z = (*state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* Each as bits, so no host parses a decimal literal. */
static const uint64_t pm_edges[] = {
    0x0000000000000000ull, 0x8000000000000000ull,  /* +-0 */
    0x7FF0000000000000ull, 0xFFF0000000000000ull,  /* +-inf */
    0x7FF8000000000000ull, 0xFFF8000000000000ull,  /* qNaN */
    0x7FF4000000000000ull,                          /* sNaN */
    0x0000000000000001ull, 0x8000000000000001ull,  /* smallest subnormal */
    0x000FFFFFFFFFFFFFull, 0x0010000000000000ull,  /* subnormal/normal edge */
    0x7FEFFFFFFFFFFFFFull, 0xFFEFFFFFFFFFFFFFull,  /* DBL_MAX */
    0x3FF0000000000000ull, 0xBFF0000000000000ull,  /* +-1 */
    0x3FEFFFFFFFFFFFFFull, 0x3FF0000000000001ull,  /* 1 -+ ulp */
    0xBFEFFFFFFFFFFFFFull, 0xBFF0000000000001ull,  /* -1 +- ulp */
    0x3FE921FB54442D18ull, 0x3FE921FB54442D19ull,  /* pi/4, the x87 reduction edge */
    0x3FF921FB54442D18ull, 0x400921FB54442D18ull,  /* pi/2, pi */
    0x401921FB54442D18ull, 0x410921FB54442D18ull,  /* 2pi, 2^18 pi */
    0x43E0000000000000ull, 0x43DFFFFFFFFFFFFFull,  /* 2^63, the x87 range edge */
    0xC3E0000000000000ull, 0x4202A05F20000000ull,  /* -2^63, 1e10 */
    0x40862E42FEFA39EFull, 0x40862E42FEFA39F0ull,  /* expm1 overflow edge */
    0xC0874910D52D3051ull, 0xC0874910D52D3052ull,  /* exp underflow edge */
    0x3C90000000000000ull, 0xBC90000000000000ull,  /* +-2^-54 */
    0x4415AF1D78B58C40ull,                          /* 1e20 */
    0x4000000000000000ull, 0x3FE0000000000000ull,  /* 2, 0.5 */
};
#define PM_EDGE_COUNT (sizeof pm_edges / sizeof pm_edges[0])

/* Input i of the stream seeded with `seed`. */
static double pm_input(uint64_t seed, uint32_t i) {
    uint64_t st = seed ^ ((uint64_t)i * 0xD1B54A32D192ED03ull), r;
    if (i < PM_EDGE_COUNT) return pm_double(pm_edges[i]);
    r = pm_next(&st);
    switch (r & 7u) {
    case 0: /* any bit pattern: every exponent, NaNs, subnormals */
        return pm_double(pm_next(&st));
    case 1: case 2: { /* the everyday range: |x| < 2^4 */
        uint64_t m = pm_next(&st);
        uint64_t e = 1023u - 20u + (m >> 59) % 24u; /* 2^-20 .. 2^3 */
        return pm_double((m & 0x800FFFFFFFFFFFFFull) | (e << 52));
    }
    case 3: case 4: { /* log-uniform over 2^-60 .. 2^70, both signs */
        uint64_t m = pm_next(&st);
        uint64_t e = 1023u - 60u + (m >> 52) % 131u;
        return pm_double((m & 0x800FFFFFFFFFFFFFull) | (e << 52));
    }
    case 5: { /* k * pi/4 a few ulps off: where reductions switch paths */
        uint64_t m = pm_next(&st);
        int64_t k = (int64_t)(m % 200001u) - 100000;
        double x = (double)k * pm_double(0x3FE921FB54442D18ull);
        return pm_double(pm_bits(x) + ((m >> 40) & 15u) - 8u);
    }
    case 6: { /* near 1 and near 0: log2's and log1p's close-to-1 paths */
        uint64_t m = pm_next(&st);
        double near1 = pm_double(0x3FF0000000000000ull + ((m >> 12) & 0xFFFFFFFFull) - 0x80000000ull);
        return (m & 1u) ? near1 : near1 - 1.0;
    }
    default: { /* |x| up to 750: expm1's whole range and past it */
        uint64_t m = pm_next(&st);
        return ((double)(int64_t)(m >> 11) * pm_double(0x3CB0000000000000ull) - 0.5) * 1500.0;
    }
    }
}

#endif

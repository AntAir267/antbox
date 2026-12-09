/**
 * The NV2A vertex unit's arithmetic, as the hardware does it.
 *
 * nv2a_vsh_cpu.c runs every MAC and ILU op through these; the fuzz test's
 * frozen decoder oracle (tests/nv2a_vsh/oracle) does too, so it keeps
 * checking only the decode.
 *
 * Plain C float arithmetic differs from the hardware at the edges. Each rule
 * below is [verified] against the 1309 results measured on a real Xbox in
 * tests/nv2a_vsh/hw/expectations.json (nv2a-vsh-hw checks every one); the
 * rules and the ILU edge cases follow abaire/nv2a_vsh_cpu src/nv2a_vsh_cpu.c
 * (commit d0005c7, Unlicense), which was fitted to the same data:
 *
 *  - zero times anything, inf and NaN included, is +0;
 *  - denormal inputs and results of arithmetic flush to zero of the same
 *    sign; MOV, MIN, MAX, SLT and SGE pass denormals through;
 *  - arithmetic that makes a NaN makes 0x7FFFFFFF (MOV keeps NaN bits);
 *  - a finite result too big for a float saturates to +-FLT_MAX (inf in
 *    gives inf out);
 *  - an add whose result is zero gives +0, so -0 + -0 = +0;
 *  - MAD is MUL then ADD, the product saturated and flushed in between; the
 *    dot products are MULs summed left to right by ADDs;
 *  - MIN, MAX, SLT and SGE order floats as sign-magnitude integers: -0 < +0,
 *    a positive NaN is above +inf, so MIN(1.5, NaN) = 1.5.
 *
 * Global FTZ/DAZ (MXCSR) would be wrong here: the FPU is shared with the
 * recompiled game's code, and MOV/MIN/MAX must keep denormals anyway. So the
 * flushing is done on the bits: the MAC ops run a branch-free vec4 form
 * (SSE2, or GCC/Clang vector extensions) that is exact unless an inf or NaN (or,
 * for a dot product, a denormal operand or partial sum) turns up, and then
 * redo the op one scalar at a time (nv2a_vsh_mac_exact). nv2a-vsh-hw checks
 * the fast forms against the exact ones over random edge values. Cost, by
 * nv2a-vsh-bench (x86-64, gcc -O3) against plain float ops: the fixed-function
 * transform +9%, a texgen program of 24 dot products +25%, nearly all of it
 * the dot products' denormal checks; scalar per-lane forms were 1.5-3x.
 *
 * Not matched: the ILU's own approximations of 2^x, log2 and 1/sqrt (EXPP.z,
 * LOGP.z, LIT.z, RSQ of a non-power of two) are within 2.4e-3 of hardware,
 * not bit-exact; too few measurements to model them. What the measurements
 * (here and tools/hw_goldens/pgraph_tests/vsh_exceptional.json) do show:
 * EXPP.z is exact at f = 0 and integers, its fraction's 2^f errs by about
 * +-1e-4 in a sawtooth (just below f = 0.5 -724 ulps, at 0.5 +269, just
 * below 1 -1909: a table of segments, the slope low within each); LOGP.z of
 * 1.5 and of FLT_MAX are whole multiples of 2^-17 (+15 and -13 of them off
 * log2); RSQ(14) is 2 ulps below 1/sqrt(14); LIT's N.H^p is 2^(p log2 N.H)
 * through the same two, the product kept below 128 (N.H 2, power 128 gives
 * 0x7F7FF88A, 2^127 times EXPP's value just below 1). Some 15 points in
 * all: any table fitted to them would only be a guess between them; a
 * sweep on hardware (EXPP over f, LOGP over the mantissa) would settle it.
 *
 * Nothing here may be built with -ffast-math (isnan, signed zeros).
 */
#ifndef XBOXRECOMP_NV2A_VSH_ALU_H
#define XBOXRECOMP_NV2A_VSH_ALU_H

#include <math.h>
#include <stdint.h>
#include <string.h>

enum {
    NV2A_MAC_NOP, NV2A_MAC_MOV, NV2A_MAC_MUL, NV2A_MAC_ADD, NV2A_MAC_MAD,
    NV2A_MAC_DP3, NV2A_MAC_DPH, NV2A_MAC_DP4, NV2A_MAC_DST, NV2A_MAC_MIN,
    NV2A_MAC_MAX, NV2A_MAC_SLT, NV2A_MAC_SGE, NV2A_MAC_ARL
};
enum {
    NV2A_ILU_NOP, NV2A_ILU_MOV, NV2A_ILU_RCP, NV2A_ILU_RCC, NV2A_ILU_RSQ,
    NV2A_ILU_EXP, NV2A_ILU_LOG, NV2A_ILU_LIT
};

#if defined(__GNUC__) || defined(__clang__)
#define NV2A_VSH_LIKELY(x) __builtin_expect(!!(x), 1)
#else
#define NV2A_VSH_LIKELY(x) (x)
#endif

#define NV2A_VSH_SIGN   0x80000000u
#define NV2A_VSH_NAN    0x7FFFFFFFu        /* the NaN arithmetic makes */

static inline uint32_t nv2a_vsh_bits(float f)
{
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static inline float nv2a_vsh_float(uint32_t u)
{
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

/* 1..254 -> 0..253: a normal number's exponent. */
static inline int nv2a_vsh_normal(float f)
{
    return ((nv2a_vsh_bits(f) >> 23 & 0xFFu) - 1u) < 254u;
}

/* A denormal to the zero of its sign; anything else unchanged. */
static inline float nv2a_vsh_ftz(float x)
{
    uint32_t u = nv2a_vsh_bits(x);
    return nv2a_vsh_float(u & ((u & 0x7F800000u) ? 0xFFFFFFFFu : NV2A_VSH_SIGN));
}

/* a, b flushed; r = a * b is zero, denormal, inf or NaN. */
static float nv2a_vsh_mul_edge(float a, float b, float r)
{
    uint32_t u = nv2a_vsh_bits(r);
    if (a == 0.0f || b == 0.0f)
        return 0.0f;                                  /* 0 * inf, 0 * NaN too */
    if (isnan(r))
        return nv2a_vsh_float(NV2A_VSH_NAN);
    if (!(u & 0x7F800000u))
        return nv2a_vsh_float(u & NV2A_VSH_SIGN);     /* underflow */
    if (isinf(a) || isinf(b))
        return r;
    return nv2a_vsh_float(u - 1u);                    /* inf -> FLT_MAX */
}

static inline float nv2a_vsh_mul(float a, float b)
{
    float r;
    a = nv2a_vsh_ftz(a);
    b = nv2a_vsh_ftz(b);
    r = a * b;
    if (NV2A_VSH_LIKELY(nv2a_vsh_normal(r)))
        return r;
    return nv2a_vsh_mul_edge(a, b, r);
}

/* a, b flushed; r = a + b is inf or NaN. */
static float nv2a_vsh_add_edge(float a, float b, float r)
{
    if (isnan(r))
        return nv2a_vsh_float(NV2A_VSH_NAN);
    if (isinf(a) || isinf(b))
        return r;
    return nv2a_vsh_float(nv2a_vsh_bits(r) - 1u);     /* inf -> FLT_MAX */
}

static inline float nv2a_vsh_add(float a, float b)
{
    float r;
    a = nv2a_vsh_ftz(a);
    b = nv2a_vsh_ftz(b);
    r = a + b;
    if (NV2A_VSH_LIKELY(nv2a_vsh_normal(r)))
        return r;
    if (!(nv2a_vsh_bits(r) & 0x7F800000u))
        return 0.0f;                                  /* zero or denormal: +0 */
    return nv2a_vsh_add_edge(a, b, r);
}

/* Sign-magnitude order as a signed integer: negative floats' magnitude bits
 * inverted, so -0 sorts just below +0 and NaNs beyond the infinities. */
static inline int32_t nv2a_vsh_key(float f)
{
    int32_t i = (int32_t)nv2a_vsh_bits(f);
    return i ^ (int32_t)((uint32_t)(i >> 31) & 0x7FFFFFFFu);
}

/* 1 if u is 0, else 0, for u < 2^31 + 1, without a branch. */
#define NV2A_VSH_IS0(u) (((u) - 1u) >> 31)

/* x with a denormal flushed to the zero of its sign, branch-free. */
static inline uint32_t nv2a_vsh_ftz_bits(uint32_t x)
{
    return x & ~(NV2A_VSH_IS0(x & 0x7F800000u) * 0x7FFFFFFFu);
}

/* The fast path, written as integer arithmetic so that compilers keep it
 * branch-free (and may vectorise a vec4 of it): the product of a and b
 * flushed, zero in giving +0 and underflow a zero of the product's sign.
 * Sets *edge for an inf or NaN out (with no zero in); the caller then redoes
 * the op with nv2a_vsh_mul. */
static inline float nv2a_vsh_mul_fast(float a, float b, uint32_t *edge)
{
    uint32_t ua = nv2a_vsh_ftz_bits(nv2a_vsh_bits(a));
    uint32_t ub = nv2a_vsh_ftz_bits(nv2a_vsh_bits(b));
    uint32_t u = nv2a_vsh_bits(nv2a_vsh_float(ua) * nv2a_vsh_float(ub));
    uint32_t e = u & 0x7F800000u;
    uint32_t zero_in = NV2A_VSH_IS0(ua & 0x7FFFFFFFu) | NV2A_VSH_IS0(ub & 0x7FFFFFFFu);
    u &= ~(NV2A_VSH_IS0(e) * 0x7FFFFFFFu) & (zero_in - 1u);
    *edge |= NV2A_VSH_IS0(e ^ 0x7F800000u) & (zero_in ^ 1u);
    return nv2a_vsh_float(u);
}

/* a + b flushed, a zero or denormal sum +0; *edge for inf or NaN out. */
static inline float nv2a_vsh_add_fast(float a, float b, uint32_t *edge)
{
    uint32_t ua = nv2a_vsh_ftz_bits(nv2a_vsh_bits(a));
    uint32_t ub = nv2a_vsh_ftz_bits(nv2a_vsh_bits(b));
    uint32_t u = nv2a_vsh_bits(nv2a_vsh_float(ua) + nv2a_vsh_float(ub));
    uint32_t e = u & 0x7F800000u;
    u &= NV2A_VSH_IS0(e) - 1u;
    *edge |= NV2A_VSH_IS0(e ^ 0x7F800000u);
    return nv2a_vsh_float(u);
}

static inline float nv2a_vsh_dot3(const float *a, const float *b)
{
    float r = nv2a_vsh_add(nv2a_vsh_mul(a[0], b[0]), nv2a_vsh_mul(a[1], b[1]));
    return nv2a_vsh_add(r, nv2a_vsh_mul(a[2], b[2]));
}

static inline void nv2a_vsh_splat(float *r, float x)
{
    r[0] = r[1] = r[2] = r[3] = x;
}

/* The arithmetic MAC ops, exactly, one scalar at a time: the slow path,
 * for when an inf or NaN turned up. */
static void nv2a_vsh_mac_exact(uint32_t op, const float *a, const float *b,
                                const float *c, float *r)
{
    int i;
    switch (op) {
    case NV2A_MAC_MUL: for (i = 0; i < 4; i++) r[i] = nv2a_vsh_mul(a[i], b[i]); break;
    case NV2A_MAC_ADD: for (i = 0; i < 4; i++) r[i] = nv2a_vsh_add(a[i], c[i]); break;
    case NV2A_MAC_MAD:
        for (i = 0; i < 4; i++)
            r[i] = nv2a_vsh_add(nv2a_vsh_mul(a[i], b[i]), c[i]);
        break;
    case NV2A_MAC_DP3: nv2a_vsh_splat(r, nv2a_vsh_dot3(a, b)); break;
    case NV2A_MAC_DPH: nv2a_vsh_splat(r, nv2a_vsh_add(nv2a_vsh_dot3(a, b), b[3])); break;
    case NV2A_MAC_DP4:
        nv2a_vsh_splat(r, nv2a_vsh_add(nv2a_vsh_dot3(a, b), nv2a_vsh_mul(a[3], b[3])));
        break;
    case NV2A_MAC_DST: r[1] = nv2a_vsh_mul(a[1], b[1]); break;
    }

}

/* ---- the fast path, four lanes at a time -------------------------------
 * The same rules as nv2a_vsh_mul_fast/add_fast, in a dozen vector ops a
 * vec4 where the scalar integer form costs about that per lane (3x slower
 * over a whole program). One body over a few lane ops: SSE2 intrinsics on
 * x86 (any compiler), GCC/Clang vector extensions elsewhere (NEON on ARM).
 * NV2A_VSH_NO_SIMD forces the scalar form; NV2A_VSH_VECEXT the vector
 * extensions on x86 too (both for the tests). */
#if !defined(NV2A_VSH_NO_SIMD) && !defined(NV2A_VSH_VECEXT) \
    && (defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
#include <emmintrin.h>
#define NV2A_VSH_SIMD 1
typedef __m128i nv2a_v4;
static inline nv2a_v4 nv2a_v4_load(const float *p)
{   /* four scalar loads: the interpreter writes its operands a component at
     * a time, and a 16-byte load of four 4-byte stores misses store
     * forwarding */
    return _mm_castps_si128(_mm_setr_ps(p[0], p[1], p[2], p[3]));
}
static inline void nv2a_v4_store(float *p, nv2a_v4 x) { _mm_storeu_ps(p, _mm_castsi128_ps(x)); }
static inline nv2a_v4 nv2a_v4_setf(float a, float b, float c, float d)
{ return _mm_castps_si128(_mm_setr_ps(a, b, c, d)); }
#define NV2A_V4_SET1(k)   _mm_set1_epi32((int)(k))
#define NV2A_V4_AND(a, b) _mm_and_si128(a, b)
#define NV2A_V4_OR(a, b)  _mm_or_si128(a, b)
#define NV2A_V4_XOR(a, b) _mm_xor_si128(a, b)
#define NV2A_V4_BIC(x, m) _mm_andnot_si128(m, x)            /* x & ~m */
#define NV2A_V4_EQ(a, b)  _mm_cmpeq_epi32(a, b)
#define NV2A_V4_LT(a, b)  _mm_cmplt_epi32(a, b)             /* signed */
#define NV2A_V4_ADD(a, b) _mm_add_epi32(a, b)
#define NV2A_V4_SRA31(a)  _mm_srai_epi32(a, 31)
#define NV2A_V4_FMUL(a, b) _mm_castps_si128(_mm_mul_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b)))
#define NV2A_V4_FADD(a, b) _mm_castps_si128(_mm_add_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b)))
#define NV2A_V4_MASK(a)   _mm_movemask_ps(_mm_castsi128_ps(a))  /* lane sign bits */
#elif !defined(NV2A_VSH_NO_SIMD) && (defined(__GNUC__) || defined(__clang__))
#define NV2A_VSH_SIMD 1
typedef uint32_t nv2a_v4 __attribute__((vector_size(16)));
typedef int32_t nv2a_v4i __attribute__((vector_size(16)));
typedef float nv2a_v4f __attribute__((vector_size(16)));
static inline nv2a_v4 nv2a_v4_load(const float *p)
{
    nv2a_v4 x = { nv2a_vsh_bits(p[0]), nv2a_vsh_bits(p[1]),
                  nv2a_vsh_bits(p[2]), nv2a_vsh_bits(p[3]) };
    return x;
}
static inline void nv2a_v4_store(float *p, nv2a_v4 x)
{
    p[0] = nv2a_vsh_float(x[0]); p[1] = nv2a_vsh_float(x[1]);
    p[2] = nv2a_vsh_float(x[2]); p[3] = nv2a_vsh_float(x[3]);
}
static inline nv2a_v4 nv2a_v4_setf(float a, float b, float c, float d)
{
    nv2a_v4 x = { nv2a_vsh_bits(a), nv2a_vsh_bits(b), nv2a_vsh_bits(c), nv2a_vsh_bits(d) };
    return x;
}
static inline int nv2a_v4_mask(nv2a_v4 a)
{
    return (int)((a[0] >> 31) | (a[1] >> 31) << 1 | (a[2] >> 31) << 2 | (a[3] >> 31) << 3);
}
#define NV2A_V4_SET1(k)   ((nv2a_v4){ (k), (k), (k), (k) })
#define NV2A_V4_AND(a, b) ((a) & (b))
#define NV2A_V4_OR(a, b)  ((a) | (b))
#define NV2A_V4_XOR(a, b) ((a) ^ (b))
#define NV2A_V4_BIC(x, m) ((x) & ~(m))
#define NV2A_V4_EQ(a, b)  ((nv2a_v4)((a) == (b)))
#define NV2A_V4_LT(a, b)  ((nv2a_v4)((nv2a_v4i)(a) < (nv2a_v4i)(b)))
#define NV2A_V4_ADD(a, b) ((a) + (b))
#define NV2A_V4_SRA31(a)  ((nv2a_v4)((nv2a_v4i)(a) >> 31))
#define NV2A_V4_FMUL(a, b) ((nv2a_v4)((nv2a_v4f)(a) * (nv2a_v4f)(b)))
#define NV2A_V4_FADD(a, b) ((nv2a_v4)((nv2a_v4f)(a) + (nv2a_v4f)(b)))
#define NV2A_V4_MASK(a)   nv2a_v4_mask(a)
#endif

#ifdef NV2A_VSH_SIMD
#define NV2A_V4_EXP  NV2A_V4_SET1(0x7F800000u)
#define NV2A_V4_MAG  NV2A_V4_SET1(0x7FFFFFFFu)
#define NV2A_V4_ZERO NV2A_V4_SET1(0u)

static inline nv2a_v4 nv2a_v4_ftz(nv2a_v4 x)
{
    return NV2A_V4_BIC(x, NV2A_V4_AND(NV2A_V4_EQ(NV2A_V4_AND(x, NV2A_V4_EXP), NV2A_V4_ZERO),
                                      NV2A_V4_MAG));
}

/* All-ones in the lanes that hold a denormal: |x| - 1 below 2^23 - 1, as a
 * signed compare with the sign bit flipped. */
static inline nv2a_v4 nv2a_v4_den(nv2a_v4 x)
{
    return NV2A_V4_LT(NV2A_V4_ADD(NV2A_V4_AND(x, NV2A_V4_MAG), NV2A_V4_MAG),
                      NV2A_V4_SET1(0x807FFFFFu));
}

/* Flushed a * b (a, b flushed already); *edge gets the inf/NaN lanes. */
static inline nv2a_v4 nv2a_v4_mul(nv2a_v4 ua, nv2a_v4 ub, int *edge)
{
    nv2a_v4 u = NV2A_V4_FMUL(ua, ub);
    nv2a_v4 e = NV2A_V4_AND(u, NV2A_V4_EXP);
    nv2a_v4 zin = NV2A_V4_OR(NV2A_V4_EQ(NV2A_V4_AND(ua, NV2A_V4_MAG), NV2A_V4_ZERO),
                             NV2A_V4_EQ(NV2A_V4_AND(ub, NV2A_V4_MAG), NV2A_V4_ZERO));
    u = NV2A_V4_BIC(u, NV2A_V4_AND(NV2A_V4_EQ(e, NV2A_V4_ZERO), NV2A_V4_MAG));
    u = NV2A_V4_BIC(u, zin);
    *edge |= NV2A_V4_MASK(NV2A_V4_BIC(NV2A_V4_EQ(e, NV2A_V4_EXP), zin));
    return u;
}

/* a + b (a, b flushed already), zero and denormal sums +0. */
static inline nv2a_v4 nv2a_v4_add(nv2a_v4 ua, nv2a_v4 ub, int *edge)
{
    nv2a_v4 u = NV2A_V4_FADD(ua, ub);
    nv2a_v4 e = NV2A_V4_AND(u, NV2A_V4_EXP);
    *edge |= NV2A_V4_MASK(NV2A_V4_EQ(e, NV2A_V4_EXP));
    return NV2A_V4_BIC(u, NV2A_V4_EQ(e, NV2A_V4_ZERO));
}

/* Sign-magnitude keys, as nv2a_vsh_key. */
static inline nv2a_v4 nv2a_v4_key(nv2a_v4 x)
{
    return NV2A_V4_XOR(x, NV2A_V4_AND(NV2A_V4_SRA31(x), NV2A_V4_MAG));
}

/* The MAC ops but MOV, ARL and NOP. Returns nonzero if an inf or NaN (or a
 * denormal in a dot product) came up, and r must be redone exactly. */
static inline int nv2a_vsh_mac_simd(uint32_t op, const float *a, const float *b,
                                    const float *c, float *r)
{
    nv2a_v4 va = nv2a_v4_load(a), vb = nv2a_v4_load(b), u, lt;
    int edge = 0;

    switch (op) {
    case NV2A_MAC_MIN: case NV2A_MAC_MAX: case NV2A_MAC_SLT: case NV2A_MAC_SGE:
        if (op == NV2A_MAC_MAX)       /* b < a ? a : b */
            lt = NV2A_V4_LT(nv2a_v4_key(vb), nv2a_v4_key(va));
        else                          /* a < b */
            lt = NV2A_V4_LT(nv2a_v4_key(va), nv2a_v4_key(vb));
        if (op <= NV2A_MAC_MAX)
            u = NV2A_V4_OR(NV2A_V4_AND(lt, va), NV2A_V4_BIC(vb, lt));
        else if (op == NV2A_MAC_SLT)  /* 1.0 where a < b */
            u = NV2A_V4_AND(lt, NV2A_V4_SET1(0x3F800000u));
        else                          /* 1.0 where not */
            u = NV2A_V4_BIC(NV2A_V4_SET1(0x3F800000u), lt);
        break;
    case NV2A_MAC_ADD:
        u = nv2a_v4_add(nv2a_v4_ftz(va), nv2a_v4_ftz(nv2a_v4_load(c)), &edge);
        break;
    case NV2A_MAC_MAD:
        u = nv2a_v4_mul(nv2a_v4_ftz(va), nv2a_v4_ftz(vb), &edge);
        u = nv2a_v4_add(u, nv2a_v4_ftz(nv2a_v4_load(c)), &edge);
        break;
    case NV2A_MAC_DP3: case NV2A_MAC_DPH: case NV2A_MAC_DP4: {
        /* ((x + y) + z) + w of the products, as plain float ops: the same
         * unless an operand, product or partial sum is denormal (flushed on
         * hardware; then redone exactly) or the sum is zero (+0) or inf/NaN.
         * A zero operand gives a +-0 product, which leaves the sum alone;
         * 0 * inf gives NaN, caught at the end. */
        float pf[4], s1, s2, s3;
        uint32_t u3;
        nv2a_v4 pr = NV2A_V4_FMUL(va, vb);
        nv2a_v4 den = NV2A_V4_OR(NV2A_V4_OR(nv2a_v4_den(va), nv2a_v4_den(vb)), nv2a_v4_den(pr));
        edge = NV2A_V4_MASK(den) & (op == NV2A_MAC_DP4 ? 0xF : 0x7);
        nv2a_v4_store(pf, pr);
        s1 = pf[0] + pf[1];
        s2 = s1 + pf[2];
        s3 = op == NV2A_MAC_DP3 ? s2 : s2 + (op == NV2A_MAC_DP4 ? pf[3] : b[3]);
        edge |= NV2A_V4_MASK(nv2a_v4_den(nv2a_v4_setf(s1, s2,
                                        op == NV2A_MAC_DPH ? b[3] : 0.0f, 0.0f)));
        u3 = nv2a_vsh_bits(s3);
        edge |= (u3 & 0x7F800000u) == 0x7F800000u;
        u3 &= NV2A_VSH_IS0(u3 & 0x7F800000u) - 1u;
        u = NV2A_V4_SET1(u3);
        break;
    }
    default:                          /* MUL, DST */
        u = nv2a_v4_mul(nv2a_v4_ftz(va), nv2a_v4_ftz(vb), &edge);
        if (op == NV2A_MAC_DST) {
            nv2a_v4_store(r, u);
            r[0] = 1.0f; r[2] = a[2]; r[3] = b[3];
            return edge & 2;
        }
        break;
    }
    nv2a_v4_store(r, u);
    return edge;
}
#endif

/* The MAC unit: r = op(a, b, c). Returns whether op writes a result (NOP and
 * ARL do not; ARL's a0 is nv2a_vsh_arl). */
static inline int nv2a_vsh_alu_mac(uint32_t op, const float *a, const float *b,
                                   const float *c, float *r)
{
    uint32_t edge = 0;
    float p[4], s;
    int i;
#ifdef NV2A_VSH_SIMD
    if (op >= NV2A_MAC_MUL && op <= NV2A_MAC_SGE) {
        if (nv2a_vsh_mac_simd(op, a, b, c, r))
            nv2a_vsh_mac_exact(op, a, b, c, r);
        return 1;
    }
#endif
    switch (op) {
    case NV2A_MAC_MOV: for (i = 0; i < 4; i++) r[i] = a[i]; return 1;
    case NV2A_MAC_MUL:
        for (i = 0; i < 4; i++) r[i] = nv2a_vsh_mul_fast(a[i], b[i], &edge);
        break;
    case NV2A_MAC_ADD:
        for (i = 0; i < 4; i++) r[i] = nv2a_vsh_add_fast(a[i], c[i], &edge);
        break;
    case NV2A_MAC_MAD:
        for (i = 0; i < 4; i++)
            r[i] = nv2a_vsh_add_fast(nv2a_vsh_mul_fast(a[i], b[i], &edge), c[i], &edge);
        break;
    case NV2A_MAC_DP3: case NV2A_MAC_DPH: case NV2A_MAC_DP4:
        for (i = 0; i < 4; i++) p[i] = nv2a_vsh_mul_fast(a[i], b[i], &edge);
        s = nv2a_vsh_add_fast(nv2a_vsh_add_fast(p[0], p[1], &edge), p[2], &edge);
        if (op != NV2A_MAC_DP3)
            s = nv2a_vsh_add_fast(s, op == NV2A_MAC_DP4 ? p[3] : b[3], &edge);
        nv2a_vsh_splat(r, s);
        break;
    case NV2A_MAC_DST:
        r[0] = 1.0f; r[1] = nv2a_vsh_mul_fast(a[1], b[1], &edge);
        r[2] = a[2]; r[3] = b[3];
        break;
    case NV2A_MAC_MIN:
        for (i = 0; i < 4; i++) r[i] = nv2a_vsh_key(a[i]) < nv2a_vsh_key(b[i]) ? a[i] : b[i];
        return 1;
    case NV2A_MAC_MAX:
        for (i = 0; i < 4; i++) r[i] = nv2a_vsh_key(a[i]) > nv2a_vsh_key(b[i]) ? a[i] : b[i];
        return 1;
    case NV2A_MAC_SLT:
        for (i = 0; i < 4; i++) r[i] = nv2a_vsh_key(a[i]) < nv2a_vsh_key(b[i]) ? 1.0f : 0.0f;
        return 1;
    case NV2A_MAC_SGE:
        for (i = 0; i < 4; i++) r[i] = nv2a_vsh_key(a[i]) < nv2a_vsh_key(b[i]) ? 0.0f : 1.0f;
        return 1;
    default:
        return 0;
    }
    if (edge)
        nv2a_vsh_mac_exact(op, a, b, c, r);
    return 1;
}

/* ARL's a0 from x: floor(x), no bias: the XDK's rule; xemu's floor(x + 0.001)
 * turns Midtown Madness 3's 58.999996 into 59 (xemu #2362; the cases are
 * tests/nv2a_vsh/hw/hw_programs.h k_arl_rule). x is flushed first: -denormal
 * gives c[0], not c[-1] [verified, the hardware records]. NaN, inf and
 * anything too big to be an index (FLT_MAX [verified]) address outside the
 * constants, which reads 0. */
static inline int nv2a_vsh_arl(float x)
{
    float f = floorf(nv2a_vsh_ftz(x));
    return f >= -4096.0f && f <= 4096.0f ? (int)f : 0x40000000;
}

/* 1/x: NaN in gives 0x7FFFFFFF, +-0 gives +-inf, 1 exactly 1. */
static inline float nv2a_vsh_rcp(float x)
{
    x = nv2a_vsh_ftz(x);
    if (isnan(x))
        return nv2a_vsh_float(NV2A_VSH_NAN);
    if (x == 1.0f)
        return 1.0f;
    if (x == 0.0f)
        return nv2a_vsh_float(nv2a_vsh_bits(x) | 0x7F800000u);
    return nv2a_vsh_ftz(1.0f / x);
}

/* The ILU: r = op(c), every op but MOV and LIT reading c.x. Returns whether
 * op writes a result (NOP does not). */
static inline int nv2a_vsh_alu_ilu(uint32_t op, const float *c, float *r)
{
    float x = c[0];
    switch (op) {
    case NV2A_ILU_MOV:
        r[0] = c[0]; r[1] = c[1]; r[2] = c[2]; r[3] = c[3];
        return 1;
    case NV2A_ILU_RCP:
        nv2a_vsh_splat(r, nv2a_vsh_rcp(x));
        return 1;
    case NV2A_ILU_RCC: {
        /* 1/x, its magnitude clamped to [2^-64, 2^64]; NaN stays NaN */
        float q = nv2a_vsh_rcp(x);
        uint32_t u = nv2a_vsh_bits(q), m = u & 0x7FFFFFFFu;
        if (m <= 0x7F800000u) {
            m = m < 0x1F800000u ? 0x1F800000u : m > 0x5F800000u ? 0x5F800000u : m;
            q = nv2a_vsh_float((u & NV2A_VSH_SIGN) | m);
        }
        nv2a_vsh_splat(r, q);
        return 1;
    }
    case NV2A_ILU_RSQ: {
        /* 1/sqrt(|x|): NaN 0x7FFFFFFF, 0 +inf, 1 exactly 1 */
        float t = fabsf(nv2a_vsh_ftz(x)), q;
        if (isnan(t)) q = nv2a_vsh_float(NV2A_VSH_NAN);
        else if (t == 1.0f) q = 1.0f;
        else if (t == 0.0f) q = INFINITY;
        else q = nv2a_vsh_ftz(1.0f / sqrtf(t));
        nv2a_vsh_splat(r, q);
        return 1;
    }
    case NV2A_ILU_EXP: {
        /* (2^floor(x), x - floor(x), 2^x, 1) */
        float f;
        r[3] = 1.0f;
        if (isnan(x)) {
            r[0] = INFINITY; r[1] = x; r[2] = nv2a_vsh_float(NV2A_VSH_NAN);
            return 1;
        }
        x = nv2a_vsh_ftz(x);
        if (isinf(x)) {
            r[0] = r[2] = x > 0.0f ? INFINITY : 0.0f;
            r[1] = 0.0f;
            return 1;
        }
        /* A negative x is rounded toward -inf to a multiple of 2^-23 before
         * the fraction is taken; one above -2^-23 gives (1, 1, 1, 1). */
        if (x < 0.0f && x > -8388608.0f) {
            if (x > -1.0f / 8388608.0f) {
                nv2a_vsh_splat(r, 1.0f);
                return 1;
            }
            x = floorf(x * 8388608.0f) / 8388608.0f;
        }
        f = floorf(x);
        r[0] = nv2a_vsh_ftz(exp2f(f));
        r[1] = x - f;
        r[2] = nv2a_vsh_ftz(exp2f(x));
        return 1;
    }
    case NV2A_ILU_LOG: {
        /* (exponent, mantissa in [1, 2), log2 |x|, 1) */
        float t = fabsf(nv2a_vsh_ftz(x));
        r[3] = 1.0f;
        if (isnan(t)) {
            r[0] = r[1] = r[2] = t;
        } else if (t == 0.0f) {
            r[0] = -INFINITY; r[1] = 1.0f; r[2] = -INFINITY;
        } else if (isinf(t)) {
            r[0] = INFINITY; r[1] = 1.0f; r[2] = INFINITY;
        } else {
            uint32_t u = nv2a_vsh_bits(t);
            r[0] = (float)((int32_t)(u >> 23) - 127);
            r[1] = nv2a_vsh_float((u & 0x7FFFFFu) | 0x3F800000u);
            r[2] = log2f(t);
        }
        return 1;
    }
    case NV2A_ILU_LIT: {
        /* (1, N.L, N.L > 0 ? N.H^power : 0, 1), c = (N.L, N.H, -, power) */
        float nh, p, q;
        r[0] = r[3] = 1.0f;
        r[1] = r[2] = 0.0f;
        if (nv2a_vsh_key(x) <= 0)
            return 1;
        r[1] = x;                     /* unflushed, but a denormal N.L ... */
        if (!(nv2a_vsh_bits(x) & 0x7F800000u))
            return 1;                 /* ... gives no specular */
        nh = nv2a_vsh_ftz(c[1]);
        if (!isnan(nh) && (nv2a_vsh_bits(nh) & NV2A_VSH_SIGN))
            nh = 0.0f;                /* negative N.H (-0 too) is 0; NaN is not */
        p = nv2a_vsh_ftz(c[3]);
        if (isnan(p)) {
            r[2] = nv2a_vsh_float(NV2A_VSH_NAN);
            return 1;
        }
        p = p < -128.0f ? -128.0f : p > 128.0f ? 128.0f : p;
        q = powf(nh, p);
        r[2] = isnan(q) ? nv2a_vsh_float(NV2A_VSH_NAN) : nv2a_vsh_ftz(q);
        return 1;
    }
    default:
        return 0;
    }
}

#endif

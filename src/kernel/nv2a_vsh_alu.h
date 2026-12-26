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
 *  - MAD is MUL then ADD, the product truncated and flushed in between; the
 *    dot products sum their truncated products in one go;
 *  - MIN, MAX, SLT and SGE order floats as sign-magnitude integers: -0 < +0,
 *    a positive NaN is above +inf, so MIN(1.5, NaN) = 1.5;
 *  - the multiplier truncates, and the adder sums in a 29-bit window and
 *    truncates (the MAC's rounding, below: from abaire's rounding probes).
 *
 * Global FTZ/DAZ (MXCSR) would be wrong here: the FPU is shared with the
 * recompiled game's code, and MOV/MIN/MAX must keep denormals anyway. So the
 * flushing is done on the bits, and the truncation in doubles (no rounding
 * mode is changed). The compares run four lanes at once (SSE2, or GCC/Clang
 * vector extensions); the arithmetic one scalar at a time. Cost, by
 * nv2a-vsh-bench (x86-64): see ANTBOX.md "ILU tables and MAC rounding".
 *
 * The ILU's z results for EXP (2^x), LOG (log2 of |x|) and LIT (N.H^power)
 * are the hardware's own approximations: two 33-entry tables, interpolated
 * linearly (nv2a_vsh_exp2_z, nv2a_vsh_log2_z, nv2a_vsh_lit_z below). Ported
 * from abaire/nv2a_vsh_cpu src/nv2a_vsh_cpu.c, commit 1ae9f755 ("ILU:
 * table-based z for EXP, LOG and LIT", PatrickvL, Unlicense), fitted there
 * to the hardware records of nxdk_pgraph_tests' vertex_shader_ilu_precision
 * (EXPP_Z, LOGP_Z, LIT_Z); here also checked against nxdk_low_level_nv2a_tests'
 * rounding probes (ada595a2, Unlicense; tests/nv2a_vsh/hw/rounding.h). EXPP
 * and LOGP match every record bit for bit. LIT's p * log2(N.H) goes through
 * the MAC's truncating multiplier here (upstream rounds it), which matches
 * the power 127.9998 record too; the one left is N.H sqrt(2), power
 * -127.9961 (z 0x1F7FBC78, hardware 0x1F7FB702: one table step) [guess: the
 * hardware forms a negative product's fraction otherwise]. RSQ is still
 * 1/sqrtf, within an ulp or two of hardware.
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

/* ---- the MAC's rounding ------------------------------------------------
 * The multiplier truncates toward zero; the adder (ADD, MAD's add and the
 * dot products' sum, two to four addends) aligns every addend to the
 * largest one's leading bit, cuts each to a multiple of 2^-28 of that bit
 * (a 29-bit window, no sticky bit), sums them exactly and truncates the sum
 * toward zero. MAD and the dot products add the truncated products. This is
 * abaire's "win_rz" model in nxdk_low_level_nv2a_tests
 * src/vsh_tests/vsh_rounding_common.h (commits 94dd5145, ada595a2,
 * Unlicense), which every one of its MUL, ADD, MAD, DST, DP3, DPH and DP4
 * probes measured on a Xbox matches [verified: tests/nv2a_vsh/hw/rounding.h,
 * nv2a-vsh-hw]. Truncation also gives the saturation rule above: a finite
 * result past FLT_MAX truncates to FLT_MAX.
 *
 * Done in doubles: a product of two floats is exact in one, and so is a
 * windowed sum (at most 31 bits); truncating a double to a float is masking
 * its low 29 mantissa bits, after which the conversion is exact. */

/* d (a finite, exact or windowed result) truncated toward zero to a float;
 * below 2^-126 a zero of d's sign; at or past 2^128 +-FLT_MAX. */
static inline float nv2a_vsh_trunc(double d)
{
    uint64_t u;
    memcpy(&u, &d, sizeof u);
    if (NV2A_VSH_LIKELY((u >> 52 & 0x7FF) - (1023 - 126) < 254u)) {
        u &= ~(((uint64_t)1 << 29) - 1);
        memcpy(&d, &u, sizeof d);
        return (float)d;
    }
    if ((u >> 52 & 0x7FF) < 1023 - 126)
        return nv2a_vsh_float((uint32_t)(u >> 32) & NV2A_VSH_SIGN);
    return nv2a_vsh_float(((uint32_t)(u >> 32) & NV2A_VSH_SIGN) | 0x7F7FFFFFu);
}

/* 1 if x (flushed) is inf or NaN. */
#define NV2A_VSH_ODD(u) (((u) & 0x7F800000u) == 0x7F800000u)

/* The multiplier: a * b, flushed inputs, truncated; zero times anything +0;
 * NaN 0x7FFFFFFF; inf times a nonzero inf of the product's sign. */
static inline float nv2a_vsh_mul(float a, float b)
{
    uint32_t ua, ub;
    a = nv2a_vsh_ftz(a);
    b = nv2a_vsh_ftz(b);
    ua = nv2a_vsh_bits(a);
    ub = nv2a_vsh_bits(b);
    if (!(ua & 0x7FFFFFFFu) || !(ub & 0x7FFFFFFFu))
        return 0.0f;                                  /* 0 * inf, 0 * NaN too */
    if (NV2A_VSH_ODD(ua) || NV2A_VSH_ODD(ub)) {
        float r = a * b;
        return isnan(r) ? nv2a_vsh_float(NV2A_VSH_NAN) : r;
    }
    return nv2a_vsh_trunc((double)a * (double)b);
}

/* The adder: the sum of t[0..n-1] (flushed, or flushed here), n <= 4, in
 * the 29-bit window; a zero or denormal sum is +0. With an inf or NaN
 * addend, IEEE's inf/NaN (inf - inf NaN), NaN as 0x7FFFFFFF. */
static inline float nv2a_vsh_sum(const float *t, int n)
{
    uint32_t u[4], lead = 0, odd = 0;
    double s = 0.0;
    float r;
    int i;
    for (i = 0; i < n; i++) {
        uint32_t e;
        u[i] = nv2a_vsh_ftz_bits(nv2a_vsh_bits(t[i]));
        e = u[i] >> 23 & 0xFFu;
        odd |= e == 0xFFu;
        lead = e > lead ? e : lead;
    }
    if (odd) {
        r = 0.0f;
        for (i = 0; i < n; i++)
            r += nv2a_vsh_float(u[i]);
        return isnan(r) ? nv2a_vsh_float(NV2A_VSH_NAN) : r;
    }
    for (i = 0; i < n; i++) {
        /* the bits below the window cleared (a zero addend stays zero) */
        int k = (int)lead - (int)(u[i] >> 23 & 0xFFu) - 5;
        k = k < 0 ? 0 : k;
        s += (double)nv2a_vsh_float(k < 24 ? u[i] & (0xFFFFFFFFu << k) : 0u);
    }
    r = nv2a_vsh_trunc(s);
    return nv2a_vsh_float(nv2a_vsh_bits(r) & (NV2A_VSH_IS0(nv2a_vsh_bits(r) & 0x7F800000u) - 1u));
}

static inline float nv2a_vsh_add(float a, float b)
{
    float t[2];
    t[0] = a;
    t[1] = b;
    return nv2a_vsh_sum(t, 2);
}

static inline void nv2a_vsh_splat(float *r, float x)
{
    r[0] = r[1] = r[2] = r[3] = x;
}

/* DP3 (n 3), DP4 (4) and DPH (5: b.w as the fourth addend). */
static inline float nv2a_vsh_dot(const float *a, const float *b, int n)
{
    float t[4];
    int i;
    for (i = 0; i < 3; i++)
        t[i] = nv2a_vsh_mul(a[i], b[i]);
    t[3] = n == 4 ? nv2a_vsh_mul(a[3], b[3]) : b[3];
    return nv2a_vsh_sum(t, n == 3 ? 3 : 4);
}

/* The arithmetic MAC ops, one scalar at a time. */
static inline void nv2a_vsh_mac_arith(uint32_t op, const float *a, const float *b,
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
    case NV2A_MAC_DP3: nv2a_vsh_splat(r, nv2a_vsh_dot(a, b, 3)); break;
    case NV2A_MAC_DPH: nv2a_vsh_splat(r, nv2a_vsh_dot(a, b, 5)); break;
    case NV2A_MAC_DP4: nv2a_vsh_splat(r, nv2a_vsh_dot(a, b, 4)); break;
    case NV2A_MAC_DST:
        r[0] = 1.0f; r[1] = nv2a_vsh_mul(a[1], b[1]);
        r[2] = a[2]; r[3] = b[3];
        break;
    }
}

/* ---- the compares, four lanes at a time ---------------------------------
 * MIN, MAX, SLT and SGE as integer compares of sign-magnitude keys: SSE2
 * intrinsics on x86 (any compiler), GCC/Clang vector extensions elsewhere
 * (NEON on ARM). NV2A_VSH_NO_SIMD forces the scalar form; NV2A_VSH_VECEXT
 * the vector extensions on x86 too (both for the tests). */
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
#define NV2A_V4_SET1(k)   _mm_set1_epi32((int)(k))
#define NV2A_V4_AND(a, b) _mm_and_si128(a, b)
#define NV2A_V4_OR(a, b)  _mm_or_si128(a, b)
#define NV2A_V4_XOR(a, b) _mm_xor_si128(a, b)
#define NV2A_V4_BIC(x, m) _mm_andnot_si128(m, x)            /* x & ~m */
#define NV2A_V4_EQ(a, b)  _mm_cmpeq_epi32(a, b)
#define NV2A_V4_LT(a, b)  _mm_cmplt_epi32(a, b)             /* signed */
#define NV2A_V4_SRA31(a)  _mm_srai_epi32(a, 31)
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
#define NV2A_V4_SET1(k)   ((nv2a_v4){ (k), (k), (k), (k) })
#define NV2A_V4_AND(a, b) ((a) & (b))
#define NV2A_V4_OR(a, b)  ((a) | (b))
#define NV2A_V4_XOR(a, b) ((a) ^ (b))
#define NV2A_V4_BIC(x, m) ((x) & ~(m))
#define NV2A_V4_EQ(a, b)  ((nv2a_v4)((a) == (b)))
#define NV2A_V4_LT(a, b)  ((nv2a_v4)((nv2a_v4i)(a) < (nv2a_v4i)(b)))
#define NV2A_V4_SRA31(a)  ((nv2a_v4)((nv2a_v4i)(a) >> 31))
#endif

#ifdef NV2A_VSH_SIMD
#define NV2A_V4_MAG  NV2A_V4_SET1(0x7FFFFFFFu)

/* Sign-magnitude keys, as nv2a_vsh_key. */
static inline nv2a_v4 nv2a_v4_key(nv2a_v4 x)
{
    return NV2A_V4_XOR(x, NV2A_V4_AND(NV2A_V4_SRA31(x), NV2A_V4_MAG));
}

/* MIN, MAX, SLT and SGE, four lanes at once. */
static inline void nv2a_vsh_mac_cmp_simd(uint32_t op, const float *a, const float *b, float *r)
{
    nv2a_v4 va = nv2a_v4_load(a), vb = nv2a_v4_load(b), u, lt;
    if (op == NV2A_MAC_MAX)           /* b < a ? a : b */
        lt = NV2A_V4_LT(nv2a_v4_key(vb), nv2a_v4_key(va));
    else                              /* a < b */
        lt = NV2A_V4_LT(nv2a_v4_key(va), nv2a_v4_key(vb));
    if (op <= NV2A_MAC_MAX)
        u = NV2A_V4_OR(NV2A_V4_AND(lt, va), NV2A_V4_BIC(vb, lt));
    else if (op == NV2A_MAC_SLT)      /* 1.0 where a < b */
        u = NV2A_V4_AND(lt, NV2A_V4_SET1(0x3F800000u));
    else                              /* 1.0 where not */
        u = NV2A_V4_BIC(NV2A_V4_SET1(0x3F800000u), lt);
    nv2a_v4_store(r, u);
}
#endif

/* The MAC unit: r = op(a, b, c). Returns whether op writes a result (NOP and
 * ARL do not; ARL's a0 is nv2a_vsh_arl). */
static inline int nv2a_vsh_alu_mac(uint32_t op, const float *a, const float *b,
                                   const float *c, float *r)
{
    int i;
    switch (op) {
    case NV2A_MAC_MOV: for (i = 0; i < 4; i++) r[i] = a[i]; return 1;
    case NV2A_MAC_MUL: case NV2A_MAC_ADD: case NV2A_MAC_MAD: case NV2A_MAC_DP3:
    case NV2A_MAC_DPH: case NV2A_MAC_DP4: case NV2A_MAC_DST:
        nv2a_vsh_mac_arith(op, a, b, c, r);
        return 1;
    case NV2A_MAC_MIN: case NV2A_MAC_MAX: case NV2A_MAC_SLT: case NV2A_MAC_SGE:
#ifdef NV2A_VSH_SIMD
        nv2a_vsh_mac_cmp_simd(op, a, b, r);
        return 1;
#else
        for (i = 0; i < 4; i++) {
            int lt = op == NV2A_MAC_MAX ? nv2a_vsh_key(b[i]) < nv2a_vsh_key(a[i])
                                        : nv2a_vsh_key(a[i]) < nv2a_vsh_key(b[i]);
            r[i] = op <= NV2A_MAC_MAX ? (lt ? a[i] : b[i])
                 : op == NV2A_MAC_SLT ? (lt ? 1.0f : 0.0f) : (lt ? 0.0f : 1.0f);
        }
        return 1;
#endif
    default:
        return 0;
    }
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

/* 1/x: NaN in gives 0x7FFFFFFF, +-0 gives +-inf, 1 exactly 1; otherwise
 * truncated toward zero, not rounded. nxdk_low_level_nv2a_tests' RCP
 * probes (688dc6b2, Unlicense; tests/nv2a_vsh/hw/rounding.h): 27 of 36
 * are 1/x truncated [verified]; the other 9 (1 + a few ulps, and quotients
 * up to ~0.25 ulp above a float) are one ulp lower still, the hardware's
 * iteration falling short; not modelled [guess: its seed table unknown].
 * The double quotient is never within 2^-29 ulp of a float unless exact,
 * so truncating it truncates 1/x. */
static inline float nv2a_vsh_rcp(float x)
{
    double q;
    uint64_t u;
    x = nv2a_vsh_ftz(x);
    if (isnan(x))
        return nv2a_vsh_float(NV2A_VSH_NAN);
    if (x == 1.0f)
        return 1.0f;
    if (x == 0.0f)
        return nv2a_vsh_float(nv2a_vsh_bits(x) | 0x7F800000u);
    q = 1.0 / (double)x;
    if (fabs(q) < 0x1p-126)
        return nv2a_vsh_float(nv2a_vsh_bits(x) & NV2A_VSH_SIGN);
    memcpy(&u, &q, sizeof u);
    u &= ~(((uint64_t)1 << 29) - 1);
    memcpy(&q, &u, sizeof q);
    return (float)q;      /* |1/x| < 2^127: always a float */
}

/* ---- the ILU's tables (abaire/nv2a_vsh_cpu 1ae9f755, Unlicense) ------ */

/* 2^(j / 32)'s 23-bit mantissa fraction, j = 0..32. */
static const uint32_t nv2a_vsh_exp2_tab[33] = {
    0x000000, 0x02CE00, 0x05AA00, 0x089800, 0x0B9600, 0x0EA400, 0x11C400,
    0x14F600, 0x183800, 0x1B8E00, 0x1EF600, 0x227000, 0x25FE00, 0x29A200,
    0x2D5800, 0x312400, 0x350600, 0x38FC00, 0x3D0800, 0x412C00, 0x456800,
    0x49BA00, 0x4E2400, 0x52A800, 0x574600, 0x5BFC00, 0x60CE00, 0x65B800,
    0x6AC200, 0x6FE400, 0x752600, 0x7A8800, 0x7FFE00,
};

/* log2(1 + j / 32) * 2^18, j = 0..32. */
static const uint32_t nv2a_vsh_log2_tab[33] = {
    0x00000, 0x02DB6, 0x059BD, 0x08493, 0x0AE2D, 0x0D6A6, 0x0FE20, 0x12468,
    0x149CE, 0x16E47, 0x191DF, 0x1B4A1, 0x1D696, 0x1F7C9, 0x2183F, 0x23804,
    0x2571E, 0x27592, 0x2936B, 0x2B0AB, 0x2CD5A, 0x2E97C, 0x3051A, 0x32035,
    0x33AD3, 0x354F7, 0x36EA9, 0x387E9, 0x3A0BD, 0x3B928, 0x3D12B, 0x3E8D5,
    0x3FFFF,
};

/* 2^p for a finite p: 2^floor(p) times the table's 2^f, f = p - floor(p)
 * truncated to 13 bits and interpolated between entries. Below 2^-126 is
 * +0; an exponent of 128 or more +inf. */
static inline float nv2a_vsh_exp2_z(float p)
{
    float fl = floorf(p);
    uint32_t F, j, r, a, b;
    if (fl < -126.0f)
        return 0.0f;
    if (fl > 127.0f)
        return nv2a_vsh_float(0x7F800000u);
    F = (uint32_t)((p - fl) * 8192.0f);
    if (F > 8191u)
        F = 8191u;
    j = F >> 8;
    r = F & 255u;
    a = nv2a_vsh_exp2_tab[j];
    b = nv2a_vsh_exp2_tab[j + 1];
    return nv2a_vsh_float((uint32_t)((int32_t)fl + 127) << 23 | (a + (((b - a) * r) >> 8)));
}

/* log2 of a positive normal float, its bits u: the exponent plus the
 * table's log2 of the mantissa (top 13 bits, interpolated), exact in units
 * of 2^-26, truncated toward zero to a float. */
static inline float nv2a_vsh_log2_z(uint32_t u)
{
    int32_t e = (int32_t)(u >> 23) - 127;
    uint32_t F = (u & 0x7FFFFFu) >> 10, j = F >> 8, r = F & 255u;
    uint32_t la = nv2a_vsh_log2_tab[j], lb = nv2a_vsh_log2_tab[j + 1];
    int64_t sum = (int64_t)e * (1 << 26) + (int64_t)(la * 256u + (lb - la) * r);
    uint64_t mag = sum < 0 ? (uint64_t)-sum : (uint64_t)sum, top;
    int m = 0;
    if (!mag)
        return 0.0f;
    while (mag >> (m + 1))
        m++;
    top = m >= 23 ? mag >> (m - 23) : mag << (23 - m);
    return nv2a_vsh_float((sum < 0 ? NV2A_VSH_SIGN : 0u) | (uint32_t)(m - 26 + 127) << 23
                          | ((uint32_t)top & 0x7FFFFFu));
}

/* LIT's z: nh^p for nh at or above +0 (or NaN), p not NaN: 2^(p log2 nh)
 * through the two tables, p clamped to [-128, 128 - 2^-17]. */
static inline float nv2a_vsh_lit_z(float nh, float p)
{
    float l;
    if (p == 0.0f)
        return 1.0f;
    if (isnan(nh))
        return nv2a_vsh_float(NV2A_VSH_NAN);
    if (nh == 0.0f)
        return p < 0.0f ? INFINITY : 0.0f;
    if (isinf(nh))
        return p < 0.0f ? 0.0f : INFINITY;
    p = p < -128.0f ? -128.0f : p > nv2a_vsh_float(0x42FFFFFFu) ? nv2a_vsh_float(0x42FFFFFFu) : p;
    l = nv2a_vsh_trunc((double)nv2a_vsh_log2_z(nv2a_vsh_bits(nh)) * (double)p);
    return l >= 128.0f ? INFINITY : nv2a_vsh_exp2_z(l);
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
        /* (2^floor(x), x - floor(x), 2^x from the table, 1) */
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
        r[2] = nv2a_vsh_exp2_z(x);
        return 1;
    }
    case NV2A_ILU_LOG: {
        /* (exponent, mantissa in [1, 2), log2 |x| from the table, 1) */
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
            r[2] = nv2a_vsh_log2_z(u);
        }
        return 1;
    }
    case NV2A_ILU_LIT: {
        /* (1, N.L, N.L > 0 ? N.H^power : 0, 1), c = (N.L, N.H, -, power) */
        float nh, p;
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
        r[2] = nv2a_vsh_lit_z(nh, p);
        return 1;
    }
    default:
        return 0;
    }
}

#endif

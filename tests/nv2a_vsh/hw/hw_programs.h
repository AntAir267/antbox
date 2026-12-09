/*
 * The hardware records (expectations.h) as vertex programs, for whatever
 * runs them: the CPU interpreter (../nv2a_vsh_hw_test.c) and the GPU's
 * GLSL (tests/nv2a_backend_smoke/vsh_hw_gpu.c).
 *
 * hw_build() writes record e in the shape of the hardware test program that
 * measured it (abaire/nxdk_low_level_nv2a_tests src/vsh_tests/
 * vsh_compute_exc_*.vsh, vsh_compute_round_*.vsh, vsh_a0_relative.vsh):
 * operands loaded as raw bits into c[96..] or v1, the op written straight
 * to c[184..191] (constant writes enabled), ending in mov oPos, v0 (final).
 * The program goes to hw_prog, the constants to hw_cst, the inputs to hw_in;
 * *where says which register and component hold the result. The encoder
 * writes fields at xemu vsh.c's positions, as test_main.c's does,
 * independently of any decoder.
 *
 * hw_expected(), hw_approx() and hw_known() say what counts as a match.
 *
 * Include after nv2a_vsh_cpu.h (the slot, constant, input and output
 * numbers) and with expectations.h's directory on the include path.
 */
#ifndef NV2A_VSH_HW_PROGRAMS_H
#define NV2A_VSH_HW_PROGRAMS_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#include "expectations.h"

/* ---- encoder ----------------------------------------------------------- */

enum { MUX_R = 1, MUX_V = 2, MUX_C = 3 };
enum { D_NONE, D_TEMP, D_CONST, D_OUT };
enum { MAC_MOV = 1, MAC_MUL, MAC_ADD, MAC_MAD, MAC_DP3, MAC_DPH, MAC_DP4,
       MAC_DST, MAC_MIN, MAC_MAX, MAC_SLT, MAC_SGE, MAC_ARL };
enum { ILU_RCP = 2, ILU_RCC, ILU_RSQ, ILU_EXP, ILU_LOG, ILU_LIT };

#define XYZW 0x1B
#define XXXX 0x00
#define YYYY 0x55
#define WWWW 0xFF
#define WZYX 0xE4
#define YXWZ 0x4E

typedef struct { int mux, reg, swz, neg; } Src;
typedef struct { int kind, idx, mask; } Dst;

static const Src NO_SRC = { 0, 0, XYZW, 0 };

static Src R_(int r, int swz) { Src s = { MUX_R, r, swz, 0 }; return s; }
static Src V_(int r, int swz) { Src s = { MUX_V, r, swz, 0 }; return s; }
static Src C_(int r, int swz) { Src s = { MUX_C, r, swz, 0 }; return s; }
static Src NEG(Src s) { s.neg = 1; return s; }
static Dst TEMP(int r, int mask) { Dst d = { D_TEMP, r, mask }; return d; }
static Dst CONST(int c) { Dst d = { D_CONST, c, 0xF }; return d; }
static Dst OUT(int o) { Dst d = { D_OUT, o, 0xF }; return d; }
static const Dst NO_DST = { D_NONE, 0, 0 };

static void put(uint32_t *w, int word, int shift, int bits, uint32_t v)
{
    w[word] &= ~(((1u << bits) - 1u) << shift);
    w[word] |= (v & ((1u << bits) - 1u)) << shift;
}

static inline uint32_t get(const uint32_t *w, int word, int shift, int bits)
{
    return (w[word] >> shift) & ((1u << bits) - 1u);
}

static void put_src(uint32_t *w, int which, Src s)
{
    uint32_t sw = (uint32_t)s.swz, n = (uint32_t)s.neg, m = (uint32_t)s.mux;
    uint32_t r = (uint32_t)s.reg;
    switch (which) {
    case 0:
        put(w, 1, 8, 1, n); put(w, 1, 0, 8, sw); put(w, 2, 26, 2, m);
        if (m == MUX_R) put(w, 2, 28, 4, r);
        break;
    case 1:
        put(w, 2, 25, 1, n); put(w, 2, 17, 8, sw); put(w, 2, 11, 2, m);
        if (m == MUX_R) put(w, 2, 13, 4, r);
        break;
    default:
        put(w, 2, 10, 1, n); put(w, 2, 2, 8, sw); put(w, 3, 28, 2, m);
        if (m == MUX_R) { put(w, 2, 0, 2, r >> 2); put(w, 3, 30, 2, r & 3); }
        break;
    }
    if (m == MUX_V) put(w, 1, 9, 4, r);
    if (m == MUX_C) put(w, 1, 13, 8, r);
}

static uint32_t hw_prog[NV2A_VSH_SLOTS][4];
static float hw_cst[NV2A_VSH_CONSTANTS][4];
static float hw_in[NV2A_VSH_INPUTS][4];
static int hw_n;

static uint32_t *next_insn(void)
{
    uint32_t *w = hw_prog[hw_n++];
    memset(w, 0, 16);
    return w;
}

static void dst_out(uint32_t *w, Dst d, int ilu_unit)
{
    if (d.kind == D_CONST || d.kind == D_OUT) {
        put(w, 3, 12, 4, (uint32_t)d.mask);
        put(w, 3, 11, 1, d.kind == D_OUT);
        put(w, 3, 3, 8, (uint32_t)d.idx);
        put(w, 3, 2, 1, (uint32_t)ilu_unit);
    }
}

/* MAC op d, a, b, c (each source in its own slot; ADD's second is slot C). */
static void mac(int op, Dst d, Src a, Src b, Src c)
{
    uint32_t *w = next_insn();
    put(w, 1, 21, 4, (uint32_t)op);
    put_src(w, 0, a); put_src(w, 1, b); put_src(w, 2, c);
    if (d.kind == D_TEMP) {
        put(w, 3, 20, 4, (uint32_t)d.idx); put(w, 3, 24, 4, (uint32_t)d.mask);
    }
    dst_out(w, d, 0);
}

/* ILU op d, c (alone in its instruction, so a temp goes to d's register). */
static void ilu(int op, Dst d, Src c)
{
    uint32_t *w = next_insn();
    put(w, 1, 25, 3, (uint32_t)op);
    put_src(w, 2, c);
    if (d.kind == D_TEMP) {
        put(w, 3, 20, 4, (uint32_t)d.idx); put(w, 3, 16, 4, (uint32_t)d.mask);
    }
    dst_out(w, d, 1);
}

static void mov(Dst d, Src a) { mac(MAC_MOV, d, a, NO_SRC, NO_SRC); }
static void op2(int op, Dst d, Src a, Src b)
{
    if (op == MAC_ADD) mac(op, d, a, NO_SRC, b);
    else mac(op, d, a, b, NO_SRC);
}

/* ---- building a record ------------------------------------------------- */

static void load(float *dst, const uint32_t *bits) { memcpy(dst, bits, 16); }

static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

static const struct { const char *name; int op, n; } k_simple[] = {
    { "MUL", MAC_MUL, 2 }, { "ADD", MAC_ADD, 2 }, { "MAD", MAC_MAD, 3 },
    { "DP3", MAC_DP3, 2 }, { "DPH", MAC_DPH, 2 }, { "DP4", MAC_DP4, 2 },
    { "MIN", MAC_MIN, 2 }, { "MAX", MAC_MAX, 2 }, { "SLT", MAC_SLT, 2 },
    { "SGE", MAC_SGE, 2 }, { "DST", MAC_DST, 2 },
    { "RCP", ILU_RCP, -1 }, { "RCC", ILU_RCC, -1 }, { "RSQ", ILU_RSQ, -1 },
    { "EXPP", ILU_EXP, -1 }, { "LOGP", ILU_LOG, -1 }, { "LIT", ILU_LIT, -1 },
};

#define HW_ARL_MARKERS 64
static uint32_t marker_bits(int i) { return 0x42C80000u + ((uint32_t)i << 16); }

/* ARL just below an integer: AntBox's own cases, NOT measured on hardware
 * (the records above have no input within 0.001 of an integer). The rule
 * they hold, a0 = floor(x) with no bias, is the documented one for mov to
 * a0, and it is what
 * Midtown Madness 3 needs on a real Xbox: xemu issue #2362, where xemu's
 * floor(x + 0.001) turns 58.999996 (0x426BFFFF, the game's
 * (2048 * 0.0078125 + 1536) * 0.038015462458134) into 59 and corrupts the
 * mesh, which the hardware does not. The bias came from xqemu PR #79 for a
 * host GPU's MUL that gave 16.99... where the hardware's gives 17; the
 * interpreter and the GLSL do the hardware's rounded MUL, so 17/255 * 255
 * is exactly 17 there. [verified: XDK text, the MM3 report; hardware
 * measurement of these inputs: none] */
#define ARL_REC(name, bits, idx) \
    { "arl_rule", "ARL", name, 0, {bits, bits, bits, bits}, {0, 0, 0, 0}, \
      {0, 0, 0, 0}, 0, idx }
static const HwRecord k_arl_rule[] = {
    ARL_REC("0.9995", 0x3F7FDF3Bu, 0),
    ARL_REC("1 - 2^-24", 0x3F7FFFFFu, 0),
    ARL_REC("2.9995", 0x403FF7CFu, 2),
    ARL_REC("7 - 2^-21", 0x40DFFFFFu, 6),
    ARL_REC("7", 0x40E00000u, 7),
    ARL_REC("16.9995", 0x4187FEFAu, 16),
    ARL_REC("17", 0x41880000u, 17),
    ARL_REC("MM3 58.999996", 0x426BFFFFu, 58),
    ARL_REC("63.9995", 0x427FFF7Du, 63),
};
#undef ARL_REC

/* Where a record's result is: c[idx] (const) or output register idx, and
 * the component. */
typedef struct { int is_out, idx, comp; } HwWhere;

/* mov oPos, v0 (final), as every hardware program ends. */
static void finish(void)
{
    mov(OUT(NV2A_VSH_O_POS), V_(0, XYZW));
    put(hw_prog[hw_n - 1], 3, 0, 1, 1);
}

static int built(HwWhere *where, int is_out, int idx, int comp)
{
    finish();
    where->is_out = is_out;
    where->idx = idx;
    where->comp = comp;
    return 1;
}

/* Builds record e (see the top). 0 if no program fits it. */
static int hw_build(const HwRecord *e, HwWhere *where)
{
    const char *op = e->op;
    int k = e->component;
    size_t i;

    memset(hw_cst, 0, sizeof hw_cst);
    memset(hw_in, 0, sizeof hw_in);
    hw_n = 0;
    if (!strcmp(e->group, "mov")) {
        /* vsh_compute_exc_mov.vsh, whole: c[184 + variant] */
        static const char *const variants[8] = {
            "MOV c", "MOV -c", "MOV c.wzyx", "MOV -c.yxwz",
            "MOV r0", "MOV -r0", "MOV v1", "MOV -v1",
        };
        load(hw_cst[96], e->a);
        load(hw_in[1], e->a);
        mov(CONST(184), C_(96, XYZW));
        mov(CONST(185), NEG(C_(96, XYZW)));
        mov(CONST(186), C_(96, WZYX));
        mov(CONST(187), NEG(C_(96, YXWZ)));
        mov(TEMP(0, 0xF), C_(96, XYZW));
        mov(CONST(188), R_(0, XYZW));
        mov(CONST(189), NEG(R_(0, XYZW)));
        mov(CONST(190), V_(1, XYZW));
        mov(CONST(191), NEG(V_(1, XYZW)));
        for (i = 0; i < 8; i++)
            if (!strcmp(op, variants[i]))
                return built(where, 0, 184 + (int)i, k);
        return 0;
    }
    if (!strcmp(op, "ARL")) {
        /* vsh_a0_relative.vsh: arl a0, v9; mov oD0, c[a0 + 0], with
         * distinct markers in c[0..7] (here c[0..63], for k_arl_rule) */
        for (i = 0; i < HW_ARL_MARKERS; i++) {
            uint32_t m[4] = { marker_bits((int)i), marker_bits((int)i),
                              marker_bits((int)i), marker_bits((int)i) };
            load(hw_cst[i], m);
        }
        load(hw_in[9], e->a);
        mac(MAC_ARL, NO_DST, V_(9, XYZW), NO_SRC, NO_SRC);
        mov(OUT(NV2A_VSH_O_D0), C_(0, XYZW));
        put(hw_prog[hw_n - 1], 3, 1, 1, 1);             /* A0X */
        return built(where, 1, NV2A_VSH_O_D0, k);
    }
    if (!strcmp(e->group, "mac") || !strcmp(e->group, "ilu")) {
        for (i = 0; i < sizeof k_simple / sizeof k_simple[0]; i++) {
            int o = k_simple[i].op;
            if (strcmp(op, k_simple[i].name))
                continue;
            load(hw_cst[96], e->a);
            load(hw_cst[97], e->b);
            load(hw_cst[98], e->c);
            if (k_simple[i].n < 0) {
                /* vsh_compute_exc_<op>.vsh: op c[188], c[96].x (LIT: c[96]) */
                ilu(o, CONST(188), C_(96, o == ILU_LIT ? XYZW : XXXX));
            } else if (k_simple[i].n == 2) {
                /* round_mul/add/dot/dst, exc_min/max/slt/sge:
                 * mov r0, c[96]; op c[188], r0, c[97] */
                mov(TEMP(0, 0xF), C_(96, XYZW));
                op2(o, CONST(188), R_(0, XYZW), C_(97, XYZW));
            } else {
                /* round_mad: mov r0, c[96]; mov r1, c[97]; mad c[188], r0, r1, c[98] */
                mov(TEMP(0, 0xF), C_(96, XYZW));
                mov(TEMP(1, 0xF), C_(97, XYZW));
                mac(o, CONST(188), R_(0, XYZW), R_(1, XYZW), C_(98, XYZW));
            }
            return built(where, 0, 188, k);
        }
        return 0;
    }
    if (!strcmp(e->group, "paths")) {
        /* vsh_compute_exc_paths_{attr,const}.vsh: A = v1, or c[98] via r0;
         * B = c[96]; C = c[97] via r1 */
        static const char *const ops[] = {
            "A * B", "B * A", "A * B + C", "B * A + C", "DP4(A, B)",
            "DP3(A, B)", "DPH(A, B)", "DPH(B, A)", "A + B", "MIN(A, B)",
            "MAX(A, B)",
        };
        Src A, B = C_(96, XYZW), C = R_(1, XYZW);
        const char *p;
        if (starts(op, "attr ")) {
            load(hw_in[1], e->a);
            A = V_(1, XYZW);
            p = op + 5;
        } else if (starts(op, "const ")) {
            load(hw_cst[98], e->a);
            mov(TEMP(0, 0xF), C_(98, XYZW));
            A = R_(0, XYZW);
            p = op + 6;
        } else {
            return 0;
        }
        load(hw_cst[96], e->b);
        load(hw_cst[97], e->c);
        mov(TEMP(1, 0xF), C_(97, XYZW));
        for (i = 0; i < sizeof ops / sizeof ops[0]; i++)
            if (!strcmp(p, ops[i]))
                break;
        switch (i) {
        case 0: op2(MAC_MUL, CONST(184), A, B); break;
        case 1: op2(MAC_MUL, CONST(184), B, A); break;
        case 2: mac(MAC_MAD, CONST(184), A, B, C); break;
        case 3: mac(MAC_MAD, CONST(184), B, A, C); break;
        case 4: op2(MAC_DP4, CONST(184), A, B); break;
        case 5: op2(MAC_DP3, CONST(184), A, B); break;
        case 6: op2(MAC_DPH, CONST(184), A, B); break;
        case 7: op2(MAC_DPH, CONST(184), B, A); break;
        case 8: op2(MAC_ADD, CONST(184), A, B); break;
        case 9: op2(MAC_MIN, CONST(184), A, B); break;
        case 10: op2(MAC_MAX, CONST(184), A, B); break;
        default: return 0;
        }
        return built(where, 0, 184, k);
    }
    if (!strcmp(e->group, "fog_chain")) {
        /* vsh_compute_exc_fog_chain_{attr,const}.vsh, P = v1 or c[96] */
        static const char *const ops[] = {
            "rcp(P.w)", "P * rcp(P.w)", "d2", "rsq(d2)", "d2 * rsq(d2)",
        };
        Src P, Pw;
        const char *p;
        if (starts(op, "attr ")) {
            load(hw_in[1], e->a);
            P = V_(1, XYZW); Pw = V_(1, WWWW);
            p = op + 5;
        } else if (starts(op, "const ")) {
            load(hw_cst[96], e->a);
            P = C_(96, XYZW); Pw = C_(96, WWWW);
            p = op + 6;
        } else {
            return 0;
        }
        ilu(ILU_RCP, TEMP(0, 8), Pw);
        mov(CONST(187), R_(0, XXXX));
        op2(MAC_MUL, TEMP(1, 0xF), P, R_(0, XXXX));
        mov(CONST(188), R_(1, XYZW));
        op2(MAC_DP3, TEMP(2, 8), R_(1, XYZW), R_(1, XYZW));
        mov(CONST(189), R_(2, XXXX));
        ilu(ILU_RSQ, TEMP(3, 8), R_(2, XXXX));
        mov(CONST(190), R_(3, XXXX));
        op2(MAC_MUL, TEMP(4, 8), R_(2, XXXX), R_(3, XXXX));
        mov(CONST(191), R_(4, XXXX));
        for (i = 0; i < sizeof ops / sizeof ops[0]; i++)
            if (!strcmp(p, ops[i]))
                return built(where, 0, 187 + (int)i, k);
        return 0;
    }
    return 0;
}

/* ---- what counts as a match --------------------------------------------- */

static uint32_t hw_expected(const HwRecord *e)
{
    if (e->hw_addr == HW_BITS) return e->hw;
    if (e->hw_addr == HW_OUT_OF_RANGE) return 0;
    return marker_bits(e->hw_addr);
}

/* Outputs the hardware computes with its own reduced-precision
 * approximations of 2^x, log2 x and 1/sqrt(x), which the interpreter does
 * with libm. There are too few measurements to model them (one RSQ of a
 * non-power-of-two, 1/sqrt(14), one ulp under the rounded result; ~16 EXPP
 * points that suggest a 64-segment table), so these match if finite, normal,
 * of hardware's sign and within the relative error given, the largest
 * measured being well inside it. Exact zeros, infinities, NaNs and denormals
 * in these outputs must still match bit for bit. */
static const struct { const char *op; int component; double max_rel; } k_approx[] = {
    { "EXPP", 2, 1.0 / 4096 },              /* 2^x: 1.1e-4 */
    { "LOGP", 2, 1.0 / 1024 },              /* log2 x: 1.9e-4 at 1.5 */
    { "LIT", 2, 1.0 / 256 },                /* N.H^p: 2.4e-3 at sqrt(2)^128 */
    { "rsq(d2)", 0, 1.0 / (1 << 20) },      /* 1/sqrt(14): 1 ulp, 1.3e-7 */
    { "d2 * rsq(d2)", 0, 1.0 / (1 << 20) }, /* 14 times that */
};

/* Records the interpreter does not match even approximately, and why. Each
 * must still fail (a stale entry is reported). */
static const struct { const char *op, *case_name; int component; } k_known[] = {
    /* N.H^p overflowing exactly at 2^128: hardware's log2(2) * 128 falls
     * just short and gives 0x7F7FF88A, where powf gives +inf; yet hardware
     * gives +inf for 4^64 and 0.5^-128, so whether the edge overflows
     * depends on the approximations' error, unmodelled here (as in
     * abaire/nv2a_vsh_cpu's kUnverifiedApproximations). */
    { "LIT", "N.L 1, N.H 2, power +inf", 2 },
    { "LIT", "N.L 1, N.H 2, power 128", 2 },
    { NULL, NULL, 0 }
};

/* s is p, or ends in " p" (the paths/fog_chain "const "/"attr " prefix). */
static int ends(const char *s, const char *p)
{
    size_t n = strlen(s), m = strlen(p);
    return n >= m && !strcmp(s + n - m, p) && (n == m || s[n - m - 1] == ' ');
}

static int hw_approx(const HwRecord *e, uint32_t got, uint32_t want)
{
    size_t i;
    float g, w;
    if (((got >> 23 & 0xFF) - 1u) >= 254u || ((want >> 23 & 0xFF) - 1u) >= 254u
            || ((got ^ want) & 0x80000000u))
        return 0;
    memcpy(&g, &got, 4);
    memcpy(&w, &want, 4);
    for (i = 0; i < sizeof k_approx / sizeof k_approx[0]; i++)
        if (ends(e->op, k_approx[i].op) && e->component == k_approx[i].component)
            return fabs(((double)g - w) / w) <= k_approx[i].max_rel;
    return 0;
}

static int hw_known(const HwRecord *e)
{
    size_t i;
    for (i = 0; k_known[i].op; i++)
        if (!strcmp(e->op, k_known[i].op) && !strcmp(e->case_name, k_known[i].case_name)
                && e->component == k_known[i].component)
            return 1;
    return 0;
}

#endif

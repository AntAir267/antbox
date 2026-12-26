/**
 * NV2A vertex program -> GLSL for Vulkan (see d3d8_glsl.h). Statement for
 * statement the MSL emitter in d3d8_vsh_msl.c; the differences are GLSL's:
 * vec4 for float4, lessThan()/greaterThanEqual() for the vector compares,
 * floatBitsToUint() for as_type<uint>, inversesqrt for rsqrt, -inf spelled
 * as its bits, and the inputs are vertex attributes rather than a buffer read
 * by vertex index. The arithmetic is the hardware's (k_alu_* below: zero
 * times anything, unfused MAD and dot products, sign-magnitude MIN/MAX, the
 * ILU's edges), where the MSL's is still plain float arithmetic.
 */

#include "d3d8_glsl.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    char *buf;
    int   pos;
    int   size;
    int   overflow;
} StrBuf;

static void sb_init(StrBuf *sb, char *buf, int size)
{
    sb->buf = buf;
    sb->pos = 0;
    sb->size = size;
    sb->overflow = 0;
    if (size > 0)
        buf[0] = '\0';
}

static void sb_append(StrBuf *sb, const char *fmt, ...)
{
    va_list ap;
    int remaining, n;
    if (sb->overflow || sb->pos >= sb->size - 1) {
        sb->overflow = 1;
        return;
    }
    remaining = sb->size - sb->pos;
    va_start(ap, fmt);
    n = vsnprintf(sb->buf + sb->pos, (size_t)remaining, fmt, ap);
    va_end(ap);
    if (n >= 0 && n < remaining)
        sb->pos += n;
    else
        sb->overflow = 1;
}

static const char g_comp[] = "xyzw";

static void emit_swizzle(StrBuf *sb, const NV2AVshSwizzle *s)
{
    if (s->x == 0 && s->y == 1 && s->z == 2 && s->w == 3)
        return;
    sb_append(sb, ".%c%c%c%c", g_comp[s->x & 3], g_comp[s->y & 3],
              g_comp[s->z & 3], g_comp[s->w & 3]);
}

/* A source operand. Its negation is GLSL's minus, except with `bitneg`:
 * the hardware flips the sign bit, a NaN's too [verified: MOV -c of NaNs],
 * where RADV's fneg leaves a NaN as it is; arithmetic makes 0x7FFFFFFF of
 * any NaN, so only ops that pass a value on (MOV, MIN, MAX, DST's copies,
 * EXP's fraction) or order it (SLT, SGE, LIT) need the bit flipped. */
static void emit_source_n(StrBuf *sb, const NV2AVshSrcOperand *src, int scalar, int bitneg)
{
    if (src->negate)
        sb_append(sb, bitneg ? (scalar ? "nv_neg1(" : "nv_neg(") : "(-");
    switch (src->reg_type) {
    case NV2A_VSH_REG_TEMP:
        if (src->reg_index <= 12)
            sb_append(sb, "R%d", src->reg_index);   /* R12 is oPos */
        else
            sb_append(sb, "vec4(0.0)");
        break;
    case NV2A_VSH_REG_INPUT:
        sb_append(sb, "v%d", src->reg_index);
        break;
    case NV2A_VSH_REG_CONST:
        if (src->rel_addr)
            sb_append(sb, "nv_c(a0 + %d)", src->reg_index);
        else
            sb_append(sb, "c[%d]", src->reg_index);
        break;
    default:
        sb_append(sb, "vec4(0.0)");
        break;
    }
    if (scalar)
        sb_append(sb, ".%c", g_comp[src->swizzle.x & 3]);
    else
        emit_swizzle(sb, &src->swizzle);
    if (src->negate)
        sb_append(sb, ")");
}

static void emit_source(StrBuf *sb, const NV2AVshSrcOperand *src, int scalar)
{
    emit_source_n(sb, src, scalar, 0);
}

static void emit_write_mask(StrBuf *sb, uint8_t mask)
{
    if (mask == 0xF)
        return;
    sb_append(sb, ".");
    if (mask & 0x8) sb_append(sb, "x");
    if (mask & 0x4) sb_append(sb, "y");
    if (mask & 0x2) sb_append(sb, "z");
    if (mask & 0x1) sb_append(sb, "w");
}

static const char *output_reg_name(NV2AVshOutputReg reg)
{
    switch (reg) {
    case NV2A_VSH_OUT_POS: return "oPos";
    case NV2A_VSH_OUT_D0:  return "oD0";
    case NV2A_VSH_OUT_D1:  return "oD1";
    case NV2A_VSH_OUT_FOG: return "oFog";
    case NV2A_VSH_OUT_PTS: return "oPts";
    case NV2A_VSH_OUT_B0:  return "oB0";
    case NV2A_VSH_OUT_B1:  return "oB1";
    case NV2A_VSH_OUT_T0:  return "oT0";
    case NV2A_VSH_OUT_T1:  return "oT1";
    case NV2A_VSH_OUT_T2:  return "oT2";
    case NV2A_VSH_OUT_T3:  return "oT3";
    default:               return NULL;
    }
}

static void emit_dest_assign(StrBuf *sb, const NV2AVshDstOperand *dst, const char *val)
{
    if (dst->temp_reg >= 0 && dst->write_mask != 0) {
        sb_append(sb, "        R%d", dst->temp_reg);
        emit_write_mask(sb, dst->write_mask);
        sb_append(sb, " = %s", val);
        emit_write_mask(sb, dst->write_mask);
        sb_append(sb, ";\n");
    }
    if (dst->output_reg != NV2A_VSH_OUT_NONE && dst->out_mask != 0) {
        const char *name = output_reg_name(dst->output_reg);
        if (name) {
            sb_append(sb, "        %s", name);
            emit_write_mask(sb, dst->out_mask);
            sb_append(sb, " = %s", val);
            emit_write_mask(sb, dst->out_mask);
            sb_append(sb, ";\n");
            /* Any masked write to oFog puts the result's x in oFog.x,
             * which the fog unit reads: "mov oFog.yzw, c.yzw" fogs by
             * c.y [verified: hw_goldens Fog_coord_vec4; xemu
             * glsl/vsh-prog.c fog_mask_str]. */
            if (dst->output_reg == NV2A_VSH_OUT_FOG && !(dst->out_mask & 8))
                sb_append(sb, "        oFog.x = %s.x;\n", val);
        }
    }
}

/* fn(a, b) */
static void emit_call2(StrBuf *sb, const char *fn, int bitneg, const NV2AVshSrcOperand *a,
                       const NV2AVshSrcOperand *b)
{
    sb_append(sb, "%s(", fn);
    emit_source_n(sb, a, 0, bitneg);
    sb_append(sb, ", ");
    emit_source_n(sb, b, 0, bitneg);
    sb_append(sb, ")");
}

static int emit_mac_op(StrBuf *sb, const NV2AVshInstruction *inst)
{
    const NV2AVshSrcOperand *A = &inst->mac_src[0];
    const NV2AVshSrcOperand *B = &inst->mac_src[1];
    const NV2AVshSrcOperand *C = &inst->mac_src[2];

    if (inst->mac_op == NV2A_VSH_MAC_NOP)
        return 0;
    if (inst->mac_op == NV2A_VSH_MAC_ARL) {
        sb_append(sb, "        int a0n = nv_arl(");
        emit_source(sb, A, 1);
        sb_append(sb, ");\n");
        return 0;
    }
    sb_append(sb, "        vec4 mac = ");
    switch (inst->mac_op) {
    case NV2A_VSH_MAC_MOV:
        emit_source_n(sb, A, 0, 1);
        break;
    case NV2A_VSH_MAC_MUL: emit_call2(sb, "nv_mul", 0, A, B); break;
    case NV2A_VSH_MAC_ADD: emit_call2(sb, "nv_add", 0, A, C); break;
    case NV2A_VSH_MAC_MAD:
        sb_append(sb, "nv_mad(");
        emit_source(sb, A, 0); sb_append(sb, ", ");
        emit_source(sb, B, 0); sb_append(sb, ", ");
        emit_source(sb, C, 0); sb_append(sb, ")");
        break;
    case NV2A_VSH_MAC_DP3:
        sb_append(sb, "vec4("); emit_call2(sb, "nv_dp3", 0, A, B); sb_append(sb, ")");
        break;
    case NV2A_VSH_MAC_DPH:
        sb_append(sb, "vec4("); emit_call2(sb, "nv_dph", 0, A, B); sb_append(sb, ")");
        break;
    case NV2A_VSH_MAC_DP4:
        sb_append(sb, "vec4("); emit_call2(sb, "nv_dp4", 0, A, B); sb_append(sb, ")");
        break;
    case NV2A_VSH_MAC_DST: emit_call2(sb, "nv_dst", 1, A, B); break;
    case NV2A_VSH_MAC_MIN: emit_call2(sb, "nv_min", 1, A, B); break;
    case NV2A_VSH_MAC_MAX: emit_call2(sb, "nv_max", 1, A, B); break;
    case NV2A_VSH_MAC_SLT: emit_call2(sb, "nv_slt", 1, A, B); break;
    case NV2A_VSH_MAC_SGE: emit_call2(sb, "nv_sge", 1, A, B); break;
    default:
        sb_append(sb, "vec4(0.0)");
        break;
    }
    sb_append(sb, ";\n");
    return 1;
}

static int emit_ilu_op(StrBuf *sb, const NV2AVshInstruction *inst)
{
    static const char *const fn[NV2A_VSH_ILU_COUNT] = {
        NULL, NULL, "vec4(nv_rcp(", "vec4(nv_rcc(", "vec4(nv_rsq(", "nv_exp((",
        "nv_log((", NULL
    };
    const NV2AVshSrcOperand *C = &inst->ilu_src;

    if (inst->ilu_op == NV2A_VSH_ILU_NOP)
        return 0;
    sb_append(sb, "        vec4 ilu = ");
    if (inst->ilu_op == NV2A_VSH_ILU_MOV) {
        emit_source_n(sb, C, 0, 1);
    } else if (inst->ilu_op == NV2A_VSH_ILU_LIT) {
        sb_append(sb, "nv_lit(");
        emit_source_n(sb, C, 0, 1);
        sb_append(sb, ")");
    } else if (inst->ilu_op < NV2A_VSH_ILU_COUNT && fn[inst->ilu_op]) {
        sb_append(sb, "%s", fn[inst->ilu_op]);
        emit_source_n(sb, C, 1, inst->ilu_op == NV2A_VSH_ILU_EXP);
        sb_append(sb, "))");
    } else {
        sb_append(sb, "vec4(0.0)");
    }
    sb_append(sb, ";\n");
    return 1;
}

/* The vertex unit's arithmetic, as the hardware does it: the rules of
 * src/kernel/nv2a_vsh_alu.h, each [verified] there against the 1309 results
 * measured on a real Xbox (tests/nv2a_vsh/hw); nv2a_backend_smoke vshhw runs
 * the same records through this GLSL on the GPU.
 *
 * Every vertex runs these, so the rules that cost little are always on
 * (k_alu_fast):
 *  - MAD and the dot products unfused (`precise`), each product rounded
 *    before it adds, a dot product summed left to right;
 *  - zero times anything, inf and NaN included, is +0, in MUL, MAD, DST and
 *    the dot products' products;
 *  - a zero sum is +0 (-0 + -0 too): an add of +0.0;
 *  - MIN, MAX, SLT and SGE order floats as sign-magnitude integers (-0 < +0,
 *    a positive NaN above +inf), integer ops on the bits;
 *  - denormals flush to zero of their sign: the device's DenormFlushToZero
 *    (D3D8_GLSL_DENORM_FTZ), where it has it;
 *  - arithmetic makes its NaNs 0x7FFFFFFF (the GPU's own differ: RADV's
 *    inf - inf is 0xFFC00000, which MIN, MAX, SLT and SGE would order
 *    below -inf where the hardware's is above +inf and equal to itself), and
 *    a finite result too big for a float saturates to +-FLT_MAX (so
 *    FLT_MAX * 2 - FLT_MAX is +0, not inf): one test a MAC op of whether a
 *    lane came out inf or NaN, and only then the fix-up (nv_fixu), in a
 *    branch an ordinary vertex skips. A dot product's products are not
 *    saturated one by one before the sum (k_alu_exact's are).
 * What it leaves out is the hardware's rounding: its multiplier truncates,
 * its adder sums in a 29-bit window and truncates (nv2a_vsh_alu.h), where
 * the GPU rounds: results differ in the last bit or so.
 * D3D8_GLSL_VSH_RZ (RECOMP_DEBUG=vsh_trunc, k_alu_fast_rz) does that too,
 * bit for bit the CPU interpreter's: the GPU's product stepped one ulp
 * toward zero where the mantissas' integer product says it rounded up
 * (nv_mulz); the adder cuts the smaller addend below the larger's window,
 * sums, and steps the sum toward zero where its exact error (Fast2Sum) has
 * the other sign (nv_rz); the dot products sum their truncated products as
 * integers in the window (nv_wsum). Near the denormals, where the device
 * flushes, a product's or sum's remainder may be lost and it rounds. About
 * 4x the instructions (ANTBOX.md "ILU tables and MAC rounding").
 * D3D8_GLSL_VSH_EXACT (RECOMP_DEBUG=vsh_exact, k_alu_exact) runs every MAC
 * op one component at a time, as nv2a_vsh_alu.h, truncating in integers
 * (nv_mulrz, nv_wsum), for comparison. Only one of the three sets is in the
 * text: glslang keeps a function that a dead branch calls, and the driver
 * inlines it before it drops it.
 *
 * The ILU ops (once per instruction, scalar) are always exact: EXP, LOG and
 * LIT through the hardware's own 2^x and log2 tables, as the CPU's; RCP and
 * RCC truncated; RSQ is inversesqrt.
 *
 * Measured on RADV (an RDNA 3.5 card) with nv2a_backend_smoke vshcost, for the
 * fixed-function transform / with reflection texgen / a skinned, lit
 * title-shaped program: ACO instructions per vertex 179 / 335 / 236 before
 * these rules, 191 / 388 / 235 with them but the NaN and FLT_MAX ones,
 * 772 / 2122 / 1243 with vsh_exact. With the NaN and FLT_MAX test (branch
 * vshmath; RADV_DEBUG=shaders counts, s_delay_alu and s_nop left out):
 * 174 / 356 / 212 -> 227 / 525 / 259 instructions an ordinary vertex runs
 * (+30% / +47% / +22%: an AND, a compare and the skipped branch an op),
 * 189 / 370 / 241 -> 381 / 1074 / 524 in all; compile (glslang and the
 * driver, MESA_SHADER_CACHE_DISABLE) about 9 / 13 / 10 ms -> 13 / 26 /
 * 16 ms. Branch ilu (an RDNA 3.5 card, Mesa 26.2, the same count, all
 * instructions): 421 / 1114 / 568 -> 475 / 1168 / 568 with the ILU tables
 * and RCP's truncation; vsh_trunc 1708 / 5759 / 2425. */
static const char k_alu_head[] =
    "#define NV_FMAX uintBitsToFloat(0x7F7FFFFFu)\n"
    "#define NV_INF uintBitsToFloat(0x7F800000u)\n"
    "#define NV_NAN uintBitsToFloat(0x7FFFFFFFu)\n"
    /* a denormal to the zero of its sign */
    "float nv_ftz(float x) {\n"
    "    uint u = floatBitsToUint(x);\n"
    "    return (u & 0x7F800000u) != 0u ? x : uintBitsToFloat(u & 0x80000000u);\n"
    "}\n"
    /* -x as the sign bit flipped, a NaN's too (emit_source_n). Written as
     * a bitfieldInsert of the inverted sign bit, not an XOR of the bits: on
     * an RTX 5070 (NVIDIA 595, no SignedZeroInfNanPreserve) the XOR lost
     * NaN payloads and signs and flushed denormals (the MOV_neg_* goldens
     * failed on Vulkan and native), the insert keeps them [verified: those
     * goldens; why the XOR did not survive is a guess: the compiler taking
     * it for a float negation]. Not yet checked on RADV. */
    "vec4 nv_neg(vec4 x) {\n"
    "    uvec4 u = floatBitsToUint(x);\n"
    "    return uintBitsToFloat(bitfieldInsert(u, (u >> 31) ^ uvec4(1u), 31, 1));\n"
    "}\n"
    "float nv_neg1(float x) {\n"
    "    uint u = floatBitsToUint(x);\n"
    "    return uintBitsToFloat(bitfieldInsert(u, (u >> 31) ^ 1u, 31, 1));\n"
    "}\n"
    /* a * b truncated toward zero, a and b finite and flushed, from the
     * integer product of the mantissas (nv2a_vsh_mul's truncation): a zero
     * operand +0, an exponent past 254 +-FLT_MAX, below 1 a zero of the
     * product's sign */
    "float nv_mulrz(float a, float b) {\n"
    "    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);\n"
    "    uint ea = (ua >> 23) & 0xFFu, eb = (ub >> 23) & 0xFFu, hi, lo, m;\n"
    "    if (ea == 0u || eb == 0u) return 0.0;\n"
    "    umulExtended((ua & 0x7FFFFFu) | 0x800000u, (ub & 0x7FFFFFu) | 0x800000u, hi, lo);\n"
    "    int e = int(ea + eb) - 127;\n"
    "    if ((hi & 0x8000u) != 0u) { m = (hi << 8) | (lo >> 24); e += 1; }\n"
    "    else m = (hi << 9) | (lo >> 23);\n"
    "    uint s = (ua ^ ub) & 0x80000000u;\n"
    "    if (e >= 255) return uintBitsToFloat(s | 0x7F7FFFFFu);\n"
    "    if (e <= 0) return uintBitsToFloat(s);\n"
    "    return uintBitsToFloat(s | uint(e) << 23 | (m & 0x7FFFFFu));\n"
    "}\n"
    /* The adder (nv2a_vsh_sum): finite flushed addends (0 for an unused
     * lane) aligned to the largest one's leading bit, each cut to 2^-28 of
     * it, summed exactly as integers (at most 31 bits) and truncated toward
     * zero; a zero or denormal sum +0, past FLT_MAX +-FLT_MAX */
    "float nv_wsum(vec4 t) {\n"
    "    uvec4 u = floatBitsToUint(t), e = (u >> 23) & 0xFFu;\n"
    "    uint L = max(max(e.x, e.y), max(e.z, e.w));\n"
    "    uvec4 m = mix((u & 0x7FFFFFu) | 0x800000u, uvec4(0u), equal(e, uvec4(0u)));\n"
    "    ivec4 sh = ivec4(e) - int(L) + 5;\n"
    "    m = (m << uvec4(max(sh, 0))) >> uvec4(clamp(-sh, 0, 31));\n"
    "    ivec4 v = mix(ivec4(m), -ivec4(m), notEqual(u & 0x80000000u, uvec4(0u)));\n"
    "    int S = v.x + v.y + v.z + v.w;\n"
    "    if (S == 0) return 0.0;\n"
    "    uint M = uint(abs(S));\n"
    "    int k = findMSB(M), be = k + int(L) - 28;\n"
    "    uint sg = S < 0 ? 0x80000000u : 0u;\n"
    "    if (be <= 0) return 0.0;\n"
    "    if (be >= 255) return uintBitsToFloat(sg | 0x7F7FFFFFu);\n"
    "    uint top = k >= 23 ? M >> uint(k - 23) : M << uint(23 - k);\n"
    "    return uintBitsToFloat(sg | uint(be) << 23 | (top & 0x7FFFFFu));\n"
    "}\n"
    "bool nv_isnan(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) > 0x7F800000u; }\n"
    "bool nv_isinf(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) == 0x7F800000u; }\n";

static const char k_alu_fast_rz[] =
    /* Arithmetic's NaN to 0x7FFFFFFF, and a result infinite from operands
     * that are not (|a|, |b| below inf) to +-FLT_MAX, on the bits; branch-free,
     * for the rare path below */
    "uvec4 nv_fixu(uvec4 u, uvec4 a, uvec4 b) {\n"
    "    uvec4 m = u & 0x7FFFFFFFu;\n"
    "    bvec4 fin = lessThan(max(a & 0x7FFFFFFFu, b & 0x7FFFFFFFu), uvec4(0x7F800000u));\n"
    "    u -= uvec4(equal(m, uvec4(0x7F800000u))) & uvec4(fin);\n"
    "    return mix(u, uvec4(0x7FFFFFFFu), greaterThan(m, uvec4(0x7F800000u)));\n"
    "}\n"
    "vec4 nv_fix(vec4 r, vec4 a, vec4 b) {\n"
    "    return uintBitsToFloat(nv_fixu(floatBitsToUint(r), floatBitsToUint(a), floatBitsToUint(b)));\n"
    "}\n"
    /* Whether a lane of r is inf or NaN: the one test an ordinary vertex
     * pays an op (an AND and a compare a lane, and a branch no lane takes) */
    "bool nv_odd(vec4 r) {\n"
    "    return any(greaterThanEqual(floatBitsToUint(r) & 0x7FFFFFFFu, uvec4(0x7F800000u)));\n"
    "}\n"
    /* r (rounded) one ulp toward zero where the exact result is r + e and e
     * has the other sign: truncation. Only nonzero finite r move (inf is
     * left to nv_fix, which makes the same FLT_MAX). */
    "vec4 nv_rz(vec4 r, vec4 e) {\n"
    "    uvec4 u = floatBitsToUint(r), ue = floatBitsToUint(e);\n"
    "    uvec4 st = ((ue ^ u) >> 31) & uvec4(notEqual(ue & 0x7FFFFFFFu, uvec4(0u)))\n"
    "             & uvec4(lessThan((u & 0x7FFFFFFFu) - 1u, uvec4(0x7F7FFFFFu)));\n"
    "    return uintBitsToFloat(u - st);\n"
    "}\n"
    /* zero times anything is +0; the product truncated: the GPU's rounded
     * product p, stepped one ulp toward zero where it is above the exact
     * one. The exact product's low 32 bits are the mantissas' plain integer
     * product; p's mantissa shifted to the same scale (23 or 24 bits, by
     * p's exponent) minus them is p - |a b| exactly (within 2^23). Only a
     * normal p moves: inf is nv_fix's (+-FLT_MAX, the same), a denormal the
     * device's to flush. (fma's remainder would be cheaper, but RADV gave
     * fma(a, b, -a*b) as 0.) */
    "vec4 nv_mulz(vec4 a, vec4 b) {\n"
    "    precise vec4 p = a * b;\n"
    "    uvec4 ua = floatBitsToUint(a), ub = floatBitsToUint(b), up = floatBitsToUint(p);\n"
    "    uvec4 lo = ((ua & 0x7FFFFFu) | 0x800000u) * ((ub & 0x7FFFFFu) | 0x800000u);\n"
    "    uvec4 k = 23u + uvec4(equal((up >> 23) & 0xFFu, ((ua >> 23) & 0xFFu) + ((ub >> 23) & 0xFFu) - 126u));\n"
    "    ivec4 d = ivec4((((up & 0x7FFFFFu) | 0x800000u) << k) - lo);\n"
    "    up -= uvec4(greaterThan(d, ivec4(0))) & uvec4(lessThan((up & 0x7FFFFFFFu) - 0x800000u, uvec4(0x7F000000u)));\n"
    "    bvec4 za = equal(a, vec4(0.0)), zb = equal(b, vec4(0.0));\n"
    "    return mix(uintBitsToFloat(up), vec4(0.0), bvec4(za.x || zb.x, za.y || zb.y, za.z || zb.z, za.w || zb.w));\n"
    "}\n"
    "vec4 nv_mul(vec4 a, vec4 b) {\n"
    "    vec4 r = nv_mulz(a, b);\n"
    "    if (nv_odd(r)) r = nv_fix(r, a, b);\n"
    "    return r;\n"
    "}\n"
    /* the adder, two addends: the smaller cut below the larger's 29-bit
     * window (on the bits), the sum rounded and its exact error taken
     * (Fast2Sum: |big| >= |small| by exponent), then truncated; a zero sum
     * +0, on the bits (an add of +0.0 may be folded away) */
    "vec4 nv_add(vec4 a, vec4 b) {\n"
    "    uvec4 ua = floatBitsToUint(a), ub = floatBitsToUint(b);\n"
    "    ivec4 d = ivec4((ua >> 23) & 0xFFu) - ivec4((ub >> 23) & 0xFFu);\n"
    "    uvec4 ka = uvec4(clamp(-d - 5, 0, 24)), kb = uvec4(clamp(d - 5, 0, 24));\n"
    "    ua &= mix(uvec4(0xFFFFFFFFu) << min(ka, uvec4(23u)), uvec4(0u), equal(ka, uvec4(24u)));\n"
    "    ub &= mix(uvec4(0xFFFFFFFFu) << min(kb, uvec4(23u)), uvec4(0u), equal(kb, uvec4(24u)));\n"
    "    bvec4 ab = greaterThanEqual(d, ivec4(0));\n"
    "    vec4 big = uintBitsToFloat(mix(ub, ua, ab)), sml = uintBitsToFloat(mix(ua, ub, ab));\n"
    "    precise vec4 s = big + sml;\n"
    "    precise vec4 e = sml - (s - big);\n"
    "    uvec4 ur = floatBitsToUint(nv_rz(s, e));\n"
    "    vec4 r = uintBitsToFloat(mix(ur, uvec4(0u), equal(ur & 0x7FFFFFFFu, uvec4(0u))));\n"
    "    if (nv_odd(r)) r = nv_fix(r, a, b);\n"
    "    return r;\n"
    "}\n"
    "vec4 nv_mad(vec4 a, vec4 b, vec4 c) { return nv_add(nv_mul(a, b), c); }\n"
    /* the dot products: truncated products (n 3: DP3, 4: DP4, 5: DPH with
     * b.w) summed by the adder; an inf or NaN addend as IEEE, NaN
     * 0x7FFFFFFF */
    "float nv_dot(vec4 a, vec4 b, int n) {\n"
    "    vec4 p = nv_mul(a, b);\n"
    "    p.w = n == 3 ? 0.0 : n == 4 ? p.w : nv_ftz(b.w);\n"
    "    if (nv_odd(p)) {\n"
    "        precise float r = p.x + p.y + p.z + p.w;\n"
    "        return nv_isnan(r) ? NV_NAN : r;\n"
    "    }\n"
    "    return nv_wsum(p);\n"
    "}\n"
    "float nv_dp3(vec4 a, vec4 b) { return nv_dot(a, b, 3); }\n"
    "float nv_dph(vec4 a, vec4 b) { return nv_dot(a, b, 5); }\n"
    "float nv_dp4(vec4 a, vec4 b) { return nv_dot(a, b, 4); }\n";

/* The MAC with the GPU's rounding: the default (the hardware's truncation,
 * k_alu_fast_rz, costs ~4x the instructions). */
static const char k_alu_fast[] =
    /* Arithmetic's NaN to 0x7FFFFFFF, and a result infinite from operands
     * that are not (|a|, |b| below inf) to +-FLT_MAX, on the bits; branch-free,
     * for the rare path below */
    "uvec4 nv_fixu(uvec4 u, uvec4 a, uvec4 b) {\n"
    "    uvec4 m = u & 0x7FFFFFFFu;\n"
    "    bvec4 fin = lessThan(max(a & 0x7FFFFFFFu, b & 0x7FFFFFFFu), uvec4(0x7F800000u));\n"
    "    u -= uvec4(equal(m, uvec4(0x7F800000u))) & uvec4(fin);\n"
    "    return mix(u, uvec4(0x7FFFFFFFu), greaterThan(m, uvec4(0x7F800000u)));\n"
    "}\n"
    "vec4 nv_fix(vec4 r, vec4 a, vec4 b) {\n"
    "    return uintBitsToFloat(nv_fixu(floatBitsToUint(r), floatBitsToUint(a), floatBitsToUint(b)));\n"
    "}\n"
    /* the same for one float, m_in the largest operand magnitude */
    "float nv_fix1(float r, uint m_in) {\n"
    "    uint u = floatBitsToUint(r), m = u & 0x7FFFFFFFu;\n"
    "    if (m == 0x7F800000u && m_in < 0x7F800000u) u -= 1u;\n"
    "    return uintBitsToFloat(m > 0x7F800000u ? 0x7FFFFFFFu : u);\n"
    "}\n"
    /* Whether a lane of r is inf or NaN: the one test an ordinary vertex
     * pays an op (an AND and a compare a lane, and a branch no lane takes) */
    "bool nv_odd(vec4 r) {\n"
    "    return any(greaterThanEqual(floatBitsToUint(r) & 0x7FFFFFFFu, uvec4(0x7F800000u)));\n"
    "}\n"
    /* zero times anything is +0 */
    "vec4 nv_mulz(vec4 a, vec4 b) {\n"
    "    precise vec4 r = a * b;\n"
    "    bvec4 za = equal(a, vec4(0.0)), zb = equal(b, vec4(0.0));\n"
    "    return mix(r, vec4(0.0), bvec4(za.x || zb.x, za.y || zb.y, za.z || zb.z, za.w || zb.w));\n"
    "}\n"
    "vec4 nv_mul(vec4 a, vec4 b) {\n"
    "    vec4 r = nv_mulz(a, b);\n"
    "    if (nv_odd(r)) r = nv_fix(r, a, b);\n"
    "    return r;\n"
    "}\n"
    "vec4 nv_add(vec4 a, vec4 b) {\n"
    "    precise vec4 r = (a + b) + 0.0;\n"
    "    if (nv_odd(r)) r = nv_fix(r, a, b);\n"
    "    return r;\n"
    "}\n"
    /* the product saturated before the add: FLT_MAX * 2 - FLT_MAX is +0 */
    "vec4 nv_mad(vec4 a, vec4 b, vec4 c) {\n"
    "    vec4 p = nv_mulz(a, b);\n"
    "    precise vec4 r = (p + c) + 0.0;\n"
    "    if (nv_odd(r)) {\n"
    "        p = nv_fix(p, a, b);\n"
    "        precise vec4 q = (p + c) + 0.0;\n"
    "        r = nv_fix(q, p, c);\n"
    "    }\n"
    "    return r;\n"
    "}\n"
    /* the dot products: their sum as nv_add's when it came out inf or NaN,
     * m_in the largest operand of the lanes read. Each product's own
     * overflow is not saturated before the sum (FLT_MAX * 2 + -FLT_MAX gives
     * FLT_MAX, hardware +0; no game value comes near) */
    "float nv_dot(vec4 a, vec4 b, int n) {\n"
    "    vec4 p = nv_mulz(a, b);\n"
    "    precise float r = p.x + p.y + p.z + (n == 3 ? 0.0 : n == 4 ? p.w : b.w) + 0.0;\n"
    "    if ((floatBitsToUint(r) & 0x7FFFFFFFu) >= 0x7F800000u) {\n"
    "        uvec4 m = max(floatBitsToUint(a) & 0x7FFFFFFFu, floatBitsToUint(b) & 0x7FFFFFFFu);\n"
    "        if (n == 5) m.w = floatBitsToUint(b.w) & 0x7FFFFFFFu;\n"
    "        r = nv_fix1(r, max(max(m.x, m.y), max(m.z, n == 3 ? 0u : m.w)));\n"
    "    }\n"
    "    return r;\n"
    "}\n"
    "float nv_dp3(vec4 a, vec4 b) { return nv_dot(a, b, 3); }\n"
    "float nv_dph(vec4 a, vec4 b) { return nv_dot(a, b, 5); }\n"
    "float nv_dp4(vec4 a, vec4 b) { return nv_dot(a, b, 4); }\n";

static const char k_alu_exact[] =
    /* nv2a_vsh_mul: flushed inputs; zero times anything +0; NaN 0x7FFFFFFF;
     * inf times nonzero inf; else truncated (nv_mulrz, in integers) */
    "float nv_mul_x(float a, float b) {\n"
    "    a = nv_ftz(a); b = nv_ftz(b);\n"
    "    if (a == 0.0 || b == 0.0) return 0.0;\n"
    "    if (nv_isnan(a) || nv_isnan(b)) return NV_NAN;\n"
    "    if (nv_isinf(a) || nv_isinf(b))\n"
    "        return uintBitsToFloat(((floatBitsToUint(a) ^ floatBitsToUint(b)) & 0x80000000u) | 0x7F800000u);\n"
    "    return nv_mulrz(a, b);\n"
    "}\n"
    /* nv2a_vsh_sum: flushed addends; inf or NaN as IEEE (NaN 0x7FFFFFFF),
     * else the adder's window (nv_wsum) */
    "float nv_sum_x(vec4 t) {\n"
    "    t = vec4(nv_ftz(t.x), nv_ftz(t.y), nv_ftz(t.z), nv_ftz(t.w));\n"
    "    if (any(greaterThanEqual(floatBitsToUint(t) & 0x7FFFFFFFu, uvec4(0x7F800000u)))) {\n"
    "        precise float r = t.x + t.y + t.z + t.w;\n"
    "        return nv_isnan(r) ? NV_NAN : r;\n"
    "    }\n"
    "    return nv_wsum(t);\n"
    "}\n"
    "float nv_add_x(float a, float b) { return nv_sum_x(vec4(a, b, 0.0, 0.0)); }\n"
    "vec4 nv_mul(vec4 a, vec4 b) {\n"
    "    return vec4(nv_mul_x(a.x, b.x), nv_mul_x(a.y, b.y), nv_mul_x(a.z, b.z), nv_mul_x(a.w, b.w));\n"
    "}\n"
    "vec4 nv_add(vec4 a, vec4 b) {\n"
    "    return vec4(nv_add_x(a.x, b.x), nv_add_x(a.y, b.y), nv_add_x(a.z, b.z), nv_add_x(a.w, b.w));\n"
    "}\n"
    "vec4 nv_mad(vec4 a, vec4 b, vec4 c) { return nv_add(nv_mul(a, b), c); }\n"
    "float nv_dp3(vec4 a, vec4 b) { return nv_sum_x(vec4(nv_mul(a, b).xyz, 0.0)); }\n"
    "float nv_dph(vec4 a, vec4 b) { return nv_sum_x(vec4(nv_mul(a, b).xyz, b.w)); }\n"
    "float nv_dp4(vec4 a, vec4 b) { return nv_sum_x(nv_mul(a, b)); }\n";

static const char k_alu_tail[] =
    "float nv_mul1(float a, float b) { return nv_mul(vec4(a), vec4(b)).x; }\n"
    "vec4 nv_dst(vec4 a, vec4 b) { return vec4(1.0, nv_mul1(a.y, b.y), a.z, b.w); }\n"
    /* nv2a_vsh_key: sign-magnitude order as a signed integer */
    "ivec4 nv_key4(vec4 x) { ivec4 i = floatBitsToInt(x); return i ^ ((i >> 31) & 0x7FFFFFFF); }\n"
    "vec4 nv_min(vec4 a, vec4 b) { return mix(b, a, lessThan(nv_key4(a), nv_key4(b))); }\n"
    "vec4 nv_max(vec4 a, vec4 b) { return mix(b, a, lessThan(nv_key4(b), nv_key4(a))); }\n"
    "vec4 nv_slt(vec4 a, vec4 b) { return vec4(lessThan(nv_key4(a), nv_key4(b))); }\n"
    "vec4 nv_sge(vec4 a, vec4 b) { return vec4(greaterThanEqual(nv_key4(a), nv_key4(b))); }\n"
    /* nv2a_vsh_arl: floor(x) of x flushed, no bias (xemu #2362; -denormal
     * gives c[0] [verified]); NaN, inf and anything too big to be an index
     * address outside the constants, which reads 0 [verified: FLT_MAX, inf,
     * NaN] */
    "int nv_arl(float x) {\n"
    "    float f = floor(nv_ftz(x));\n"
    "    return f >= -4096.0 && f <= 4096.0 ? int(f) : 0x40000000;\n"
    "}\n"
    "vec4 nv_c(int i) { return uint(i) < %du ? c[i] : vec4(0.0); }\n"
    /* nv2a_vsh_rcp: NaN 0x7FFFFFFF, +-0 +-inf, 1 exactly 1; otherwise 1/x
     * truncated: the mantissa floor(2^47 / m) from the GPU's quotient,
     * corrected with the exact remainder (umulExtended; 2^47 - m q is below
     * 2^26 in magnitude, so its low 32 bits are it) */
    "float nv_rcp(float x) {\n"
    "    x = nv_ftz(x);\n"
    "    uint u = floatBitsToUint(x), be = (u >> 23) & 0xFFu, s = u & 0x80000000u;\n"
    "    if ((u & 0x7FFFFFFFu) > 0x7F800000u) return NV_NAN;\n"
    "    if (x == 1.0) return 1.0;\n"
    "    if (be == 0u) return uintBitsToFloat(s | 0x7F800000u);\n"
    "    if (be == 0xFFu) return uintBitsToFloat(s);\n"
    "    uint m = (u & 0x7FFFFFu) | 0x800000u;\n"
    "    if (m == 0x800000u) return uintBitsToFloat(be < 254u ? s | (254u - be) << 23 : s);\n"
    "    if (be >= 253u) return uintBitsToFloat(s);\n"
    "    uint q = uint(140737488355328.0 / float(m)), hi, lo;\n"
    "    umulExtended(m, q, hi, lo);\n"
    "    int rem = int(0u - lo);\n"
    "    for (int i = 0; i < 3; i++) {\n"
    "        if (rem < 0) { q--; rem += int(m); }\n"
    "        else if (rem >= int(m)) { q++; rem -= int(m); }\n"
    "    }\n"
    "    return uintBitsToFloat(s | (253u - be) << 23 | (q & 0x7FFFFFu));\n"
    "}\n"
    /* 1/x, its magnitude clamped to [2^-64, 2^64]; NaN stays NaN */
    "float nv_rcc(float x) {\n"
    "    float q = nv_rcp(x);\n"
    "    uint u = floatBitsToUint(q), m = u & 0x7FFFFFFFu;\n"
    "    return m <= 0x7F800000u\n"
    "        ? uintBitsToFloat((u & 0x80000000u) | clamp(m, 0x1F800000u, 0x5F800000u)) : q;\n"
    "}\n"
    /* 1/sqrt(|x|): NaN 0x7FFFFFFF, 0 +inf, 1 exactly 1 */
    "float nv_rsq(float x) {\n"
    "    float t = abs(nv_ftz(x));\n"
    "    if (isnan(t)) return NV_NAN;\n"
    "    if (t == 1.0) return 1.0;\n"
    "    if (t == 0.0) return NV_INF;\n"
    "    return nv_ftz(inversesqrt(t));\n"
    "}\n"
    /* The ILU's 2^x and log2 tables (nv2a_vsh_alu.h; abaire/nv2a_vsh_cpu
     * 1ae9f755, Unlicense), in integer arithmetic so every driver gives the
     * CPU interpreter's bits. NaN and inf tested on the bits: a driver
     * without SignedZeroInfNanPreserve may fold isnan()/isinf() away. */
    "const uint NV_EXP2T[33] = uint[33](\n"
    "    0x00000u, 0x2CE00u, 0x5AA00u, 0x89800u, 0xB9600u, 0xEA400u,\n"
    "    0x11C400u, 0x14F600u, 0x183800u, 0x1B8E00u, 0x1EF600u, 0x227000u,\n"
    "    0x25FE00u, 0x29A200u, 0x2D5800u, 0x312400u, 0x350600u, 0x38FC00u,\n"
    "    0x3D0800u, 0x412C00u, 0x456800u, 0x49BA00u, 0x4E2400u, 0x52A800u,\n"
    "    0x574600u, 0x5BFC00u, 0x60CE00u, 0x65B800u, 0x6AC200u, 0x6FE400u,\n"
    "    0x752600u, 0x7A8800u, 0x7FFE00u\n"
    ");\n"
    "const uint NV_LOG2T[33] = uint[33](\n"
    "    0x00000u, 0x02DB6u, 0x059BDu, 0x08493u, 0x0AE2Du, 0x0D6A6u,\n"
    "    0x0FE20u, 0x12468u, 0x149CEu, 0x16E47u, 0x191DFu, 0x1B4A1u,\n"
    "    0x1D696u, 0x1F7C9u, 0x2183Fu, 0x23804u, 0x2571Eu, 0x27592u,\n"
    "    0x2936Bu, 0x2B0ABu, 0x2CD5Au, 0x2E97Cu, 0x3051Au, 0x32035u,\n"
    "    0x33AD3u, 0x354F7u, 0x36EA9u, 0x387E9u, 0x3A0BDu, 0x3B928u,\n"
    "    0x3D12Bu, 0x3E8D5u, 0x3FFFFu\n"
    ");\n"
    /* nv2a_vsh_exp2_z: 2^floor(p) times the table's 2^f, f to 13 bits */
    "float nv_exp2z(float p) {\n"
    "    float fl = floor(p);\n"
    "    if (fl < -126.0) return 0.0;\n"
    "    if (fl > 127.0) return NV_INF;\n"
    "    precise float fr = p - fl;\n"
    "    uint F = min(uint(fr * 8192.0), 8191u), j = F >> 8, r = F & 255u;\n"
    "    uint a = NV_EXP2T[j], b = NV_EXP2T[j + 1u];\n"
    "    return uintBitsToFloat(uint(int(fl) + 127) << 23 | (a + (((b - a) * r) >> 8)));\n"
    "}\n"
    /* nv2a_vsh_log2_z: e + log2(mantissa) in units of 2^-26, truncated to a
     * float; without 64-bit integers an exponent of 64 or more in units of
     * 2^-18 (the sum then has 32 bits or more, so the 24 kept are the same) */
    "float nv_log2z(uint u) {\n"
    "    int e = int(u >> 23) - 127, sh = 0;\n"
    "    uint F = (u & 0x7FFFFFu) >> 10, j = F >> 8, r = F & 255u;\n"
    "    uint la = NV_LOG2T[j], lb = NV_LOG2T[j + 1u];\n"
    "    uint n = la * 256u + (lb - la) * r, ae = uint(abs(e)), mag;\n"
    "    if (ae < 64u) mag = e < 0 ? (ae << 26) - n : (ae << 26) + n;\n"
    "    else { sh = 8; mag = e < 0 ? (ae << 18) - ((n + 255u) >> 8) : (ae << 18) + (n >> 8); }\n"
    "    if (mag == 0u) return 0.0;\n"
    "    int m = findMSB(mag);\n"
    "    uint top = m >= 23 ? mag >> uint(m - 23) : mag << uint(23 - m);\n"
    "    return uintBitsToFloat((e < 0 ? 0x80000000u : 0u) | uint(m - 26 + sh + 127) << 23\n"
    "                           | (top & 0x7FFFFFu));\n"
    "}\n"
    /* nv2a_vsh_lit_z: nh at or above +0 (or NaN), p not NaN; p * log2 nh
     * through the MAC's truncating multiplier */
    "float nv_litz(float nh, float p) {\n"
    "    if (p == 0.0) return 1.0;\n"
    "    if (nv_isnan(nh)) return NV_NAN;\n"
    "    if (nh == 0.0) return p < 0.0 ? NV_INF : 0.0;\n"
    "    if (nv_isinf(nh)) return p < 0.0 ? 0.0 : NV_INF;\n"
    "    p = clamp(p, -128.0, uintBitsToFloat(0x42FFFFFFu));\n"
    "    float l = nv_mulrz(nv_log2z(floatBitsToUint(nh)), p);\n"
    "    return l >= 128.0 ? NV_INF : nv_exp2z(l);\n"
    "}\n"
    /* (2^floor(x), x - floor(x), 2^x from the table, 1); a negative x rounded toward -inf
     * to a multiple of 2^-23 first, one above -2^-23 giving (1, 1, 1, 1) */
    "vec4 nv_exp(float x) {\n"
    "    if (isnan(x)) return vec4(NV_INF, x, NV_NAN, 1.0);\n"
    "    x = nv_ftz(x);\n"
    "    if (isinf(x)) return x > 0.0 ? vec4(NV_INF, 0.0, NV_INF, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);\n"
    "    if (x < 0.0 && x > -8388608.0) {\n"
    "        if (x > -1.0 / 8388608.0) return vec4(1.0);\n"
    "        x = floor(x * 8388608.0) * (1.0 / 8388608.0);\n"
    "    }\n"
    "    float f = floor(x);\n"
    "    precise float fr = x - f;\n"
    "    return vec4(nv_ftz(exp2(f)), fr, nv_exp2z(x), 1.0);\n"
    "}\n"
    /* (exponent, mantissa in [1, 2), log2 |x| from the table, 1), from the bits */
    "vec4 nv_log(float x) {\n"
    /* the NaN, payload and all (sign cleared), from the raw bits: through
     * abs and nv_ftz an RTX 5070 (NVIDIA 595, no SignedZeroInfNanPreserve)
     * gave 0x7FC00000 back as another NaN [verified: LOGP_4 golden] */
    "    uint a = floatBitsToUint(x) & 0x7FFFFFFFu;\n"
    "    float t = abs(nv_ftz(x));\n"
    "    uint u = floatBitsToUint(t);\n"
    "    if (a > 0x7F800000u) return uintBitsToFloat(uvec4(a, a, a, 0x3F800000u));\n"
    "    if (t == 0.0) return vec4(-NV_INF, 1.0, -NV_INF, 1.0);\n"
    "    if (isinf(t)) return vec4(NV_INF, 1.0, NV_INF, 1.0);\n"
    "    return vec4(float(int(u >> 23) - 127), uintBitsToFloat((u & 0x7FFFFFu) | 0x3F800000u),\n"
    "                nv_log2z(u), 1.0);\n"
    "}\n"
    /* (1, N.L, N.L > 0 ? N.H^power : 0, 1), c = (N.L, N.H, -, power): N.L
     * at or below +0 in sign-magnitude order gives no light; a denormal
     * N.L no specular; a negative N.H (-0 too) is 0; NaN power 0x7FFFFFFF;
     * N.H^power through the ILU's tables (nv_litz) */
    "vec4 nv_lit(vec4 c) {\n"
    "    vec4 r = vec4(1.0, 0.0, 0.0, 1.0);\n"
    "    uint ux = floatBitsToUint(c.x);\n"
    "    if (int(ux) <= 0) return r;\n"
    "    r.y = c.x;\n"
    "    if ((ux & 0x7F800000u) == 0u) return r;\n"
    "    float nh = nv_ftz(c.y), p = nv_ftz(c.w);\n"
    "    if (!nv_isnan(nh) && (floatBitsToUint(nh) & 0x80000000u) != 0u) nh = 0.0;\n"
    "    if (nv_isnan(p)) { r.z = NV_NAN; return r; }\n"
    "    r.z = nv_litz(nh, p);\n"
    "    return r;\n"
    "}\n"
    /* for oD0/oD1, at the end */
    "vec4 NaNToOne(vec4 s) { return mix(s, vec4(1.0), isnan(s)); }\n";

int d3d8_vsh_generate_glsl(const NV2AVshProgram *program, unsigned flags,
                           char *buf, int bufsize)
{
    StrBuf sb;
    int i, k;
    uint16_t inputs = program->inputs_read;

    sb_init(&sb, buf, bufsize);
    sb_append(&sb,
        "#version 450\n"
        "/* Auto-generated NV2A vertex program (GLSL, Vulkan) */\n");
    if (flags & (D3D8_GLSL_DENORM_FTZ | D3D8_GLSL_SZ_INF_NAN))
        sb_append(&sb, "#extension GL_EXT_spirv_intrinsics : require\n");
    /* SPIR-V float controls (SPV_KHR_float_controls): capability
     * DenormFlushToZero 4465, execution mode 4460; SignedZeroInfNanPreserve
     * 4466 and 4461; for 32-bit floats. */
    if (flags & D3D8_GLSL_DENORM_FTZ)
        sb_append(&sb, "spirv_execution_mode(extensions = [\"SPV_KHR_float_controls\"],"
                       " capabilities = [4465], 4460, 32);\n");
    if (flags & D3D8_GLSL_SZ_INF_NAN)
        sb_append(&sb, "spirv_execution_mode(extensions = [\"SPV_KHR_float_controls\"],"
                       " capabilities = [4466], 4461, 32);\n");
    sb_append(&sb,
        "layout(set = 0, binding = 0, std140) uniform VsC { vec4 c[%d]; };\n"
        D3D8_GLSL_VPCONSTS
        "%s"
        D3D8_GLSL_SATURATE, NV2A_VS_MAX_CONSTANTS,
        (flags & D3D8_GLSL_SCREEN_SPACE) && (flags & D3D8_GLSL_CLIP_RANGE)
            ? ((flags & D3D8_GLSL_CULL_RANGE) ? D3D8_GLSL_VS_OUT_CLIP_CULL : D3D8_GLSL_VS_OUT_CLIP)
            : D3D8_GLSL_VS_OUT);
    sb_append(&sb, "%s%s", k_alu_head,
              (flags & D3D8_GLSL_VSH_EXACT) ? k_alu_exact
              : (flags & D3D8_GLSL_VSH_RZ) ? k_alu_fast_rz : k_alu_fast);
    sb_append(&sb, k_alu_tail, NV2A_VS_MAX_CONSTANTS);
    for (i = 0, k = 0; i < NV2A_VS_MAX_INPUTS; i++)
        if (inputs & (1u << i))
            sb_append(&sb, "layout(location = %d) in vec4 v%d;\n", k++, i);
    sb_append(&sb, "void main() {\n");
    for (i = 0; i <= 11; i++)
        sb_append(&sb, "    vec4 R%d = vec4(0.0);\n", i);
    sb_append(&sb, "    int a0 = 0;\n");
    sb_append(&sb,
        "    /* Output registers, (0,0,0,1) until written, as on hardware */\n"
        "    vec4 oPos = vec4(0,0,0,1);\n"
        "    vec4 oD0  = vec4(0,0,0,1);\n"
        "    vec4 oD1  = vec4(0,0,0,1);\n"
        "    /* oFog as the previous program left it (vp.pt.y: nv2a_vsh_run_fog) */\n"
        "    vec4 oFog = vec4(vp.pt.y,0,0,1);\n"
        "    vec4 oPts = vec4(0,0,0,1);\n"
        "    vec4 oB0  = vec4(0,0,0,1);\n"
        "    vec4 oB1  = vec4(0,0,0,1);\n"
        "    vec4 oT0  = vec4(0,0,0,1);\n"
        "    vec4 oT1  = vec4(0,0,0,1);\n"
        "    vec4 oT2  = vec4(0,0,0,1);\n"
        "    vec4 oT3  = vec4(0,0,0,1);\n"
        "#define R12 oPos\n");
    sb_append(&sb, "    /* --- Program body (%d instructions) --- */\n", program->length);
    for (i = 0; i < program->length; i++) {
        const NV2AVshInstruction *inst = &program->insns[i];
        int m, u;
        sb_append(&sb, "    { /* Instruction %d */\n", i);
        m = emit_mac_op(&sb, inst);
        u = emit_ilu_op(&sb, inst);
        if (m)
            emit_dest_assign(&sb, &inst->mac_dst, "mac");
        if (u)
            emit_dest_assign(&sb, &inst->ilu_dst, "ilu");
        if (inst->mac_op == NV2A_VSH_MAC_ARL)
            sb_append(&sb, "        a0 = a0n;\n");
        sb_append(&sb, "    }\n");
    }
    sb_append(&sb, "#undef R12\n");
    if (flags & D3D8_GLSL_SCREEN_SPACE) {
        /* As the MSL: pixels -> NDC, z -> [0,1], times w again so the
         * rasteriser's divide gives perspective-correct interpolation. */
        sb_append(&sb,
            /* Screen x, y truncated to 1/16 pixel, as the hardware's set-up
             * takes them (nv2a_snap16; Vertex_shader_rounding goldens). */
            "    oPos.xy = trunc(oPos.xy * 16.0) / 16.0;\n"
            "    float pw = (oPos.w == 0.0) ? 1.0 : oPos.w;\n"
            /* The NV2A clamps w to its finite range (+-2^-64..2^64; xemu
             * pgraph's clampAwayZeroInf), so a reciprocal of a zero rhw
             * (RCP: infinity) still lands at its x and y. Wreckless's font
             * quads carry z = 0 and rhw = 0 (the pause menu's items); an
             * infinite w made every coordinate infinite and the text was
             * not drawn. */
            "    if (isinf(pw)) pw = (pw > 0.0) ? 1.84467e+19 : -1.84467e+19;\n"
            /* vp_scale.w: polygon offset's constant part, normalised
             * (nv2a_vp_consts_fill), as the MSL. */
            "    float pz = (oPos.z * vp.vp_scale.z + vp.vp_scale.w) * pw;\n"
            /* W-buffering: the depth is w over the clip range (spec_ctl.w,
             * fog_param.w: nv2a_vp_consts_fill), linear in distance. */
            /* pt_ctl.y bit 2: the triangle's slope offset, raw w, in oPts.y
             * (nv2a_pb_vsh.wbuf_tri_offset). */
            "    float w_off = vp.vp_scale.w + ((vp.pt_ctl.y & 4u) != 0u ? oPts.y * vp.fog_param.w : 0.0);\n"
            "    if (vp.spec_ctl.w != 0u) pz = (pw * vp.fog_param.w + w_off) * pw;\n"
            /* z = zmax times 1/zmax can round an ulp past 1: the far plane
             * would clip Burnout 3's movie quad, which sits at zmax (BO-43).
             * Only that rounding is snapped back; farther geometry clips as
             * on Metal and D3D11. (xemu clamps depth instead,
             * hw/xbox/nv2a/pgraph/vk/draw.c depthClampEnable.) */
            "    if (pz > pw && pz <= pw * 1.000001) pz = pw;\n"
            /* The W-buffer's depth for the fragment shader to write
             * (D3D8_GLSL_VS_OUT); otherwise the depth the divide gives. */
            "    o_wz = (vp.spec_ctl.w != 0u) ? pw * vp.fog_param.w + w_off : pz / pw;\n"
            /* RECOMP_DEBUG=wbuf_earlyz (spec_ctl.w 2, nv2a_wbuf_e): the depth
             * buffer stores E = B / w - B / clip_max; z = B - B w / clip_max
             * with w kept makes the rasteriser's z / w exactly E, so the
             * fragment shader writes none. One fma, the same in every
             * program, so two passes store the same E. With polygon offset,
             * E of the offset w at each vertex (the fragment shader writes
             * it per pixel when it has combiners, NV2A_RC_WBUF_E). */
            "    if (vp.spec_ctl.w == 2u) {\n"
            "        float wbb = 0.0009765625 * vp.fog_param.w;\n"
            "        if (w_off == 0.0) pz = fma(-wbb, pw, 0.0009765625);\n"
            "        else pz = o_wz > 0.0 ? wbb * (1.0 / o_wz - 1.0) * pw : pw;\n"
            "    }\n"
            "    gl_Position = vec4((oPos.xy * vp.vp_scale.xy + vp.vp_off.xy) * pw, pz, pw);\n");
        if (flags & D3D8_GLSL_CLIP_RANGE)
            /* BO-332: the title's clip range instead of the far plane (see
             * d3d8_glsl.h). Window z times w is linear in clip space, so
             * the clipper cuts where xemu's per-fragment test would. */
            sb_append(&sb,
            /* W-buffered, w itself against the raw range (pt_ctl.zw):
             * affine in clip space too. */
            "    gl_ClipDistance[0] = vp.spec_ctl.z == 0u ? pw : vp.spec_ctl.w != 0u\n"
            "        ? pw - uintBitsToFloat(vp.pt_ctl.z) : pz - vp.vp_off.z * pw;\n"
            "    gl_ClipDistance[1] = vp.spec_ctl.z == 0u ? pw : vp.spec_ctl.w != 0u\n"
            "        ? uintBitsToFloat(vp.pt_ctl.w) - pw : vp.vp_off.w * pw - pz;\n");
        if ((flags & D3D8_GLSL_CLIP_RANGE) && (flags & D3D8_GLSL_CULL_RANGE))
            /* CULL_NEAR_FAR: the primitive goes when every vertex's window
             * z is out on the same side (d3d8_glsl.h). */
            sb_append(&sb,
            "    gl_CullDistance[0] = (vp.pt_ctl.y & 1u) != 0u ? oPos.z - uintBitsToFloat(vp.pt_ctl.z) : 1.0;\n"
            "    gl_CullDistance[1] = (vp.pt_ctl.y & 1u) != 0u ? uintBitsToFloat(vp.pt_ctl.w) - oPos.z : 1.0;\n");
        /* The fog distance, whose factor the fragment shader takes per
         * pixel (D3D8_GLSL_FOG); 1, no fog, when fog is off. */
        sb_append(&sb,
            "    {\n"
            "        oFog = vec4(vp.fog_ctl.x != 0u ? oFog.x : 1.0);\n"
            "        if (vp.spec_ctl.x == 0u) { oD1 = vec4(0, 0, 0, 1); oB1 = oD1; }\n"
            "        else if (vp.spec_ctl.y == 0u) { oD1.w = 1.0; oB1.w = 1.0; }\n"
            "    }\n");
    } else {
        sb_append(&sb, "    gl_Position = oPos;\n"
                       "    o_wz = oPos.w != 0.0 ? oPos.z / oPos.w : 0.0;\n");
    }
    /* A point list needs PointSize written; NV2A's unwritten oPts reads 0,
     * which Vulkan leaves undefined, so it draws one pixel. */
    /* A NaN colour component reads 1, then the clamp [verified: xemu
     * glsl/vsh.c, vtxD0 = clamp(NaNToOne(oD0), 0.0, 1.0)]. */
    sb_append(&sb,
        "    o_d0 = saturate(NaNToOne(oD0));\n"
        "    o_d1 = saturate(NaNToOne(oD1));\n"
        /* the back colours (D3D8_GLSL_TWO_SIDE), as oD0/oD1 [guess: the
         * same clamp and NaN rule] */
        "    o_b0 = saturate(NaNToOne(oB0));\n"
        "    o_b1 = saturate(NaNToOne(oB1));\n"
        "    o_t0 = oT0; o_t1 = oT1; o_t2 = oT2; o_t3 = oT3;\n"
        /* nv2a_fog_dist_clamp: finite distances held at +-2^100; an
         * infinite one sent as +-2^126, which D3D8_GLSL_FOG takes back to
         * infinity: interpolated as infinity, v0 + b (v1 - v0) is NaN. */
        "    {\n"
        "        uint fb = floatBitsToUint(oFog.x) & 0x7FFFFFFFu;\n"
        "        o_fog = fb == 0x7F800000u ? sign(oFog.x) * 8.507059e37\n"
        "              : fb > 0x7F800000u ? oFog.x : clamp(oFog.x, -1.2676506e30, 1.2676506e30);\n"
        "    }\n");
    if (flags & D3D8_GLSL_SCREEN_SPACE)
        /* The point size as xemu's (glsl/vsh.c, vsh-ff.c; nv2a_vp_consts):
         * SET_POINT_SIZE; a program's own oPts.x under POINT_PARAMS_ENABLE;
         * the fixed-function formula on the eye distance its program left
         * in oPts.x. In guest pixels, times the render scale (pt.z), a
         * program's own oPts too: xemu leaves that one unscaled, which xemu
         * #3179 (open, no fix yet) reports as sprites shrinking by the
         * scale; the fix suggested there scales at gl_PointSize, after any
         * clamp, as here. A uniform branch: the same for every vertex. */
        sb_append(&sb,
            "    {\n"
            "        float ps = vp.pt.x;\n"
            "        if (vp.pt_ctl.x == 1u) ps = oPts.x;\n"
            "        else if (vp.pt_ctl.x == 2u) {\n"
            "            float d = oPts.x, mn = min(vp.pp1.w, 63.875);\n"
            "            float mx = min(vp.pp0.w + mn, 63.875);\n"
            "            ps = clamp((inversesqrt(vp.pp0.x + vp.pp0.y * d + vp.pp0.z * d * d)\n"
            "                        + vp.pp1.z) * vp.pp0.w + vp.pp1.w, mn, mx);\n"
            "        }\n"
            /* the hardware's square (D3D8_GLSL_POINT_RULE) */
            D3D8_GLSL_POINT_VS("oPos.xy", "ps")
            "    }\n"
            "}\n");
    else
        sb_append(&sb, "    gl_PointSize = max(oPts.x, 1.0);\n"
                       "    o_pc = vec4(0.0);\n"
                       "}\n");
    return sb.overflow ? -1 : sb.pos;
}

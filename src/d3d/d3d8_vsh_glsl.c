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
 *  - MAD and the dot products unfused (`precise`): the hardware rounds each
 *    product before it adds, and sums a dot product left to right;
 *  - zero times anything, inf and NaN included, is +0, in MUL, MAD, DST and
 *    the dot products' products (RADV makes one v_mul_dx9_zero of it);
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
 * D3D8_GLSL_VSH_EXACT (RECOMP_DEBUG=vsh_exact, k_alu_exact) runs every MAC
 * op one component at a time, as nv2a_vsh_alu.h, for comparison. Only one
 * of the two sets is in the text: glslang keeps a function that a dead
 * branch calls, and the driver inlines it before it drops it.
 *
 * The ILU ops (once per instruction, scalar) are always exact, but for the
 * hardware's own approximations of 2^x, log2 and 1/sqrt, as the CPU's.
 *
 * Measured on RADV (Radeon 890M) with nv2a_backend_smoke vshcost, for the
 * fixed-function transform / with reflection texgen / a skinned, lit
 * title-shaped program: ACO instructions per vertex 179 / 335 / 236 before
 * these rules, 191 / 388 / 235 with them but the NaN and FLT_MAX ones,
 * 772 / 2122 / 1243 with vsh_exact. With the NaN and FLT_MAX test (branch
 * vshmath; RADV_DEBUG=shaders counts, s_delay_alu and s_nop left out):
 * 174 / 356 / 212 -> 227 / 525 / 259 instructions an ordinary vertex runs
 * (+30% / +47% / +22%: an AND, a compare and the skipped branch an op),
 * 189 / 370 / 241 -> 381 / 1074 / 524 in all; compile (glslang and the
 * driver, MESA_SHADER_CACHE_DISABLE) about 9 / 13 / 10 ms -> 13 / 26 /
 * 16 ms. */
static const char k_alu_head[] =
    "#define NV_FMAX uintBitsToFloat(0x7F7FFFFFu)\n"
    "#define NV_INF uintBitsToFloat(0x7F800000u)\n"
    "#define NV_NAN uintBitsToFloat(0x7FFFFFFFu)\n"
    /* a denormal to the zero of its sign */
    "float nv_ftz(float x) {\n"
    "    uint u = floatBitsToUint(x);\n"
    "    return (u & 0x7F800000u) != 0u ? x : uintBitsToFloat(u & 0x80000000u);\n"
    "}\n"
    /* -x as the sign bit flipped, a NaN's too (emit_source_n) */
    "vec4 nv_neg(vec4 x) { return uintBitsToFloat(floatBitsToUint(x) ^ uvec4(0x80000000u)); }\n"
    "float nv_neg1(float x) { return uintBitsToFloat(floatBitsToUint(x) ^ 0x80000000u); }\n";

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
     * underflow a zero of the product's sign; finite overflow +-FLT_MAX */
    "float nv_mul_x(float a, float b) {\n"
    "    a = nv_ftz(a); b = nv_ftz(b);\n"
    "    precise float r = a * b;\n"
    "    uint u = floatBitsToUint(r);\n"
    "    if (a == 0.0 || b == 0.0) return 0.0;\n"
    "    if (isnan(r)) return NV_NAN;\n"
    "    if ((u & 0x7F800000u) == 0u) return uintBitsToFloat(u & 0x80000000u);\n"
    "    if (isinf(r) && !isinf(a) && !isinf(b)) return uintBitsToFloat(u - 1u);\n"
    "    return r;\n"
    "}\n"
    /* nv2a_vsh_add: flushed inputs; a zero or denormal sum +0 */
    "float nv_add_x(float a, float b) {\n"
    "    a = nv_ftz(a); b = nv_ftz(b);\n"
    "    precise float r = a + b;\n"
    "    uint u = floatBitsToUint(r);\n"
    "    if (isnan(r)) return NV_NAN;\n"
    "    if ((u & 0x7F800000u) == 0u) return 0.0;\n"
    "    if (isinf(r) && !isinf(a) && !isinf(b)) return uintBitsToFloat(u - 1u);\n"
    "    return r;\n"
    "}\n"
    "vec4 nv_mul(vec4 a, vec4 b) {\n"
    "    return vec4(nv_mul_x(a.x, b.x), nv_mul_x(a.y, b.y), nv_mul_x(a.z, b.z), nv_mul_x(a.w, b.w));\n"
    "}\n"
    "vec4 nv_add(vec4 a, vec4 b) {\n"
    "    return vec4(nv_add_x(a.x, b.x), nv_add_x(a.y, b.y), nv_add_x(a.z, b.z), nv_add_x(a.w, b.w));\n"
    "}\n"
    "vec4 nv_mad(vec4 a, vec4 b, vec4 c) { return nv_add(nv_mul(a, b), c); }\n"
    "float nv_dp3(vec4 a, vec4 b) {\n"
    "    return nv_add_x(nv_add_x(nv_mul_x(a.x, b.x), nv_mul_x(a.y, b.y)), nv_mul_x(a.z, b.z));\n"
    "}\n"
    "float nv_dph(vec4 a, vec4 b) { return nv_add_x(nv_dp3(a, b), b.w); }\n"
    "float nv_dp4(vec4 a, vec4 b) { return nv_add_x(nv_dp3(a, b), nv_mul_x(a.w, b.w)); }\n";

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
    /* nv2a_vsh_rcp: NaN 0x7FFFFFFF, +-0 +-inf, 1 exactly 1 */
    "float nv_rcp(float x) {\n"
    "    x = nv_ftz(x);\n"
    "    if (isnan(x)) return NV_NAN;\n"
    "    if (x == 1.0) return 1.0;\n"
    "    if (x == 0.0) return uintBitsToFloat(floatBitsToUint(x) | 0x7F800000u);\n"
    "    return nv_ftz(1.0 / x);\n"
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
    /* (2^floor(x), x - floor(x), 2^x, 1); a negative x rounded toward -inf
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
    "    return vec4(nv_ftz(exp2(f)), fr, nv_ftz(exp2(x)), 1.0);\n"
    "}\n"
    /* (exponent, mantissa in [1, 2), log2 |x|, 1), from the bits */
    "vec4 nv_log(float x) {\n"
    "    float t = abs(nv_ftz(x));\n"
    "    uint u = floatBitsToUint(t);\n"
    "    if (isnan(t)) return vec4(t, t, t, 1.0);\n"
    "    if (t == 0.0) return vec4(-NV_INF, 1.0, -NV_INF, 1.0);\n"
    "    if (isinf(t)) return vec4(NV_INF, 1.0, NV_INF, 1.0);\n"
    "    return vec4(float(int(u >> 23) - 127), uintBitsToFloat((u & 0x7FFFFFu) | 0x3F800000u),\n"
    "                log2(t), 1.0);\n"
    "}\n"
    /* (1, N.L, N.L > 0 ? N.H^power : 0, 1), c = (N.L, N.H, -, power): N.L
     * at or below +0 in sign-magnitude order gives no light; a denormal
     * N.L no specular; a negative N.H (-0 too) is 0; power clamped to
     * +-128; NaN power or result 0x7FFFFFFF. pow as powf: x^0 = 1. */
    "vec4 nv_lit(vec4 c) {\n"
    "    vec4 r = vec4(1.0, 0.0, 0.0, 1.0);\n"
    "    uint ux = floatBitsToUint(c.x);\n"
    "    if (int(ux) <= 0) return r;\n"
    "    r.y = c.x;\n"
    "    if ((ux & 0x7F800000u) == 0u) return r;\n"
    "    float nh = nv_ftz(c.y), p = nv_ftz(c.w);\n"
    "    if (!isnan(nh) && (floatBitsToUint(nh) & 0x80000000u) != 0u) nh = 0.0;\n"
    "    if (isnan(p)) { r.z = NV_NAN; return r; }\n"
    "    p = clamp(p, -128.0, 128.0);\n"
    /* x^0 = 1 chosen on the bits: as a float select, a driver that need
     * not keep NaNs (no SignedZeroInfNanPreserve) folds it into exp2(0 * y)
     * and 0^0 came out NaN (RADV, vsh_fc=0: LIT 14 of 448 records) */
    "    uint q = floatBitsToUint(exp2(p * log2(nh)));\n"
    "    q = p == 0.0 ? 0x3F800000u : (q & 0x7FFFFFFFu) > 0x7F800000u ? 0x7FFFFFFFu : q;\n"
    "    r.z = nv_ftz(uintBitsToFloat(q));\n"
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
              (flags & D3D8_GLSL_VSH_EXACT) ? k_alu_exact : k_alu_fast);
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
            "    if (vp.spec_ctl.w != 0u) pz = (pw * vp.fog_param.w + vp.vp_scale.w) * pw;\n"
            /* z = zmax times 1/zmax can round an ulp past 1: the far plane
             * would clip Burnout 3's movie quad, which sits at zmax (BO-43).
             * Only that rounding is snapped back; farther geometry clips as
             * on Metal and D3D11. (xemu clamps depth instead,
             * hw/xbox/nv2a/pgraph/vk/draw.c depthClampEnable.) */
            "    if (pz > pw && pz <= pw * 1.000001) pz = pw;\n"
            /* The W-buffer's depth for the fragment shader to write
             * (D3D8_GLSL_VS_OUT); otherwise the depth the divide gives. */
            "    o_wz = (vp.spec_ctl.w != 0u) ? pw * vp.fog_param.w + vp.vp_scale.w : pz / pw;\n"
            /* RECOMP_DEBUG=wbuf_earlyz (spec_ctl.w 2, nv2a_wbuf_e): the depth
             * buffer stores E = B / w - B / clip_max; z = B - B w / clip_max
             * with w kept makes the rasteriser's z / w exactly E, so the
             * fragment shader writes none. One fma, the same in every
             * program, so two passes store the same E. With polygon offset,
             * E of the offset w at each vertex (the fragment shader writes
             * it per pixel when it has combiners, NV2A_RC_WBUF_E). */
            "    if (vp.spec_ctl.w == 2u) {\n"
            "        float wbb = 0.0009765625 * vp.fog_param.w;\n"
            "        if (vp.vp_scale.w == 0.0) pz = fma(-wbb, pw, 0.0009765625);\n"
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

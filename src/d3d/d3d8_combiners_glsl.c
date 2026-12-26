/**
 * NV2A register combiners -> GLSL fragment shader for Vulkan (see
 * d3d8_glsl.h). Line for line d3d8_combiners_msl.c; only the syntax differs
 * (textures are set-1 bindings, texture() with a bias, discard).
 */

#include "d3d8_glsl.h"
#include <stdio.h>
#include <string.h>

/* The shader mirrors nv2a_rc_eval_regs (src/kernel/nv2a_combiner.c), as the
 * MSL does; see the comment block at the top of d3d8_combiners_msl.c. */

#define EMIT(fmt, ...) do { \
    int _n = snprintf(buf + off, bufsize - off, fmt, ##__VA_ARGS__); \
    if (_n < 0 || off + _n >= bufsize) return -1; \
    off += _n; \
} while (0)

/* An input as vec3 (RGB portion) or float (alpha portion), before mapping. */
static void input_src(const NV2ACombinerInput *in, int alpha_portion,
                      char *out, size_t n)
{
    int reg = (int)in->reg & 0xF;
    if (alpha_portion)
        snprintf(out, n, "x%d.%s", reg, in->alpha_rep ? "a" : "b");
    else
        snprintf(out, n, "x%d.%s", reg, in->alpha_rep ? "aaa" : "rgb");
}

/* NV2A_TEXMODE_CUBE_2D (d3d8_combiners_parse.h): a direction's coordinates
 * on its major axis's face, in [-1, 1], with the faces turned as xemu turns
 * them (glsl/psh.c remapCubeTo2D: the cube face's s, and its t negated);
 * with no strictly largest axis, the z face, as there. A zero direction
 * reads (0, 0), the texel (0, 0) the hardware shows for one [measured:
 * nxdk_pgraph_tests_golden_results Texture_2D_as_cubemap/
 * CubemapZeroVector_Bad2D, all three squares texel (0, 0)'s magenta]; xemu
 * divides by 0 there. */
static const char s_cube_2d[] =
    "vec2 rc_cube_2d(vec3 d) {\n"
    "    vec3 a = abs(d), f;\n"
    "    if (a.x > a.y && a.x > a.z) f = vec3(d.x > 0.0 ? -d.z : d.z, d.y, a.x);\n"
    "    else if (a.y > a.x && a.y > a.z) f = vec3(d.x, d.y > 0.0 ? -d.z : d.z, a.y);\n"
    "    else f = vec3(d.z > 0.0 ? d.x : -d.x, d.y, a.z);\n"
    "    return f.z > 0.0 ? f.xy / f.z : vec2(0.0);\n"
    "}\n";

/* A cube map at direction d (samplerCube): a zero direction reads texel
 * (0, 0) of the +X face, as the hardware does [measured:
 * nxdk_pgraph_tests_golden_results Texture_cubemap/CubemapZeroVector and the
 * Dot*ZeroVector cases: magenta, +X's texel (0, 0)]; Vulkan leaves a zero
 * direction's face undefined. (1, 0.9999, 0.9999) is that texel's corner on
 * +X (s = -z, t = -y, as the CPU path's nv2a_cube_face). */
static const char s_cube_dir[] =
    "vec3 rc_cube_dir(vec3 d) {\n"
    "    return d == vec3(0.0) ? vec3(1.0, 0.9999, 0.9999) : d;\n"
    "}\n";

/* DOT_RFLCT_SPEC(_CONST): the eye e reflected about n, 2 n (n.e) / (n.n) - e
 * (xemu psh.c); a zero n gives the zero direction [measured: Texture_cubemap/
 * DotReflectSpecZeroVector "N=0,E=+X" reads +X's texel (0, 0), where xemu's
 * 0 / 0 is undefined]. */
static const char s_reflect[] =
    "vec3 rc_reflect(vec3 n, vec3 e) {\n"
    "    float nn = dot(n, n);\n"
    "    return nn > 0.0 ? 2.0 * n * dot(n, e) / nn - e : vec3(0.0);\n"
    "}\n";

/* The stage a dependent stage i reads (state->input_tex), as xemu psh.c's
 * ps.input_tex: stage 1 reads 0; an input not before i reads i - 1. */
static int stage_input(const NV2ACombinerState *state, int i)
{
    return i == 1 ? 0 : state->input_tex[i] < i ? state->input_tex[i] : i - 1;
}

/* A cube direction's coordinates on its face, 0..1, as nv2a_cube_face (the
 * CPU path's); for the border colour of a cube stage (border_code). */
static const char s_cube_st[] =
    "vec2 rc_cube_st(vec3 d) {\n"
    "    vec3 a = abs(d);\n"
    "    float ma; vec2 sc;\n"
    "    if (a.x >= a.y && a.x >= a.z) { ma = a.x; sc = vec2(d.x > 0.0 ? -d.z : d.z, -d.y); }\n"
    "    else if (a.y >= a.z) { ma = a.y; sc = vec2(d.x, d.y > 0.0 ? d.z : -d.z); }\n"
    "    else { ma = a.z; sc = vec2(d.z > 0.0 ? d.x : -d.x, -d.y); }\n"
    "    return ma > 0.0 ? (sc / ma + 1.0) * 0.5 : vec2(0.0);\n"
    "}\n";

/* Stage i's coordinate `c` with its texture's own border (NV2A_RC_TEX_INSET:
 * scaled and offset into the stored image). dims 2: a vec2 already times
 * pc.tex_scale[i].xy, whose offset is always added: it also carries the tent
 * filter's nudge (nv2a_tent_shift), 0 without either. dims 3: a volume's vec3,
 * as it is without a border. */
static const char *inset_coord(const NV2ACombinerState *st, int i, const char *c,
                               int dims, char *o, size_t n)
{
    if (dims == 3 && !(st->tex_signed[i] & NV2A_RC_TEX_INSET))
        return c;
    if (dims == 3)
        snprintf(o, n, "(%s) * vec3(pc.tex_scale[%d].xy, pc.bump_lum[%d].x)"
                 " + vec3(pc.tex_scale[%d].zw, pc.bump_lum[%d].y)", c, i, i, i, i);
    else
        snprintf(o, n, "(%s) + pc.tex_scale[%d].zw", c, i);
    return o;
}

/* The border colour (tex_border, NV2A_RC_TEX_BORDER_P; nv2a_stage_border_bits)
 * for stage i sampled at `c`: kind 0 a normalised 2D coordinate, 1 a
 * volume's (vec3), 2 a cube direction (the face's coordinates). The sampler
 * clamps to the edge; the share of the filter's footprint outside the
 * texture on a border axis (half a texel's ramp, linear; all or nothing,
 * nearest) takes the colour, raw A8R8G8B8, before any signed channel is
 * taken back. At the size of the level the stage samples (its LOD with the
 * stage's bias, nearest level). Empty when the stage does not border. */
static void border_code(const NV2ACombinerState *st, int i, const char *c, int kind,
                        char *o, size_t n)
{
    unsigned bb = (st->tex_border >> (2 * i)) & 3u;
    int bp = kind == 1 && (st->tex_signed[i] & NV2A_RC_TEX_BORDER_P);
    const char *vt = kind == 1 ? "vec3" : "vec2";
    char f[48];

    if (kind == 2 && !bb)
        bp = 0;
    if (!bb && !bp) {
        o[0] = 0;
        return;
    }
    snprintf(f, sizeof f, "%s%s%s%s%s", bb & 1u ? "cov.x" : "",
             (bb & 1u) && (bb & 2u) ? " * " : "", bb & 2u ? "cov.y" : "",
             bp && bb ? " * " : "", bp ? "cov.z" : "");
    snprintf(o, n,
             "    {\n"
             "        float blv = clamp(floor(textureQueryLod(tex%d, %s).x + pc.tex_bias[%d] + 0.5),"
             " 0.0, float(textureQueryLevels(tex%d) - 1));\n"
             "        %s ts = %s(textureSize(tex%d, int(blv)));\n"
             "        %s bt = %s%s%s * ts;\n"
             "        %s cov = pc.bump_lum[%d].w > 0.5\n"
             "            ? clamp(bt + 0.5, 0.0, 1.0) * clamp(ts - bt + 0.5, 0.0, 1.0)\n"
             "            : %s(greaterThanEqual(bt, %s(0.0))) * %s(lessThan(bt, ts));\n"
             "        x%d = mix(unpackUnorm4x8(floatBitsToUint(pc.bump_lum[%d].z)).zyxw, x%d, %s);\n"
             "    }\n",
             i, c, i, i,
             vt, vt, i,
             vt, kind == 2 ? "rc_cube_st(" : "(", c, ")",
             vt, i,
             vt, vt, vt,
             8 + i, i, 8 + i, f);
}

static const char s_rc_helpers[] =
    "float rc_map(float x, int m) {\n"
    "    if (m == 0) return max(x, 0.0);\n"
    "    if (m == 1) return 1.0 - saturate(x);\n"
    "    if (m == 2) return 2.0 * max(x, 0.0) - 1.0;\n"
    "    if (m == 3) return 1.0 - 2.0 * max(x, 0.0);\n"
    "    if (m == 4) return max(x, 0.0) - 0.5;\n"
    "    if (m == 5) return 0.5 - max(x, 0.0);\n"
    "    if (m == 6) return x;\n"
    "    return -x;\n"
    "}\n"
    "vec3 rc_map3(vec3 x, int m) {\n"
    "    return vec3(rc_map(x.r, m), rc_map(x.g, m), rc_map(x.b, m));\n"
    "}\n"
    "float rc_op(float x, int op) {\n"
    "    if (op == 1) x -= 0.5;\n"
    "    else if (op == 2) x *= 2.0;\n"
    "    else if (op == 3) x = (x - 0.5) * 2.0;\n"
    "    else if (op == 4) x *= 4.0;\n"
    "    else if (op == 6) x *= 0.5;\n"
    "    return clamp(x, -1.0, 1.0);\n"
    "}\n"
    /* A UNORM byte read as two's complement, / 127: xemu psh.c sign3. */
    "float rc_sign8(float x) {\n"
    "    x *= 255.0;\n"
    "    return x >= 128.0 ? (x - 256.0) / 127.0 : x / 127.0;\n"
    "}\n"
    "vec3 rc_op3(vec3 x, int op) {\n"
    "    return vec3(rc_op(x.r, op), rc_op(x.g, op), rc_op(x.b, op));\n"
    "}\n";

/* BO-110, HDR variant (as s_rc_helpers_hdr in d3d8_combiners_msl.c): the
 * upper bound of a value is a parameter (pc.hdr.x, per draw); the lower
 * bounds and every [0, 1] clamp that feeds a complement or a selector stay. */
static const char s_rc_helpers_hdr[] =
    "float rc_map(float x, int m) {\n"
    "    if (m == 0) return max(x, 0.0);\n"
    "    if (m == 1) return 1.0 - saturate(x);\n"
    "    if (m == 2) return 2.0 * saturate(x) - 1.0;\n"
    "    if (m == 3) return 1.0 - 2.0 * saturate(x);\n"
    "    if (m == 4) return saturate(x) - 0.5;\n"
    "    if (m == 5) return 0.5 - saturate(x);\n"
    "    if (m == 6) return x;\n"
    "    return -x;\n"
    "}\n"
    "vec3 rc_map3(vec3 x, int m) {\n"
    "    return vec3(rc_map(x.r, m), rc_map(x.g, m), rc_map(x.b, m));\n"
    "}\n"
    "float rc_op(float x, int op, float hi) {\n"
    "    if (op == 1) x -= 0.5;\n"
    "    else if (op == 2) x *= 2.0;\n"
    "    else if (op == 3) x = (x - 0.5) * 2.0;\n"
    "    else if (op == 4) x *= 4.0;\n"
    "    else if (op == 6) x *= 0.5;\n"
    "    return clamp(x, -1.0, hi);\n"
    "}\n"
    "float rc_sign8(float x) {\n"
    "    x *= 255.0;\n"
    "    return x >= 128.0 ? (x - 256.0) / 127.0 : x / 127.0;\n"
    "}\n"
    "vec3 rc_op3(vec3 x, int op, float hi) {\n"
    "    return vec3(rc_op(x.r, op, hi), rc_op(x.g, op, hi), rc_op(x.b, op, hi));\n"
    "}\n";

/* The constants with the HDR member at the end (VkPsConsts). */
#define D3D8_GLSL_PSCONSTS_HDR \
    "layout(set = 0, binding = 2, std140) uniform PsConsts {\n" \
    "    vec4 c0[8]; vec4 c1[8]; vec4 fc0; vec4 fc1; vec4 fog_color;\n" \
    "    uvec4 atest; uvec4 alpha_only; vec4 tex_scale[4]; uvec4 tex_mode;\n" \
    "    vec4 tex_bias;\n" \
    "    vec4 bump_mat[4]; vec4 bump_lum[4];\n" \
    "    vec4 hdr; uvec4 sprite;\n" \
    "    vec4 win[8]; uvec4 win_ctl;\n" \
    "    uvec4 stip[8]; vec4 stip_ctl;\n" \
    "    vec4 fog_fn; uvec4 fog_fctl;\n" \
    "} pc;\n"

static int generate(const NV2ACombinerState *state, char *buf, int bufsize, int hdr);

int d3d8_combiners_generate_glsl(const NV2ACombinerState *state,
                                 char *buf, int bufsize)
{
    return generate(state, buf, bufsize, 0);
}

int d3d8_combiners_generate_glsl_hdr(const NV2ACombinerState *state,
                                     char *buf, int bufsize)
{
    return generate(state, buf, bufsize, 1);
}

static int generate(const NV2ACombinerState *state, char *buf, int bufsize, int hdr)
{
    const char *OPHI = hdr ? ", hi" : "", *OPHA = hdr ? ", 1.0" : "";
    static const char *const in_name[4] = { "A", "B", "C", "D" };
    char src[32], cs[96], ci[256], bc[1024];
    int off = 0;
    int i, s, k;

    EMIT("#version 450\n"
         "/* Auto-generated NV2A register combiners (GLSL, Vulkan) */\n");
    EMIT("%s", D3D8_GLSL_SATURATE);
    EMIT("%s", hdr ? D3D8_GLSL_PSCONSTS_HDR : D3D8_GLSL_PSCONSTS);
    if (state->wbuffer & NV2A_RC_AFFINE)
        EMIT("%s", state->wbuffer & NV2A_RC_FLAT ? D3D8_GLSL_FS_IN_AFFINE_FLAT
                                                : D3D8_GLSL_FS_IN_AFFINE);
    else
        EMIT("%s", state->wbuffer & NV2A_RC_FLAT ? D3D8_GLSL_FS_IN_FLAT : D3D8_GLSL_FS_IN);
    /* A point sprite (SET_POINT_SMOOTH_ENABLE on a point list, pc.sprite.x):
     * stage 3 reads the point coordinate [verified: xemu glsl/psh.c, pT3 =
     * vec4(gl_PointCoord, 1.0, 1.0)]. A uniform branch, so one shader
     * serves both. Vulkan's gl_PointCoord has t 0 at framebuffer row 0, the
     * guest surface's top, as in xemu's Vulkan renderer. xemu #3092 (open,
     * no fix) reports xemu's sprites mirrored against the hardware on both
     * its renderers, though its GL one gets the opposite t (lower-left
     * framebuffer origin, origin UPPER_LEFT): which way the hardware runs is
     * not settled, so this is left as xemu has it. */
    /* Under the point rule (D3D8_GLSL_POINT_RULE) the host point is larger
     * than the hardware's square: its coordinate, D3D8_GLSL_POINT_COORD. */
    EMIT("vec4 i_t3_sprite() {\n"
         "    if (pc.sprite.x == 0u) return i_t3;\n"
         "    return (pc.sprite.z & 1u) != 0u ? vec4(" D3D8_GLSL_POINT_COORD ", 1.0, 1.0)\n"
         "                                    : vec4(gl_PointCoord, 1.0, 1.0);\n"
         "}\n"
         "#define i_t3 i_t3_sprite()\n");
    EMIT("layout(location = 0) out vec4 o_color;\n");
    for (i = 0; i < NV2A_MAX_TEXTURES; i++) {
        int m = (int)state->tex_mode[i];
        if (m == NV2A_TEXMODE_NONE || m == NV2A_TEXMODE_PASSTHRU
                || m == NV2A_TEXMODE_CLIPPLANE)
            continue;
        EMIT("layout(set = 1, binding = %d) uniform %s tex%d;\n", i,
             /* a dot mode in stage 0 (never chosen) samples as 2D */
             m == NV2A_TEXMODE_3D || (m == NV2A_TEXMODE_DOT_STR_3D && i > 0) ? "sampler3D" :
             m == NV2A_TEXMODE_CUBEMAP || (nv2a_texmode_is_cube(m) && i > 0)
             ? "samplerCube" : "sampler2D", i);
    }
    EMIT("%s", hdr ? s_rc_helpers_hdr : s_rc_helpers);
    EMIT("%s", D3D8_GLSL_CSC);
    {
        int cube2d = 0, cube = 0, refl = 0;
        for (i = 0; i < NV2A_MAX_TEXTURES; i++) {
            int m = (int)state->tex_mode[i];
            cube2d |= m == NV2A_TEXMODE_CUBE_2D || m == NV2A_TEXMODE_DOT_RFLCT_DIFF_2D
                   || m == NV2A_TEXMODE_DOT_RFLCT_SPEC_2D || m == NV2A_TEXMODE_DOT_STR_CUBE_2D
                   || m == NV2A_TEXMODE_DOT_RFLCT_SPEC_CONST_2D;
            cube |= nv2a_texmode_is_cube(m);
            refl |= m == NV2A_TEXMODE_DOT_RFLCT_SPEC || m == NV2A_TEXMODE_DOT_RFLCT_SPEC_2D
                 || m == NV2A_TEXMODE_DOT_RFLCT_SPEC_CONST
                 || m == NV2A_TEXMODE_DOT_RFLCT_SPEC_CONST_2D;
        }
        if (cube2d)
            EMIT("%s", s_cube_2d);
        if (cube)
            EMIT("%s", s_cube_dir);
        for (i = 0; i < NV2A_MAX_TEXTURES; i++)
            if (nv2a_texmode_is_cube((int)state->tex_mode[i]) && ((state->tex_border >> (2 * i)) & 3u))
                break;
        if (i < NV2A_MAX_TEXTURES)
            EMIT("%s", s_cube_st);
        if (refl)
            EMIT("%s", s_reflect);
    }
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if (state->tex_shadow[i])
            break;
    if (i < NV2A_MAX_TEXTURES)
        /* A depth word in the zeta surface's own float form (SET_CONTROL0
         * Z_FORMAT; nv2a_f24_to_float, nv2a_f16_to_float) from a depth in
         * depth units, rounded to nearest (the depth image's z / zmax comes
         * back an ulp or so off), and back. */
        EMIT("uint zf_enc24(float z) {\n"
             "    uint b = floatBitsToUint(max(z, 0.0));\n"
             "    return b == 0u ? 0u : min((b + 0x40u) >> 7, 0xFFFFFFu);\n"
             "}\n"
             "uint zf_enc16(float z) {\n"
             "    uint b = floatBitsToUint(max(z, 0.0));\n"
             "    return b < 0x3C000000u ? 0u : min((b - 0x3C000000u + 0x400u) >> 11, 0xFFFFu);\n"
             "}\n"
             "float zf_dec24(uint w) {\n"
             "    w &= 0xFFFFFFu;\n"
             "    return w == 0u ? 0.0 : uintBitsToFloat(w << 7);\n"
             "}\n"
             "float zf_dec16(uint w) {\n"
             "    w &= 0xFFFFu;\n"
             "    return w == 0u ? 0.0 : uintBitsToFloat((w << 11) + 0x3C000000u);\n"
             "}\n");
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if (nv2a_texmode_is_dot((int)state->tex_mode[i]))
            break;
    if (i < NV2A_MAX_TEXTURES)
        /* xemu psh.c's dot mappings: [0, 1] bytes to signed. */
        EMIT("float dm_s1(float x) { x *= 255.0; return (x - 128.0) / 127.0; }\n"
             "float dm_s2(float x) { x *= 255.0; return x >= 128.0 ? (x - 255.5) / 127.5 : (x + 0.5) / 127.5; }\n"
             "float dm_s3(float x) { x *= 255.0; return x >= 128.0 ? (x - 256.0) / 127.0 : x / 127.0; }\n"
             "vec3 dotmap(vec4 c, uint m) {\n"
             "    if (m == 1u) return vec3(dm_s1(c.r), dm_s1(c.g), dm_s1(c.b));\n"
             "    if (m == 2u) return vec3(dm_s2(c.r), dm_s2(c.g), dm_s2(c.b));\n"
             "    if (m == 3u) return vec3(dm_s3(c.r), dm_s3(c.g), dm_s3(c.b));\n"
             /* HILO_1 (xemu psh.c dotmap_hilo_1): two 16-bit values, a:r and
              * g:b, as 0..1, and 1. The HILO hemisphere forms (5-7) are rgb
              * in xemu too (marked FIXME there). */
             "    if (m == 4u) return vec3(float((uint(c.a * 255.0) << 8) | uint(c.r * 255.0)) / 65535.0,\n"
             "                             float((uint(c.g * 255.0) << 8) | uint(c.b * 255.0)) / 65535.0, 1.0);\n"
             "    return c.rgb;\n"
             "}\n");

    if (state->fog_input)
        EMIT("%s", D3D8_GLSL_FOG);
    EMIT("void main() {\n");
    EMIT("%s", D3D8_GLSL_WINCLIP);           /* the window clip, before anything */
    if (state->wbuffer & NV2A_RC_WBUFFER)
        EMIT("    gl_FragDepth = clamp(i_wz, 0.0, 1.0);\n");
    else if (state->wbuffer & NV2A_RC_WBUF_E)
        EMIT("    gl_FragDepth = i_wz > 0.0 ? clamp(pc.stip_ctl.w * (1.0 / i_wz - 1.0), 0.0, 1.0)"
             " : 1.0;\n");
    if (hdr)
        EMIT("    float hi = pc.hdr.x;\n"
             "    float hlod = 1.0;\n");   /* BO-195: how much of a draw's gain its texture's mip keeps */
    for (k = 0; k < 16; k++)
        EMIT("    vec4 x%d = vec4(0.0);\n", k);
    if (state->fog_input)
        EMIT("    x3 = vec4(pc.fog_color.rgb, saturate(nv_fog(i_fog)));\n");
    else
        EMIT("    x3 = pc.fog_color;\n");
    EMIT("    x4 = " D3D8_GLSL_D0 ";\n");      /* two-sided lighting's back colours */
    EMIT("    x5 = " D3D8_GLSL_D1 ";\n");
    for (i = 0; i < NV2A_MAX_TEXTURES; i++)
        if (nv2a_texmode_is_dot((int)state->tex_mode[i])) {
            /* Each dot stage's dot (xemu psh.c dot<n>); 0 for a stage that
             * is not one, which a three-dot stage reads all the same. */
            EMIT("    float dot1 = 0.0, dot2 = 0.0, dot3 = 0.0;\n");
            break;
        }

    /* ---- Texture stages ---- */
    for (i = 0; i < NV2A_MAX_TEXTURES; i++) {
        int m = (int)state->tex_mode[i];
        if (m == NV2A_TEXMODE_NONE) {
            /* (0, 0, 0, 1), as xemu: see NV2ATextureMode */
            EMIT("    x%d = vec4(0.0, 0.0, 0.0, 1.0);\n", 8 + i);
            continue;
        }
        if (m == NV2A_TEXMODE_CLIPPLANE) {
            /* As the MSL (xemu psh.c PS_TEXTUREMODES_CLIPPLANE): each
             * coordinate component against 0 by the stage's compare mode;
             * the register reads 0. */
            for (k = 0; k < 4; k++)
                EMIT("    if (i_t%d.%c %s 0.0) discard;\n", i, "xyzw"[k],
                     (state->clip_mode[i] >> k) & 1u ? ">=" : "<");
            continue;
        }
        if (m == NV2A_TEXMODE_PASSTHRU) {
            EMIT("    x%d = saturate(i_t%d);\n", 8 + i, i);
            continue;
        }
        if (m == NV2A_TEXMODE_BRDF) {
            /* Not implemented (NV2ATextureMode): 0, as xemu. */
            EMIT("    x%d = vec4(0.0);\n", 8 + i);
        } else if (nv2a_texmode_is_dot(m) && i > 0) {
            /* xemu psh.c: dot = this stage's coordinate . the input stage's
             * colour, mapped; DOTPRODUCT reads 0 and leaves its dot for the
             * DOT_ST after it, which samples at (that dot, its own). The
             * three-dot modes look up n = (dot1, dot2, dot3) or its
             * reflection: NV2ATextureMode. */
            int in = stage_input(state, i), dir = 0;
            EMIT("    dot%d = dot(i_t%d.xyz, dotmap(x%d, %uu));\n", i, i, 8 + in,
                 (unsigned)(state->dot_map[i] & 7u));   /* all eight; & 3 sent HILO to the signed forms */
            switch (m) {
            case NV2A_TEXMODE_DOT_ST:
                if (state->tex_mode[i - 1] == NV2A_TEXMODE_DOTPRODUCT)
                    snprintf(cs, sizeof cs, "vec2(dot%d, dot%d) * pc.tex_scale[%d].xy", i - 1, i, i);
                else
                    snprintf(cs, sizeof cs, "vec2(0.0, dot%d) * pc.tex_scale[%d].xy", i, i);
                EMIT("    x%d = texture(tex%d, %s);\n", 8 + i, i,
                     inset_coord(state, i, cs, 2, ci, sizeof ci));
                border_code(state, i, cs, 0, bc, sizeof bc);
                EMIT("%s", bc);
                break;
            case NV2A_TEXMODE_DOT_RFLCT_DIFF:
            case NV2A_TEXMODE_DOT_RFLCT_DIFF_2D: {
                /* Stage 2: the third dot from stage 3's coordinate, input
                 * and map (xemu psh.c dot2_n); an input not yet sampled
                 * (stage 2 or later) reads stage 0. */
                int in3 = stage_input(state, 3);
                if (in3 >= i)
                    in3 = 0;
                EMIT("    vec3 n%d = vec3(dot1, dot2, dot(i_t3.xyz, dotmap(x%d, %uu)));\n",
                     i, 8 + in3, (unsigned)(state->dot_map[3] & 7u));
                dir = 1;
                break;
            }
            case NV2A_TEXMODE_DOT_RFLCT_SPEC:
            case NV2A_TEXMODE_DOT_RFLCT_SPEC_2D:
                EMIT("    vec3 n%d = rc_reflect(vec3(dot1, dot2, dot3),"
                     " vec3(i_t1.w, i_t2.w, i_t3.w));\n", i);
                dir = 1;
                break;
            case NV2A_TEXMODE_DOT_RFLCT_SPEC_CONST:
            case NV2A_TEXMODE_DOT_RFLCT_SPEC_CONST_2D:
                EMIT("    vec3 n%d = rc_reflect(vec3(dot1, dot2, dot3), pc.bump_mat[3].xyz);\n", i);
                dir = 1;
                break;
            case NV2A_TEXMODE_DOT_STR_CUBE:
            case NV2A_TEXMODE_DOT_STR_CUBE_2D:
                EMIT("    vec3 n%d = vec3(dot1, dot2, dot3);\n", i);
                dir = 1;
                break;
            case NV2A_TEXMODE_DOT_STR_3D:
                EMIT("    x%d = texture(tex%d, %s, pc.tex_bias[%d]);\n", 8 + i, i,
                     inset_coord(state, i, "vec3(dot1, dot2, dot3)", 3, ci, sizeof ci), i);
                border_code(state, i, "vec3(dot1, dot2, dot3)", 1, bc, sizeof bc);
                EMIT("%s", bc);
                break;
            case NV2A_TEXMODE_DOT_STR_3D_2D:
                snprintf(cs, sizeof cs, "vec2(dot1, dot2) * pc.tex_scale[%d].xy", i);
                EMIT("    x%d = texture(tex%d, %s, pc.tex_bias[%d]);\n", 8 + i, i,
                     inset_coord(state, i, cs, 2, ci, sizeof ci), i);
                border_code(state, i, cs, 0, bc, sizeof bc);
                EMIT("%s", bc);
                break;
            case NV2A_TEXMODE_DOT_ZW:
                /* No texture, 0; the pixel's depth is the dot before over
                 * this one, in zeta units, as nv2a_dotzw_depth: zmax in
                 * pc.bump_mat[i].x, .y 1 for a fixed-point zeta (the
                 * fraction dropped); the stage's bump matrix is unused in
                 * this mode (the backends fill it so). */
                EMIT("    x%d = vec4(0.0);\n", 8 + i);
                if (i >= 2)     /* the hardware's stages 2-3 (fs_select's) */
                EMIT("    {\n"
                     "        float zm = pc.bump_mat[%d].x;\n"
                     "        float zd = dot%d == 0.0 ? zm : dot%d / dot%d;\n"
                     "        zd = zd > 0.0 ? min(zd, zm) : 0.0;\n"
                     "        if (pc.bump_mat[%d].y != 0.0 && zd < zm) zd = floor(zd);\n"
                     "        gl_FragDepth = zd / zm;\n"
                     "    }\n", i, i, i - 1, i, i);
                break;
            default:            /* DOTPRODUCT: no texture, 0 */
                EMIT("    x%d = vec4(0.0);\n", 8 + i);
                break;
            }
            if (dir && nv2a_texmode_is_cube(m)) {
                snprintf(cs, sizeof cs, "rc_cube_dir(n%d)", i);
                EMIT("    x%d = texture(tex%d, %s, pc.tex_bias[%d]);\n", 8 + i, i, cs, i);
                border_code(state, i, cs, 2, bc, sizeof bc);
                EMIT("%s", bc);
            } else if (dir) {   /* a 2D texture at the face coordinates */
                snprintf(cs, sizeof cs, "rc_cube_2d(n%d) * pc.tex_scale[%d].xy", i, i);
                EMIT("    x%d = texture(tex%d, %s, pc.tex_bias[%d]);\n", 8 + i, i,
                     inset_coord(state, i, cs, 2, ci, sizeof ci), i);
                border_code(state, i, cs, 0, bc, sizeof bc);
                EMIT("%s", bc);
            }
        } else if (m == NV2A_TEXMODE_DPNDNT_AR || m == NV2A_TEXMODE_DPNDNT_GB) {
            int in = i == 1 ? 0 : state->input_tex[i] < i ? state->input_tex[i] : i - 1;
            EMIT("    {\n");
            EMIT("    vec2 dc%d = x%d.%s * pc.tex_scale[%d].xy;\n", i, 8 + in,
                 m == NV2A_TEXMODE_DPNDNT_AR ? "ar" : "gb", i);
            snprintf(cs, sizeof cs, "dc%d", i);
            EMIT("    x%d = texture(tex%d, %s);\n", 8 + i, i, inset_coord(state, i, cs, 2, ci, sizeof ci));
            border_code(state, i, cs, 0, bc, sizeof bc);
            EMIT("%s", bc);
            EMIT("    }\n");
        } else if (state->tex_shadow[i] & 0x80) {
            /* A depth buffer read as LIN_A8R8G8B8 (tex_shadow 0x80): the
             * depth image's value as the Z24S8 dword's bytes, alpha depth
             * bits 16-23, red 8-15, green 0-7, blue the stencil (read as 0);
             * filtered per byte as the texture unit would (0x04). A depth
             * image drawn with float Z (pc.win_ctl.z bit i) holds the word in
             * e8m16, as the console's zeta memory does [verified: Depth_buffer
             * DepthFmt_z24_Cn_FZy_*_ZB goldens, the raw surface: the clear
             * M05502e reads back as the word 0x05502E00]. */
            int lin = state->tex_shadow[i] & 0x04;
            if (state->tex_shadow[i] & 0x08) {
                /* Read as LIN_Y16 (0x08), twice the depth image's width
                 * (pc.tex_scale.zw the Y16 size): texel x is half of dword
                 * x / 2, the even one the low half (depth bits 0-7 over the
                 * stencil, read as 0), the odd one the high half (depth bits
                 * 8-23); a Y16 texel is (r 1, g high byte, b low byte, a 1),
                 * as nv2a_tex_decode_texel. Filtered per byte over Y16
                 * texels as the texture unit would (0x04). */
                EMIT("    {\n");
                EMIT("        vec2 uv = i_t%d.xy;\n", i);
                EMIT("        if (i_t%d.w != 0.0 && i_t%d.w != 1.0) uv /= i_t%d.w;\n", i, i, i);
                EMIT("        vec2 ts = vec2(textureSize(tex%d, 0));\n", i);
                EMIT("        vec2 gs = pc.tex_scale[%d].zw;\n", i);
                EMIT("        vec2 tc = uv * pc.tex_scale[%d].xy * gs%s;\n", i, lin ? " - 0.5" : "");
                EMIT("        ivec2 i0 = ivec2(floor(tc));\n");
                EMIT("        vec2 f = %s;\n", lin ? "floor((tc - floor(tc)) * 256.0 + 0.015625) / 256.0" : "vec2(0.0)");
                EMIT("        x%d = vec4(0.0);\n", 8 + i);
                EMIT("        for (int k = 0; k < %d; k++) {\n", lin ? 4 : 1);
                EMIT("            ivec2 o = ivec2(k & 1, k >> 1);\n");
                EMIT("            ivec2 g = clamp(i0 + o, ivec2(0), ivec2(gs) - 1);\n");
                EMIT("            ivec2 hp = ivec2((vec2(float(g.x >> 1), float(g.y)) + 0.5) * ts"
                     " / vec2(gs.x * 0.5, gs.y));\n");
                EMIT("            float zr = texelFetch(tex%d, clamp(hp, ivec2(0), ivec2(ts) - 1), 0).r;\n", i);
                EMIT("            uint d = (pc.win_ctl.z & %uu) != 0u ? zf_enc24(zr * 1.0e30)"
                     " : uint(round(zr * 16777215.0));\n", 1u << i);
                EMIT("            uint y = (g.x & 1) != 0 ? d >> 8 : (d & 255u) << 8;\n");
                EMIT("            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);\n");
                EMIT("            x%d += vec4(255.0, float(y >> 8), float(y & 255u), 255.0)"
                     " * (w / 255.0);\n", 8 + i);
                EMIT("        }\n");
                EMIT("    }\n");
            } else {
                EMIT("    {\n");
                EMIT("        vec2 uv = i_t%d.xy;\n", i);
                EMIT("        if (i_t%d.w != 0.0 && i_t%d.w != 1.0) uv /= i_t%d.w;\n", i, i, i);
                EMIT("        vec2 ts = vec2(textureSize(tex%d, 0));\n", i);
                EMIT("        vec2 tc = uv * pc.tex_scale[%d].xy * ts%s;\n", i, lin ? " - 0.5" : "");
                EMIT("        ivec2 i0 = ivec2(floor(tc));\n");
                EMIT("        vec2 f = %s;\n", lin ? "floor((tc - floor(tc)) * 256.0 + 0.015625) / 256.0" : "vec2(0.0)");
                EMIT("        x%d = vec4(0.0);\n", 8 + i);
                EMIT("        for (int k = 0; k < %d; k++) {\n", lin ? 4 : 1);
                EMIT("            ivec2 o = ivec2(k & 1, k >> 1);\n");
                EMIT("            float zr = texelFetch(tex%d, clamp(i0 + o, ivec2(0), ivec2(ts) - 1), 0).r;\n", i);
                EMIT("            uint d = (pc.win_ctl.z & %uu) != 0u ? zf_enc24(zr * 1.0e30)"
                     " : uint(round(zr * 16777215.0));\n", 1u << i);
                EMIT("            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);\n");
                EMIT("            x%d += vec4(float((d >> 8) & 255u), float(d & 255u), 0.0, float(d >> 16))"
                     " * (w / 255.0);\n", 8 + i);
                EMIT("        }\n");
                EMIT("    }\n");
            }
        } else if (state->tex_shadow[i]) {
            static const char *const op[8] = { "", "<", "==", "<=", ">", "!=", ">=", "" };
            int sh = state->tex_shadow[i], kind = sh & 3, func = (sh >> 2) & 7;
            if (func == 0 || func == 7) {
                EMIT("    x%d = vec4(%s);\n", 8 + i, func ? "1.0" : "0.0");
            } else {
                EMIT("    {\n");
                EMIT("        vec4 pt = i_t%d;\n", i);
                EMIT("        float q = pt.w != 0.0 ? pt.w : 1.0;\n");
                EMIT("        vec2 ts = vec2(textureSize(tex%d, 0));\n", i);
                /* An own border (NV2A_RC_TEX_INSET): 4 texels in, as inset_coord. */
                if (state->tex_signed[i] & NV2A_RC_TEX_INSET)
                    EMIT("        vec2 tc = pt.xy / q * pc.tex_scale[%d].xy * ts - 0.5"
                         " + pc.tex_scale[%d].zw * ts;\n", i, i);
                else
                    EMIT("        vec2 tc = pt.xy / q * pc.tex_scale[%d].xy * ts - 0.5;\n", i);
                EMIT("        ivec2 i0 = ivec2(floor(tc));\n");
                EMIT("        vec2 f = floor((tc - floor(tc)) * 256.0 + 0.015625) / 256.0;\n");
                /* pc.win_ctl.z bit i: the depth image was drawn with float
                 * Z; bit 4 + i: the texture is a float depth format, its
                 * words read as e8m16 / e4m12 and compared in depth units
                 * (nv2a_tex_depth_float) [guess: the hardware's float
                 * compare; xemu compares FLOAT Y16 against 511.9375 too]. */
                const char *zmaxf = kind == 2 ? "1.0e30" : "511.9375";
                const char *zmaxi = kind == 2 ? "16777215.0" : "65535.0";
                const char *enc = kind == 2 ? "zf_enc24" : "zf_enc16";
                const char *dec = kind == 2 ? "zf_dec24" : "zf_dec16";
                const unsigned zbit = 1u << i, tbit = 16u << i;
                if (sh & 0x20)
                    EMIT("        float ref = clamp(pt.z / q, 0.0, (pc.win_ctl.z & %uu) != 0u ? %s : %s);\n",
                         tbit, zmaxf, zmaxi);
                else
                    EMIT("        float ref = 0.0;\n");
                EMIT("        float lit = 0.0;\n");
                EMIT("        for (int k = 0; k < 4; k++) {\n");
                EMIT("            ivec2 o = ivec2(k & 1, k >> 1);\n");
                EMIT("            vec4 c = texelFetch(tex%d, clamp(i0 + o, ivec2(0), ivec2(ts) - 1), 0);\n", i);
                if (sh & 0x40) {
                    EMIT("            float d = c.r * %s;\n", zmaxi);
                    EMIT("            if ((pc.win_ctl.z & %uu) != 0u) {\n", zbit | tbit);
                    EMIT("                uint zw = (pc.win_ctl.z & %uu) != 0u ? %s(c.r * %s) : uint(round(d));\n",
                         zbit, enc, zmaxf);
                    EMIT("                d = (pc.win_ctl.z & %uu) != 0u ? %s(zw) : float(zw);\n",
                         tbit, dec);
                    EMIT("            }\n");
                } else {
                    if (kind == 2)
                        EMIT("            float d = round(c.r * 255.0) * 65536.0 + round(c.g * 255.0) * 256.0"
                             " + round(c.b * 255.0);\n");
                    else
                        EMIT("            float d = round(c.r * 255.0) * 256.0 + round(c.g * 255.0);\n");
                    EMIT("            if ((pc.win_ctl.z & %uu) != 0u) d = %s(uint(d));\n", tbit, dec);
                }
                EMIT("            float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);\n");
                EMIT("            lit += (d %s ref ? 1.0 : 0.0) * w;\n", op[func]);
                EMIT("        }\n");
                EMIT("        x%d = vec4(lit);\n", 8 + i);
                EMIT("    }\n");
            }
        } else if (m == NV2A_TEXMODE_3D) {
            /* PROJECT3D: (s, t, r) / q into the volume [verified: xemu
             * glsl/psh.c, textureProj(texSamp, pT.xyzw)]; q 0 or 1 left as
             * the 2D stages leave it. */
            EMIT("    {\n");
            EMIT("        vec3 uvw = i_t%d.xyz;\n", i);
            EMIT("        if (i_t%d.w != 0.0 && i_t%d.w != 1.0) uvw /= i_t%d.w;\n", i, i, i);
            EMIT("        x%d = texture(tex%d, %s, pc.tex_bias[%d]);\n", 8 + i, i,
                 inset_coord(state, i, "uvw", 3, ci, sizeof ci), i);
            border_code(state, i, "uvw", 1, bc, sizeof bc);
            EMIT("%s", bc);
            EMIT("    }\n");
        } else if (m == NV2A_TEXMODE_CUBEMAP) {
            int zf = state->tex_signed[i];
            snprintf(cs, sizeof cs, "rc_cube_dir(i_t%d.xyz)", i);
            /* The zero direction: face +X at s = t = 0, at the last level
             * for a mip MIN filter, texel (0, 0) for a box, a quarter of each
             * corner texel for a tent (NV2A_RC_TEX_MIN_LIN; WRAP_REPEAT's
             * neighbours [guess for the other wrap modes]). Fetched at texel
             * centres: +X's (x, y) is the direction (1, 1 - 2t, 1 - 2s). */
            EMIT("    if (i_t%d.xyz == vec3(0.0)) {\n", i);
            if (zf & NV2A_RC_TEX_MIN_MIP)
                EMIT("        int zl = textureQueryLevels(tex%d) - 1;\n", i);
            else
                EMIT("        int zl = 0;\n");
            EMIT("        float zn = float(textureSize(tex%d, zl).x);\n", i);
            EMIT("        x%d = vec4(0.0);\n", 8 + i);
            EMIT("        for (int k = 0; k < %d; k++) {\n", (zf & NV2A_RC_TEX_MIN_LIN) ? 4 : 1);
            EMIT("            vec2 zt = (vec2(float(k & 1), float(k >> 1)) * (zn - 1.0) + 0.5) / zn;\n");
            EMIT("            x%d += textureLod(tex%d, vec3(1.0, 1.0 - 2.0 * zt.y, 1.0 - 2.0 * zt.x),"
                 " float(zl));\n", 8 + i, i);
            EMIT("        }\n");
            EMIT("        x%d *= %s;\n", 8 + i, (zf & NV2A_RC_TEX_MIN_LIN) ? "0.25" : "1.0");
            EMIT("    } else\n");
            EMIT("    x%d = texture(tex%d, %s, pc.tex_bias[%d]);\n", 8 + i, i, cs, i);
            border_code(state, i, cs, 2, bc, sizeof bc);
            EMIT("%s", bc);
        } else if ((m == NV2A_TEXMODE_BUMPENVMAP || m == NV2A_TEXMODE_BUMPENVMAP_LUM)
                   && i > 0) {
            /* As d3d8_combiners_msl.c (xemu psh.c PS_TEXTUREMODES_BUMPENVMAP):
             * the previous stage's (b, g) as signed, turned by this stage's
             * bump matrix and added to its coordinate; _LUM scales the texel
             * by scale * l + offset. */
            int p = i == 1 ? 0 : state->input_tex[i] < i ? state->input_tex[i] : i - 1;
            int sg = state->tex_signed[p];
            EMIT("    {\n");
            if ((sg & 3u) == 3u)
                EMIT("        vec2 dsdt = vec2(x%d.b, x%d.g);\n", 8 + p, 8 + p);
            else
                EMIT("        vec2 dsdt = vec2(rc_sign8(x%d.b), rc_sign8(x%d.g));\n",
                     8 + p, 8 + p);
            EMIT("        vec4 bm = pc.bump_mat[%d];\n", i);
            EMIT("        dsdt = vec2(bm.x * dsdt.x + bm.z * dsdt.y,"
                 " bm.y * dsdt.x + bm.w * dsdt.y);\n");
            snprintf(cs, sizeof cs, "(i_t%d.xy + dsdt) * pc.tex_scale[%d].xy", i, i);
            EMIT("        x%d = texture(tex%d, %s, pc.tex_bias[%d]);\n", 8 + i, i,
                 inset_coord(state, i, cs, 2, ci, sizeof ci), i);
            border_code(state, i, cs, 0, bc, sizeof bc);
            EMIT("%s", bc);
            if (m == NV2A_TEXMODE_BUMPENVMAP_LUM) {
                if (sg & 4u)
                    EMIT("        float l = x%d.r >= 0.0 ? x%d.r * 0.5 : 1.0 + x%d.r * 0.5;\n",
                         8 + p, 8 + p, 8 + p);
                else
                    EMIT("        float l = x%d.r;\n", 8 + p);
                EMIT("        x%d *= pc.bump_lum[%d].x * l + pc.bump_lum[%d].y;\n", 8 + i, i, i);
            }
            EMIT("    }\n");
        } else {
            EMIT("    {\n");
            EMIT("        vec2 uv = i_t%d.xy;\n", i);
            if (m == NV2A_TEXMODE_2D)
                /* As the MSL: only true 2D stages divide by q. */
                EMIT("        if (pc.tex_mode[%d] == 1u && i_t%d.w != 0.0 && i_t%d.w != 1.0)"
                     " uv /= i_t%d.w;\n", i, i, i, i);
            else if (m == NV2A_TEXMODE_CUBE_2D)
                EMIT("        uv = rc_cube_2d(i_t%d.xyz);\n", i);
            snprintf(cs, sizeof cs, "uv * pc.tex_scale[%d].xy", i);
            EMIT("        x%d = texture(tex%d, %s, pc.tex_bias[%d]);\n", 8 + i, i,
                 inset_coord(state, i, cs, 2, ci, sizeof ci), i);
            border_code(state, i, cs, 0, bc, sizeof bc);
            EMIT("%s", bc);
            if (hdr && i == 0 && m == NV2A_TEXMODE_2D)
                /* BO-195 P3: pc.hdr.w is the span in mip levels over which a gained draw's
                 * gain fades out (0: no fade); the unclamped LOD, the texture may have one level */
                EMIT("        if (pc.hdr.w > 0.0)\n"
                     "            hlod = clamp(1.0 - max(textureQueryLod(tex0, uv * pc.tex_scale[0].xy).y, 0.0)"
                     " / pc.hdr.w, 0.0, 1.0);\n");
            EMIT("    }\n");
        }
        if (state->tex_signed[i]) {
            /* Signed channels (stored + 128, d3d8_combiners_parse.h): the
             * filtered byte back to two's complement, * 2/255, as the MSL. */
            static const char ch[4] = { 'b', 'g', 'r', 'a' };
            for (k = 0; k < 4; k++)
                if (state->tex_signed[i] & (1u << k))
                    EMIT("    x%d.%c = max((x%d.%c * 255.0 - 128.0) / 127.5, -1.0);\n",
                         8 + i, ch[k], 8 + i, ch[k]);
        }
        if (state->alpha_kill & (1u << i))
            EMIT("    if (x%d.a == 0.0) discard;\n", 8 + i);
        EMIT("    if (pc.alpha_only[%d] != 0u) x%d.rgb = vec3(1.0);\n", i, 8 + i);
    }
    EMIT("    x12.a = x8.a;\n");

    /* ---- General combiner stages ---- */
    for (s = 0; s < state->num_stages; s++) {
        const NV2ACombinerStage *st = &state->stages[s];
        const NV2ACombinerOutput *ro = &st->rgb_output, *ao = &st->alpha_output;

        EMIT("    {   /* stage %d */\n", s);
        EMIT("        x1 = pc.c0[%d]; x2 = pc.c1[%d];\n",
             state->uniq_c0 ? s : 0, state->uniq_c1 ? s : 0);
        if (ro->mux_sum || ao->mux_sum) {
            if (state->mux_msb)
                EMIT("        bool sel = x12.a >= 0.5;\n");
            else
                EMIT("        bool sel = ((uint(saturate(x12.a) * 255.0 + 0.5)) & 1u) != 0u;\n");
        }
        for (k = 0; k < 4; k++) {
            input_src(&st->rgb_input[k], 0, src, sizeof src);
            EMIT("        vec3 %s = rc_map3(%s, %d);\n",
                 in_name[k], src, (int)st->rgb_input[k].mapping);
        }
        for (k = 0; k < 4; k++) {
            input_src(&st->alpha_input[k], 1, src, sizeof src);
            EMIT("        float a%s = rc_map(%s, %d);\n",
                 in_name[k], src, (int)st->alpha_input[k].mapping);
        }
        EMIT("        vec3 ab = %s;\n", ro->ab_dot ? "vec3(dot(A, B))" : "A * B");
        EMIT("        vec3 cd = %s;\n", ro->cd_dot ? "vec3(dot(C, D))" : "C * D");
        EMIT("        vec3 sum = %s;\n", ro->mux_sum ? "sel ? cd : ab" : "ab + cd");
        EMIT("        ab = rc_op3(ab, %d%s); cd = rc_op3(cd, %d%s); sum = rc_op3(sum, %d%s);\n",
             (int)ro->output_map, OPHI, (int)ro->output_map, OPHI, (int)ro->output_map, OPHI);
        EMIT("        float aab = aA * aB, acd = aC * aD;\n");
        EMIT("        float asum = %s;\n", ao->mux_sum ? "sel ? acd : aab" : "aab + acd");
        if (ro->ab_dst)  EMIT("        x%d.rgb = ab;\n",  (int)ro->ab_dst);
        if (ro->cd_dst)  EMIT("        x%d.rgb = cd;\n",  (int)ro->cd_dst);
        if (ro->sum_dst) EMIT("        x%d.rgb = sum;\n", (int)ro->sum_dst);
        if (ao->ab_dst)  EMIT("        x%d.a = rc_op(aab, %d%s);\n",  (int)ao->ab_dst,  (int)ao->output_map, OPHA);
        if (ao->cd_dst)  EMIT("        x%d.a = rc_op(acd, %d%s);\n",  (int)ao->cd_dst,  (int)ao->output_map, OPHA);
        if (ao->sum_dst) EMIT("        x%d.a = rc_op(asum, %d%s);\n", (int)ao->sum_dst, (int)ao->output_map, OPHA);
        if (ro->ab_blue_to_alpha && ro->ab_dst)
            EMIT(hdr ? "        x%d.a = min(ab.b, 1.0);\n" : "        x%d.a = ab.b;\n", (int)ro->ab_dst);
        if (ro->cd_blue_to_alpha && ro->cd_dst)
            EMIT(hdr ? "        x%d.a = min(cd.b, 1.0);\n" : "        x%d.a = cd.b;\n", (int)ro->cd_dst);
        EMIT("    }\n");
    }

    /* ---- Final combiner ---- */
    EMIT("    vec4 res;\n");
    EMIT("    {   /* final combiner */\n");
    EMIT("        x1 = pc.fc0; x2 = pc.fc1;\n");
    {
        /* E and F first, then the special registers, then A..D and G,
         * which can read them. */
        static const char *const fname[7] = { "A", "B", "C", "D", "E", "F", "G" };
        static const int order[7] = { 4, 5, -1, 0, 1, 2, 3 };
        for (i = 0; i < 7; i++) {
            const NV2ACombinerInput *in;
            k = order[i];
            if (k < 0) {
                /* COMPLEMENT_V1 0x40, COMPLEMENT_R0 0x20 (xemu psh_regs.h). */
                if (!hdr) {
                EMIT("        vec3 fv1 = %ssaturate(x5.rgb);\n",
                     (state->final_flags & 0x40) ? "1.0 - " : "");
                EMIT("        vec3 fr0 = %ssaturate(x12.rgb);\n",
                     (state->final_flags & 0x20) ? "1.0 - " : "");
                EMIT("        x14 = vec4(%s(fv1 + fr0), 0.0);\n",
                     (state->final_flags & 0x80) ? "saturate" : "");
                } else {
                EMIT("        vec3 fv1 = %s;\n", (state->final_flags & 0x40)
                     ? "1.0 - saturate(x5.rgb)" : "clamp(x5.rgb, 0.0, hi)");
                EMIT("        vec3 fr0 = %s;\n", (state->final_flags & 0x20)
                     ? "1.0 - saturate(x12.rgb)" : "clamp(x12.rgb, 0.0, hi)");
                EMIT("        x14 = vec4(%s, 0.0);\n", (state->final_flags & 0x80)
                     ? "clamp(fv1 + fr0, 0.0, hi)" : "(fv1 + fr0)");
                }
                EMIT("        x15 = vec4(E * F, 0.0);\n");
                continue;
            }
            in = &state->final_input[k];
            input_src(in, 0, src, sizeof src);
            if (!hdr || ((int)in->mapping & 1))
                EMIT("        vec3 %s = %ssaturate(%s);\n", fname[k],
                     ((int)in->mapping & 1) ? "1.0 - " : "", src);
            else
                EMIT("        vec3 %s = clamp(%s, 0.0, hi);\n", fname[k], src);
        }
        input_src(&state->final_input[6], 1, src, sizeof src);
        EMIT("        float G = %ssaturate(%s);\n",
             ((int)state->final_input[6].mapping & 1) ? "1.0 - " : "", src);
    }
    if (!hdr)
        EMIT("        res = vec4(saturate(A * B + (1.0 - A) * C + D), G);\n");
    else
        EMIT("        res = vec4(clamp(A * B + (1.0 - saturate(A)) * C + D, 0.0, hi), G);\n");
    EMIT("    }\n");
    /* ---- CONTROL0's colour-space conversion: after the final combiner (fog
     * included), before the alpha test; alpha untouched (D3D8_GLSL_CSC) ---- */
    EMIT("    res.rgb = nv_csc(res.rgb);\n");

    /* ---- Alpha test: D3DCMP numbering on 8-bit values ---- */
    EMIT("    if (pc.atest.z != 0u) {\n"
         "        float ref = uintBitsToFloat(pc.atest.x);\n"
         "        uint a = uint(saturate(res.a) * 255.0 + 0.5), r = uint(ref * 255.0 + 0.5);\n"
         "        bool ok = true;\n"
         "        uint f = pc.atest.y;\n"
         "        if      (f == 1u) ok = false;\n"
         "        else if (f == 2u) ok = a <  r;\n"
         "        else if (f == 3u) ok = a == r;\n"
         "        else if (f == 4u) ok = a <= r;\n"
         "        else if (f == 5u) ok = a >  r;\n"
         "        else if (f == 6u) ok = a != r;\n"
         "        else if (f == 7u) ok = a >= r;\n"
         "        if (!ok) discard;\n"
         "    }\n");
    if (hdr)    /* BO-110: the draw's factor (the HUD's white over paper white for UI draws) */
        EMIT(/* a gained draw's gain fades with the mip (BO-195 P3) */
             "    float hgy = pc.hdr.w > 0.0 ? 1.0 + (pc.hdr.y - 1.0) * hlod : pc.hdr.y;\n"
             "    float hgz = pc.hdr.w > 0.0 ? 1.0 + (pc.hdr.z - 1.0) * hlod : pc.hdr.z;\n"
             "    res.rgb *= hgy;\n"
             /* a light texture's highlight-only gain (nv2a_texrep_register_hdr_gain) */
             "    if (hgz != 1.0) {\n"
             "        float hs = smoothstep(0.6, 1.0, max(res.r, max(res.g, res.b)));\n"
             "        res.rgb *= 1.0 + (hgz - 1.0) * hs * hs;\n"
             "    }\n");
    if (state->debug_show > 4) {
        /* vk_fs_show=lod<n>: the mip level the stage samples, /10 in red;
         * green the level the derivatives alone give. */
        int n = state->debug_show - 5;
        EMIT("    {   /* vk_fs_show lod */\n");
        EMIT("        vec2 uv = i_t%d.xy;\n", n);
        EMIT("        if (pc.tex_mode[%d] == 1u && i_t%d.w != 0.0 && i_t%d.w != 1.0) uv /= i_t%d.w;\n",
             n, n, n, n);
        EMIT("        vec2 q = textureQueryLod(tex%d, uv * pc.tex_scale[%d].xy);\n", n, n);
        EMIT("        res = vec4(q.x / 10.0, q.y / 10.0, 0.0, 1.0);\n");
        EMIT("    }\n");
    } else if (state->debug_show) {
        int n = state->debug_show - 1;
        EMIT("    {   /* vk_fs_show */\n");
        EMIT("        vec2 uv = i_t%d.xy;\n", n);
        EMIT("        if (pc.tex_mode[%d] == 1u && i_t%d.w != 0.0 && i_t%d.w != 1.0) uv /= i_t%d.w;\n",
             n, n, n, n);
        EMIT("        uv *= pc.tex_scale[%d].xy;\n", n);
        EMIT("        res = vec4(clamp(uv, 0.0, 1.0), any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv,"
             " vec2(1.0))) ? 1.0 : 0.0, 1.0);\n");
        EMIT("    }\n");
    }
    EMIT("    o_color = res;\n");
    EMIT("}\n");
    return off;
}

#undef EMIT

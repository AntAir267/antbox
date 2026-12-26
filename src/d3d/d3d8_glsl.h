/**
 * GLSL (Vulkan) emitters for NV2A vertex programs (d3d8_vsh_glsl.c) and
 * register combiners (d3d8_combiners_glsl.c): the Vulkan counterparts of
 * d3d8_msl.h, statement for statement. The same parsed state goes in
 * (d3d8_vsh_parse.h, d3d8_combiners_parse.h) and GLSL 4.50 text for
 * Vulkan comes out. They build strings only and use no graphics API, so they
 * build and can be tested on every host. The Vulkan backend
 * (nv2a_pb_vulkan.c) compiles the text to SPIR-V at runtime with glslang, as
 * xemu's Vulkan renderer does (hw/xbox/nv2a/pgraph/vk/glsl.c).
 *
 * The interface between the stages is D3D8_GLSL_VS_OUT / D3D8_GLSL_FS_IN:
 * locations 0..6 carry d0, d1, t0..t3 and the fog factor, 7 the W depth, 8
 * and 9 the back colours oB0/oB1 (D3D8_GLSL_D0), 10 a point's centre and
 * side (D3D8_GLSL_POINT_VS), so a vertex shader and a fragment shader from
 * different modules link.
 *
 * Resource layout (one pipeline layout for every draw):
 *   set 0 binding 0  uniform VsC      { vec4 c[192]; }        vertex program
 *   set 0 binding 1  uniform VpConsts                         nv2a_vp_consts
 *   set 0 binding 2  uniform PsConsts                         D3D8_GLSL_PSCONSTS
 *   set 1 binding k  uniform sampler2D texk (k = 0..3)
 * All three blocks are std140 and declare vec4/uvec4 only, so their layout
 * is the C structs' by construction (the backend _Static_asserts the sizes).
 */

#ifndef XBOXRECOMP_D3D8_GLSL_H
#define XBOXRECOMP_D3D8_GLSL_H

#include "d3d8_vsh_parse.h"
#include "d3d8_combiners_parse.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The vertex-to-fragment interface, as GLSL source. o_wz is the vertex's
 * depth in [0, 1] without the divide: the W-buffer's (w over the clip
 * range) when CONTROL0 asks for it. Interpolated perspective-correct, it is
 * the pixel's own w; the rasteriser's depth is that of the corners,
 * interpolated linearly across the screen, which runs deeper inside a big
 * triangle (the arithmetic mean of the corners' w, not the harmonic), so
 * a W-buffered fragment shader writes i_wz (NV2ACombinerState.wbuffer). */
#define D3D8_GLSL_VS_OUT_VARS \
    "layout(location = 0) out vec4 o_d0;\n" \
    "layout(location = 1) out vec4 o_d1;\n" \
    "layout(location = 2) out vec4 o_t0;\n" \
    "layout(location = 3) out vec4 o_t1;\n" \
    "layout(location = 4) out vec4 o_t2;\n" \
    "layout(location = 5) out vec4 o_t3;\n" \
    "layout(location = 6) out float o_fog;\n" \
    "layout(location = 7) out float o_wz;\n" \
    "layout(location = 8) out vec4 o_b0;\n" \
    "layout(location = 9) out vec4 o_b1;\n" \
    "layout(location = 10) flat out vec4 o_pc;\n"
#define D3D8_GLSL_VS_OUT \
    D3D8_GLSL_VS_OUT_VARS \
    "out gl_PerVertex { vec4 gl_Position; float gl_PointSize; };\n"
/* The same with two clip distances (D3D8_GLSL_CLIP_RANGE, BO-332), and two
 * cull distances (D3D8_GLSL_CULL_RANGE). */
#define D3D8_GLSL_VS_OUT_CLIP \
    D3D8_GLSL_VS_OUT_VARS \
    "out gl_PerVertex { vec4 gl_Position; float gl_PointSize; float gl_ClipDistance[2]; };\n"
#define D3D8_GLSL_VS_OUT_CLIP_CULL \
    D3D8_GLSL_VS_OUT_VARS \
    "out gl_PerVertex { vec4 gl_Position; float gl_PointSize; float gl_ClipDistance[2];" \
    " float gl_CullDistance[2]; };\n"

#define D3D8_GLSL_FS_IN_QT(q, t) \
    "layout(location = 0) " q "in vec4 i_d0;\n" \
    "layout(location = 1) " q "in vec4 i_d1;\n" \
    "layout(location = 2) " t "in vec4 i_t0;\n" \
    "layout(location = 3) " t "in vec4 i_t1;\n" \
    "layout(location = 4) " t "in vec4 i_t2;\n" \
    "layout(location = 5) " t "in vec4 i_t3;\n" \
    "layout(location = 6) " t "in float i_fog;\n" \
    "layout(location = 7) in float i_wz;\n" \
    "layout(location = 8) " q "in vec4 i_b0;\n" \
    "layout(location = 9) " q "in vec4 i_b1;\n" \
    "layout(location = 10) flat in vec4 i_pc;\n"
#define D3D8_GLSL_FS_IN_Q(q) D3D8_GLSL_FS_IN_QT(q, "")
#define D3D8_GLSL_FS_IN D3D8_GLSL_FS_IN_Q("")
/** SET_CONTROL0 TEXTURE_PERSPECTIVE_ENABLE clear (nv2a_tex_perspective):
 * everything but i_wz interpolated in screen space, `noperspective`; the
 * colours `flat` instead under SET_SHADE_MODE FLAT. As FLAT, only the
 * fragment stage says it. */
#define D3D8_GLSL_FS_IN_AFFINE D3D8_GLSL_FS_IN_QT("noperspective ", "noperspective ")
#define D3D8_GLSL_FS_IN_AFFINE_FLAT D3D8_GLSL_FS_IN_QT("flat ", "noperspective ")
/** The same with the colours flat (SET_SHADE_MODE FLAT): the provoking
 * vertex's, which the backend puts first in each primitive
 * (nv2a_prim_to_list_pv), Vulkan's default convention. Only the fragment
 * stage says it: Vulkan's interface matching does not require the
 * interpolation decorations to match (nv2a_backend_smoke flat, RADV). Which
 * inputs: the colours only [verified: xemu glsl/common.c, vtxD0/D1/B0/B1
 * flat when not smooth; fog and texture coordinates stay smooth]. */
#define D3D8_GLSL_FS_IN_FLAT D3D8_GLSL_FS_IN_Q("flat ")

/** The fragment constants: struct nv2a_ps_consts (nv2a_backend_common.h) in
 * vec4/uvec4 only, then tex_bias (stage k's mip LOD bias, the bias argument
 * of texture()), as D3D8_MSL_PSCONSTS. atest is (alpha_ref as float bits,
 * alpha_func, alpha_test_enable, fog_enable); bump_mat[k] is stage k's
 * SET_TEXTURE_SET_BUMP_ENV_MAT (00 01 10 11), bump_lum[k] its luminance
 * scale and offset, as D3D8_MSL_PSCONSTS. */
#define D3D8_GLSL_PSCONSTS \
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

/** SET_CONTROL0's colour-space conversion (nv2a_csc_mode, nv2a_csc_apply8
 * in nv2a_backend_common.h: the same integer sums), on the pixel the final
 * combiner made, before the alpha test: pc.sprite.w the mode, 0 none, 1
 * studio swing, 2 full range. A uniform branch, so one shader serves all
 * three. GLSL's >> of a negative int would sign-extend; a negative sum is
 * clamped to 0 first anyway. */
#define D3D8_GLSL_CSC \
    "vec3 nv_csc(vec3 c) {\n" \
    "    if (pc.sprite.w == 0u) return c;\n" \
    "    ivec3 q = ivec3(clamp(c, 0.0, 1.0) * 255.0 + 0.5);\n" \
    "    int cb = q.g - 128, cr = q.b - 128;\n" \
    "    ivec3 v;\n" \
    "    if (pc.sprite.w == 1u) {\n" \
    "        int l = 298 * (q.r - 16);\n" \
    "        v = ivec3(l - 3 * cb + 408 * cr - 176, l - 96 * cb - 205 * cr + 208, l + 516 * cb + cr - 226);\n" \
    "    } else {\n" \
    "        int l = q.r << 8;\n" \
    "        v = ivec3(l - cb + 358 * cr, l - 88 * cb - 182 * cr + 188, l + 455 * cb + cr);\n" \
    "    }\n" \
    "    return vec3(clamp(v, ivec3(0), ivec3(255 * 256)) >> 8) / 255.0;\n" \
    "}\n"

/** The fog factor of the fog distance a vertex program wrote (o_fog),
 * interpolated: the hardware evaluates the fog function per pixel, as the
 * CPU rasteriser's nv2a_fog_factor (nv2a_backend_common.h) [verified: the
 * hw_goldens Fog and Fog_vsh EXP/EXP2 scenes]. pc.fog_fn.xy is
 * SET_FOG_PARAMS' bias and multiplier; pc.fog_fctl is (on, func 0 linear 1
 * exp 2 exp2, _ABS, an infinite or NaN distance's factor 1 rather than 0).
 * The function is nv2a_fog_factor's: the EXP forms with the bias inside
 * the exponent. A distance of 2^120 or more is infinite (the vertex stage
 * sends an infinite one as 2^126, d3d8_vsh_glsl.c). Off (a pass-through
 * draw, fog disabled or its mode unset),
 * i_fog is the factor already. */
#define D3D8_GLSL_FOG \
    "float nv_fog(float d) {\n" \
    "    if (pc.fog_fctl.x == 0u) return d;\n" \
    "    uint db = floatBitsToUint(d);\n" \
    "    if ((db & 0x7FFFFFFFu) >= 0x7B800000u && (db & 0x7FFFFFFFu) <= 0x7F800000u)\n" \
    "        d = uintBitsToFloat((db & 0x80000000u) | 0x7F800000u);\n" \
    "    if (pc.fog_fctl.y != 0u && pc.fog_fn.y == 0.0\n" \
    "            && (floatBitsToUint(d) & 0x7FFFFFFFu) == 0x7F800000u) d = 0.0;\n" \
    "    float f;\n" \
    "    if (pc.fog_fctl.y == 0u) {\n" \
    "        if (pc.fog_fctl.z != 0u) d = abs(d);\n" \
    "        f = pc.fog_fn.x + d * pc.fog_fn.y - 1.0;\n" \
    "    } else {\n" \
    "        float x = pc.fog_fn.x - 1.5 + d * pc.fog_fn.y;\n" \
    "        if (pc.fog_fctl.y == 2u) f = exp2(-32.0 * x * x);\n" \
    "        else f = exp2(pc.fog_fctl.z != 0u ? -16.0 * abs(x) : 16.0 * x);\n" \
    "    }\n" \
    "    if ((floatBitsToUint(d) & 0x7FFFFFFFu) >= 0x7F800000u\n" \
    "            || (floatBitsToUint(f) & 0x7FFFFFFFu) > 0x7F800000u)\n" \
    "        f = pc.fog_fctl.w != 0u ? 1.0 : 0.0;\n" \
    "    return f;\n" \
    "}\n"

/** Polygon stipple, in D3D8_GLSL_WINCLIP after the window clip: pc.stip is
 * the 32 SET_STIPPLE_PATERN words, pc.stip_ctl.x 1 when the pattern applies
 * (enabled and the draw is of triangles: points and lines are not
 * stippled, Stipple_tests goldens) and .yz the guest pixels a host pixel is
 * (gw / hw, gh / hh), so the pattern keeps the guest's pixel grid at any
 * render scale (nv2a_stipple_host). The test is the CPU rasteriser's
 * nv2a_stipple_pass (nv2a_backend_common.h): row y reads word
 * 31 - (y mod 32), its bytes in memory order cover 8 pixels each, most
 * significant bit first [verified there against the nxdk_pgraph_tests
 * Stipple_tests goldens]. A uniform branch, as the window clip. */
#define D3D8_GLSL_STIPPLE \
    "    if (pc.stip_ctl.x != 0.0) {\n" \
    "        uvec2 sp = uvec2(gl_FragCoord.xy * pc.stip_ctl.yz) & 31u;\n" \
    "        uint sr = 31u - sp.y;\n" \
    "        uint sw = pc.stip[sr >> 2u][sr & 3u];\n" \
    "        if (((sw >> ((sp.x & ~7u) | (7u - (sp.x & 7u)))) & 1u) == 0u) discard;\n" \
    "    }\n"

/** Points as the hardware covers them (the CPU rasteriser's rprim_covers):
 * the square [p - s/2, p + s/2) on both axes, a pixel centre on the far
 * edge drawn too unless the side is a power of two [verified: hw goldens
 * Point_size]. A host point is half-open with sizes in steps of
 * pointSizeGranularity, so the vertex stage draws it a guest pixel larger
 * on every side (D3D8_GLSL_POINT_VS) and the fragment stage keeps the
 * rule's pixels: pc.sprite.z bit 0 on for a point list, bits 4-7 and 8-11
 * the surface's anti-aliasing factors (nv2a_aa_factor: the centre is in 1x
 * pixels, the rule in stored ones, as the CPU's); i_pc is (centre x, y,
 * side, 1 when the far edge is in); pc.stip_ctl.yz stored pixels a host
 * pixel. Exact at 1x: every value is a multiple of 1/32. */
#define D3D8_GLSL_POINT_RULE \
    "    if ((pc.sprite.z & 1u) != 0u) {\n" \
    "        vec2 pa = vec2(float((pc.sprite.z >> 4u) & 15u), float((pc.sprite.z >> 8u) & 15u));\n" \
    "        vec2 po = gl_FragCoord.xy * pc.stip_ctl.yz - i_pc.xy * pa;\n" \
    "        float ph = i_pc.z * 0.5;\n" \
    "        if (any(lessThan(po, vec2(-ph))) || (i_pc.w != 0.0 ? any(greaterThan(po, vec2(ph)))\n" \
    "                                                         : any(greaterThanEqual(po, vec2(ph)))))\n" \
    "            discard;\n" \
    "    }\n"
/** The point sprite's coordinate under D3D8_GLSL_POINT_RULE: gl_PointCoord's
 * (0 at the left and top edges) of the hardware's square, not the larger
 * host point's. */
#define D3D8_GLSL_POINT_COORD \
    "((gl_FragCoord.xy * pc.stip_ctl.yz - i_pc.xy * vec2(float((pc.sprite.z >> 4u) & 15u), " \
    "float((pc.sprite.z >> 8u) & 15u))) / i_pc.z + 0.5)"
/** The vertex stage's half: o_pc from the snapped position P (1x pixels)
 * and the size PS (guest pixels), the side at least 1 and to 1/16 pixel
 * (the CPU's fix16); the host point that side plus two, at the render
 * scale (vp.pt.z), when the draw asks for the rule (pt_ctl.y bit 1),
 * else as before. */
#define D3D8_GLSL_POINT_VS(P, PS) \
    "    {\n" \
    "        float pr = roundEven(max(" PS ", 1.0) * 16.0) / 16.0;\n" \
    "        uint pl = uint(pr * 16.0);\n" \
    "        o_pc = vec4(" P ", pr, (pl & (pl - 1u)) != 0u ? 1.0 : 0.0);\n" \
    "        gl_PointSize = (vp.pt_ctl.y & 2u) != 0u ? (pr + 2.0) * vp.pt.z\n" \
    "                                               : max(" PS " * vp.pt.z, 1.0);\n" \
    "    }\n"

/** The window clip, the first statement of a draw's fragment shader (the
 * combiners' and fs_basic): pc.win[0..win_ctl.y) are the windows in host
 * pixels, min inclusive and max exclusive, and win_ctl.x 1 keeps a fragment
 * inside any of them, 2 drops it, 0 (the scissor already holds the clip,
 * nv2a_win_clip's mode) tests nothing. A uniform branch, so one shader serves
 * every mode [verified: xemu pgraph/glsl/psh.c window clip, the same test on
 * gl_FragCoord]. Then the polygon stipple (D3D8_GLSL_STIPPLE). */
#define D3D8_GLSL_WINCLIP \
    "    if (pc.win_ctl.x != 0u) {\n" \
    "        bool w_in = false;\n" \
    "        for (uint k = 0u; k < pc.win_ctl.y && k < 8u; k++)\n" \
    "            if (all(greaterThanEqual(gl_FragCoord.xy, pc.win[k].xy))\n" \
    "                    && all(lessThan(gl_FragCoord.xy, pc.win[k].zw))) {\n" \
    "                w_in = true;\n" \
    "                break;\n" \
    "            }\n" \
    "        if (w_in != (pc.win_ctl.x == 1u)) discard;\n" \
    "    }\n" \
    D3D8_GLSL_STIPPLE \
    D3D8_GLSL_POINT_RULE

/** The vertex constants of a screen-space program (nv2a_vp_consts): vp_scale,
 * vp_off, fog_param, then fog_ctl and spec_ctl, then the point size: pt,
 * pt_ctl and the eight SET_POINT_PARAMS. */
#define D3D8_GLSL_VPCONSTS \
    "layout(set = 0, binding = 1, std140) uniform VpConsts {\n" \
    "    vec4 vp_scale; vec4 vp_off;\n" \
    "    vec4 fog_param;\n" \
    "    uvec4 fog_ctl;\n" \
    "    uvec4 spec_ctl;\n" \
    "    vec4 pt; uvec4 pt_ctl; vec4 pp0; vec4 pp1;\n" \
    "} vp;\n"

/** SET_LIGHT_TWO_SIDE_ENABLE: a polygon facing away takes the back colours
 * (oB0/oB1) [verified: hw goldens Lighting_Two_Sided]. pc.sprite.y is set
 * for triangle draws with it on (nv2a_two_side_draw); gl_FrontFacing follows
 * the pipeline's front face, which the backends set from SET_FRONT_FACE
 * whether culling is on or not. The colour inputs as one expression each. */
#define D3D8_GLSL_D0 "((pc.sprite.y != 0u && !gl_FrontFacing) ? i_b0 : i_d0)"
#define D3D8_GLSL_D1 "((pc.sprite.y != 0u && !gl_FrontFacing) ? i_b1 : i_d1)"

/** MSL's saturate(), which GLSL lacks. */
#define D3D8_GLSL_SATURATE "#define saturate(x) clamp((x), 0.0, 1.0)\n"

/**
 * The vertex shader. Each input the program reads (program->inputs_read)
 * is a vec4 vertex attribute, in ascending register order at locations
 * 0, 1, ...: input N is at location (the number of inputs below N). The
 * backend feeds them as one interleaved binding of float4s, the same layout
 * the MSL vs_main reads from its buffer.
 *
 * With D3D8_GLSL_SCREEN_SPACE, oPos is mapped from surface pixels to clip
 * space and fog and specular are applied, as D3D8_MSL_SCREEN_SPACE. The clip
 * space is D3D's (y up, z 0..1): the backend flips y with a negative
 * viewport height.
 */
#define D3D8_GLSL_SCREEN_SPACE 0x1
/**
 * With D3D8_GLSL_CLIP_RANGE (and SCREEN_SPACE), z is not clipped at the
 * near and far planes by the rasteriser (the backend turns depth clamp on)
 * but against the title's own range, as xemu does it (pgraph/vk/draw.c
 * depthClampEnable, pgraph/glsl/psh.c depth_clipping): two clip distances
 * keep window z inside [vp_off.z, vp_off.w] (SET_CLIP_MIN / SET_CLIP_MAX as
 * normalised depth) when spec_ctl.z is 1 (SET_ZMIN_MAX_CONTROL's ZCLAMP_EN
 * is CULL), and nothing is culled when it is 0 (CLAMP). W-buffered
 * (spec_ctl.w) the value kept in the range is w, the depth the buffer holds
 * [verified: hw_goldens zminmax_Ctrl_WBuf_*: w = 1 or 0.01 culled whatever z
 * is, w = 10 drawn with z 0..150]. Needs the device's shaderClipDistance
 * and depthClamp (BO-332).
 *
 * With D3D8_GLSL_CULL_RANGE as well, CULL_NEAR_FAR (SET_ZMIN_MAX_CONTROL
 * bit 0, pt_ctl.y bit 0) drops a primitive whose vertices' window z are all
 * below SET_CLIP_MIN or all above SET_CLIP_MAX (raw, pt_ctl.z / pt_ctl.w as
 * float bits): two cull distances. Window z even when W-buffered, and with
 * ZCLAMP_EN CLAMP too [verified: zminmax_Ctrl_NEARFAR_ZCLAMP and
 * _WBuf_NEARFAR_ZCULL drop whole quads by z]. Needs shaderCullDistance.
 */
#define D3D8_GLSL_CLIP_RANGE   0x2
#define D3D8_GLSL_CULL_RANGE   0x20
/**
 * The vertex unit's arithmetic (d3d8_vsh_glsl.c k_alu): denormals flushed by
 * the device (SPIR-V execution mode DenormFlushToZero for 32-bit floats;
 * only where VkPhysicalDeviceVulkan12Properties says
 * shaderDenormFlushToZeroFloat32), signed zeros, infinities and NaNs kept
 * by the compiler (SignedZeroInfNanPreserve; shaderSignedZeroInfNanPreserve-
 * Float32), and every MAC op through the exact per-component rules instead
 * of the fast forms (RECOMP_DEBUG=vsh_exact). nvk_vsh_glsl_flags() gives the
 * device's and the debug key's.
 */
#define D3D8_GLSL_DENORM_FTZ   0x4
#define D3D8_GLSL_SZ_INF_NAN   0x8
#define D3D8_GLSL_VSH_EXACT    0x10
/* MUL, ADD, MAD, DST and the dot products truncated as the hardware's MAC
 * (its multiplier and 29-bit adder window; d3d8_vsh_glsl.c k_alu_fast_rz)
 * instead of rounded by the GPU: RECOMP_DEBUG=vsh_trunc. Bit for bit the
 * CPU interpreter's; ~4x the vertex shader's instructions, so off by
 * default. */
#define D3D8_GLSL_VSH_RZ       0x40

int d3d8_vsh_generate_glsl(const NV2AVshProgram *program, unsigned flags,
                           char *buf, int bufsize);

/**
 * The fragment shader: the combiners as d3d8_combiners_generate_msl
 * evaluates them, then the alpha test. Stage k samples
 * `layout(set = 1, binding = k) uniform sampler2D texk` (sampler3D for a 3D
 * stage, samplerCube for a cube map).
 */
int d3d8_combiners_generate_glsl(const NV2ACombinerState *state,
                                 char *buf, int bufsize);
/** BO-110: the same with the HDR bound, as d3d8_combiners_generate_msl_hdr
 * (PsConsts gains vec4 hdr after bump_lum; pc.hdr.x is the upper bound of a
 * colour value: 1.0 as the hardware, larger to keep light past 1.0 in a
 * half-float target). */
int d3d8_combiners_generate_glsl_hdr(const NV2ACombinerState *state,
                                     char *buf, int bufsize);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_D3D8_GLSL_H */

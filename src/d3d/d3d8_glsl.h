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
 * locations 0..6 carry d0, d1, t0..t3 and the fog factor, so a vertex shader
 * and a fragment shader from different modules link.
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
    "layout(location = 7) out float o_wz;\n"
#define D3D8_GLSL_VS_OUT \
    D3D8_GLSL_VS_OUT_VARS \
    "out gl_PerVertex { vec4 gl_Position; float gl_PointSize; };\n"
/* The same with two clip distances (D3D8_GLSL_CLIP_RANGE, BO-332). */
#define D3D8_GLSL_VS_OUT_CLIP \
    D3D8_GLSL_VS_OUT_VARS \
    "out gl_PerVertex { vec4 gl_Position; float gl_PointSize; float gl_ClipDistance[2]; };\n"

#define D3D8_GLSL_FS_IN \
    "layout(location = 0) in vec4 i_d0;\n" \
    "layout(location = 1) in vec4 i_d1;\n" \
    "layout(location = 2) in vec4 i_t0;\n" \
    "layout(location = 3) in vec4 i_t1;\n" \
    "layout(location = 4) in vec4 i_t2;\n" \
    "layout(location = 5) in vec4 i_t3;\n" \
    "layout(location = 6) in float i_fog;\n" \
    "layout(location = 7) in float i_wz;\n"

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
    "} pc;\n"

/** The window clip, the first statement of a draw's fragment shader (the
 * combiners' and fs_basic): pc.win[0..win_ctl.y) are the windows in host
 * pixels, min inclusive and max exclusive, and win_ctl.x 1 keeps a fragment
 * inside any of them, 2 drops it, 0 (the scissor already holds the clip,
 * nv2a_win_clip's mode) tests nothing. A uniform branch, so one shader serves
 * every mode [verified: xemu pgraph/glsl/psh.c window clip, the same test on
 * gl_FragCoord]. */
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
    "    }\n"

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
 * is CULL), and nothing is culled when it is 0 (CLAMP). Needs the device's
 * shaderClipDistance and depthClamp (BO-332).
 */
#define D3D8_GLSL_CLIP_RANGE   0x2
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

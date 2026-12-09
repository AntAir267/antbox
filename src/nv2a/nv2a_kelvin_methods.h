/*
 * Kelvin (NV2A 3D class 0x97) method offsets used by the frozen D3D11
 * push-buffer path (nv2a_pgraph_d3d11.c).
 *
 * AntBox's own file (MIT, see LICENSE). Only the offsets the D3D11 path
 * reads are here. They are hardware facts; each value was checked against
 * nxdk's lib/pbkit/nv_regs.h (pbkit, MIT; nxdk README "Credits") and the
 * xemu-derived nv2a_regs.h this header replaces, and all three agree
 * [verified 2026-12-09, by a script comparing the three]. nxdk names
 * 0x37C SET_SHADE_MODEL; the name the D3D11 path already used is kept.
 */
#ifndef ANTBOX_NV2A_KELVIN_METHODS_H
#define ANTBOX_NV2A_KELVIN_METHODS_H

/* Flip bookkeeping */
#define NV097_SET_FLIP_READ                 0x0120
#define NV097_SET_FLIP_WRITE                0x0124
#define NV097_SET_FLIP_MODULO               0x0128
#define NV097_FLIP_INCREMENT_WRITE          0x012C
#define NV097_FLIP_STALL                    0x0130

/* Render target */
#define NV097_SET_SURFACE_CLIP_HORIZONTAL   0x0200
#define NV097_SET_SURFACE_CLIP_VERTICAL     0x0204
#define NV097_SET_SURFACE_FORMAT            0x0208
#define NV097_SET_SURFACE_ZETA_OFFSET       0x0214

/* Register combiners */
#define NV097_SET_COMBINER_ALPHA_ICW        0x0260 /* 8 stages, stride 4 */
#define NV097_SET_COMBINER_ALPHA_OCW        0x0AA0
#define NV097_SET_COMBINER_COLOR_ICW        0x0AC0
#define NV097_SET_COMBINER_COLOR_OCW        0x1E40
#define NV097_SET_COMBINER_CONTROL          0x1E60
#define NV097_SET_SHADER_STAGE_PROGRAM      0x1E70

/* Fixed-function state */
#define NV097_SET_ALPHA_TEST_ENABLE         0x0300
#define NV097_SET_BLEND_ENABLE              0x0304
#define NV097_SET_CULL_FACE_ENABLE          0x0308
#define NV097_SET_DEPTH_TEST_ENABLE         0x030C
#define NV097_SET_BLEND_FUNC_SFACTOR        0x0344
#define NV097_SET_BLEND_FUNC_DFACTOR        0x0348
#define NV097_SET_COLOR_MASK                0x0358
#define NV097_SET_SHADE_MODE                0x037C

/* Viewport and transform */
#define NV097_SET_VIEWPORT_OFFSET           0x0A20
#define NV097_SET_VIEWPORT_SCALE            0x0AF0
#define NV097_SET_TRANSFORM_EXECUTION_MODE  0x1E94

/* Textures (stage 0; stages are 0x40 apart) */
#define NV097_SET_TEXTURE_OFFSET            0x1B00
#define NV097_SET_TEXTURE_FORMAT            0x1B04
#define NV097_SET_TEXTURE_CONTROL0          0x1B0C

/* Drawing */
#define NV097_SET_BEGIN_END                 0x17FC
#define NV097_SET_BEGIN_END_OP_END          0x00
#define NV097_SET_BEGIN_END_OP_TRIANGLES    0x05
#define NV097_INLINE_ARRAY                  0x1818

/* Clears */
#define NV097_SET_COLOR_CLEAR_VALUE         0x1D90
#define NV097_CLEAR_SURFACE                 0x1D94
#define NV097_SET_CLEAR_RECT_HORIZONTAL     0x1D98
#define NV097_SET_CLEAR_RECT_VERTICAL       0x1D9C

#endif /* ANTBOX_NV2A_KELVIN_METHODS_H */

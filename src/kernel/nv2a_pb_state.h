/**
 * The pushbuffer executor's decoded NV2A state, and the backend hook table.
 *
 * nv2a_pb_exec.c walks the title's pushbuffer and decodes it into the structs
 * below: surfaces, vertex arrays, the batch being built, texture registers,
 * the transform program and its constants, combiners and depth state. Drawing
 * is a separate concern. A backend gets events (clear, depth clear, draw,
 * flip, and optionally the visibility-test ones: zpass enable, report clear,
 * report, idle poll) and reads whatever else it needs from this state,
 * read-only.
 *
 * The default backend is the CPU rasteriser in nv2a_pb_exec.c. A GPU backend
 * (D3D11, Metal) registers itself with nv2a_pb_set_backend() and replaces it.
 *
 * Everything here runs on the NV2A ack thread, which drives the executor. The
 * state pointers stay valid for the life of the process, but the contents are
 * only consistent inside a hook call.
 *
 * Texture caches (one per backend: ARGB buffers for the CPU path, textures for
 * a GPU one) use the same key and invalidation policy, so the two agree on
 * when a texture is stale. Key: offset + format + width + height + pitch,
 * plus the mip level count for a backend that uploads more than level 0
 * (the CPU path samples level 0, so its count is always 1). Invalidation: a
 * per-flip generation, plus a hash of the whole texture, every uploaded
 * level included. A
 * first/last-page fingerprint is not enough: the letterboxed movie texture is
 * black at both ends, so it changes only in the middle.
 */
#ifndef XBOXRECOMP_NV2A_PB_STATE_H
#define XBOXRECOMP_NV2A_PB_STATE_H

#include <stdint.h>
#include "nv2a_vsh_cpu.h"   /* NV2A_VSH_SLOTS / NV2A_VSH_CONSTANTS */

#ifdef __cplusplus
extern "C" {
#endif

/* One vertex attribute stream, as the title describes it. Attribute 0 is
 * position; the rest are colours, texture coordinates and so on. */
typedef struct {
    uint32_t offset;      /* guest address of element 0 */
    uint32_t type;        /* NV097 data type nibble */
    uint32_t size;        /* components per element */
    uint32_t stride;      /* bytes between elements */
} VertexAttr;

#define NV_VERTEX_ATTRS 16
/* Indices per BEGIN/END batch. The NV2A sets no limit a title would meet:
 * an Xbox 1.0 takes a batch of at least 0x0FFFFF elements, and retail titles
 * send at least 0x410FA in one draw (xemu's NV2A_MAX_BATCH_LENGTH, raised
 * from 0x1FFFF to 0x07FFFF when one did). At 4096, BLiNX 2's stage-1 water
 * grid (4592 indices, 1148 quads) lost its farthest rows, which left the
 * hard-edged horizon split. 0x80000 is xemu's bound as a power of two; a
 * longer batch is still cut, with one warning. idx stays 16-bit: the hardware
 * faults on a DRAW_ARRAYS start above 0xFFFF, so no batch references more
 * than 65536 vertices. */
#define NV_MAX_INDICES  0x80000u
/* Dwords of INLINE_ARRAY (or immediate-mode vertices) per batch. 4096 held
 * a few hundred vertices; a batch past it was cut short with no sign. 64K
 * holds a thousand vertices of all sixteen attributes (upstream 5c3a42c). */
#define NV_MAX_INLINE   65536

/* Texture stage 0, decoded from what the title programmed.
 *
 * Only stage 0: it is the only one the dashboard configures, and a stage
 * nothing writes to is a stage nothing can be sampled from. The rest arrive
 * as unhandled methods and are counted as such, which is how the next title
 * that needs them will say so. */
typedef struct {
    uint32_t offset;                    /* guest address of texel (0,0)  */
    uint32_t width, height;             /* from IMAGE_RECT               */
    uint32_t pitch;                     /* bytes per row, from CONTROL1  */
    uint32_t color;                     /* NV097 colour-format code      */
    uint32_t addr_u, addr_v;            /* wrap mode per axis            */
    uint32_t palette, pal_len;          /* P8: guest palette (0 none), entries */
    uint32_t filter;                    /* SET_TEXTURE_FILTER as written */
    uint32_t face_stride;               /* cube map: bytes between faces, else 0 */
    int      valid;
    uint32_t sign_xor;                  /* CPU path: nv2a_tex_signed_xor of the
                                         * channels the filter reads as signed */
    uint32_t border_bits, border;       /* CPU path: nv2a_stage_border_bits' u
                                         * (1) and v (2), and the colour */
    uint32_t inset;                     /* CPU path: 4 for a texture with its
                                         * own border texels (nv2a_inset_dim):
                                         * texel (u, v) is (u + 4, v + 4) of
                                         * the image, width x height */
} Texture;

/* NV097 primitive types.
 *
 * These are the operand of SET_BEGIN_END, where 0 is END and the list starts
 * at 1. They were each one too low, so every title's geometry was decomposed
 * as the primitive below the one it asked for -- a strip as a fan, a fan as
 * quads, and TRIANGLES, the one case whose vertex count must be a multiple
 * of three, as a strip.
 *
 * The vertex order says which numbering is right without taking a table on
 * trust: a strip arrives in Z order and a fan in cyclic order, and they only
 * line up with the primitive under this one. */
#define NV_PRIM_POINTS         1
#define NV_PRIM_LINES          2
#define NV_PRIM_LINE_LOOP      3
#define NV_PRIM_LINE_STRIP     4
#define NV_PRIM_TRIANGLES      5
#define NV_PRIM_TRIANGLE_STRIP 6
#define NV_PRIM_TRIANGLE_FAN   7
#define NV_PRIM_QUADS          8
#define NV_PRIM_QUAD_STRIP     9
#define NV_PRIM_POLYGON        10

/* Surfaces, the batch being built, stage-0 texture, blending, flips. */
struct nv2a_pb_gpu {
    VertexAttr attr[NV_VERTEX_ATTRS];
    uint32_t   prim;                    /* SET_BEGIN_END parameter, 0 = ended */
    uint16_t   idx[NV_MAX_INDICES];
    uint32_t   idx_count;
    /* INLINE_ARRAY payload: vertices written straight into the pushbuffer
     * instead of into a buffer the title points at. Same vertex format, a
     * different place to read them from. */
    uint32_t   inline_buf[NV_MAX_INLINE];
    uint32_t   inline_count;
    /* Immediate mode (SET_VERTEX_DATA*): how many complete vertices the
     * batch has produced. Each one is a snapshot of every attribute's
     * current inline value, nv2a_pb_vsh.inl, as 16 float4 in inline_buf. */
    uint32_t   imm_count;
    int        inline_active;
    uint32_t   draws, verts, nonzero_draws;
    float      min_x, max_x, min_y, max_y;
    uint32_t color_offset, color_base, pitch, format;
    uint32_t zeta_pitch;   /* SET_SURFACE_PITCH bits 31:16 (surfsync: the GPU renderers' zeta seed) */
    /* The surface the CPU rasteriser last drew or cleared into. What a flip
     * presents is nv2a_pb_present_state(), not this: the last surface drawn
     * can be an offscreen target. */
    uint32_t drawn_offset;
    uint64_t pixels;
    uint32_t pixel_max;   /* brightest value any pixel write carried */
    uint32_t clip_x, clip_w, clip_y, clip_h;
    uint32_t clear_color;
    /* SET_CLEAR_RECT_HORIZONTAL/VERTICAL: (max << 16) | min, both inclusive,
     * as xemu reads them; clear_rect_set is 0 until the title sends one.
     * Every path bounds a colour clear by the clip and this rect
     * (nv2a_clear_box). */
    uint32_t clear_rect_h, clear_rect_v;
    int      clear_rect_set;
    /* SET_WINDOW_CLIP_HORIZONTAL/VERTICAL[0..7] (0x02C0 + 4n, 0x02E0 + 4n)
     * as sent, 1x pixels, min in bits 11:0, max in bits 27:16, the max
     * inclusive, and SET_WINDOW_CLIP_TYPE (0x02B4: 0 inclusive, a fragment
     * kept inside any window; 1 exclusive, dropped inside any) [verified:
     * xemu pgraph/pgraph.c SET_WINDOW_CLIP_*, pgraph/glsl/psh.c, max + 1,
     * its 8-window test; the Window_clip hardware goldens]. A write to window
     * n also writes every window after it, as xemu's method does, so a title
     * that sets window 0 alone has eight copies of it. win_clip_set 0 until
     * sent. A pass drawing into part of the surface (Maximum Chase's 128x128
     * reflection view in a corner of the back buffer) is held to it; the
     * backends apply it through nv2a_win_clip (nv2a_backend_common.h). */
    uint32_t win_clip_h[8], win_clip_v[8], win_clip_type;
    int      win_clip_set;
    uint32_t clears, unhandled_total;
    uint32_t flip_read, flip_write, flip_modulo, flips;
    uint32_t tris_drawn, tris_skipped_offscreen, batches_untransformed;
    /* Why a batch came out flat. "Untextured" has two causes that look
     * identical on screen and want opposite fixes: the batch carried no
     * texture coordinates, or it did and the stage was not usable. */
    uint32_t batches_textured, batches_no_uv, batches_no_tex;
    uint32_t blend_enable, blend_sfactor, blend_dfactor;
    /* SET_BLEND_COLOR: the CONSTANT_COLOR/ALPHA factors' colour, packed
     * ARGB as the method carries it (xemu: NV_PGRAPH_BLENDCOLOR). */
    uint32_t blend_color, blend_color_writes;
    /* SET_BLEND_EQUATION, the raw GL code (0x8006 FUNC_ADD, 0x800A
     * FUNC_SUBTRACT, 0x800B FUNC_REVERSE_SUBTRACT, 0x8007 MIN, 0x8008 MAX,
     * 0xF005 REVERSE_SUBTRACT_SIGNED, 0xF006 ADD_SIGNED). 0, never written,
     * is ADD, the reset state. */
    uint32_t blend_equation;
    /* SET_LOGIC_OP_ENABLE / SET_LOGIC_OP (0x17BC / 0x17C0; xemu nv2a_regs.h,
     * stored as NV_PGRAPH_BLEND bits 16 and 12-15). logic_op is the GL code's
     * low nibble (0x1500 CLEAR .. 0x150F SET), which is VkLogicOp's order.
     * When enabled it replaces blending and still lets depth and stencil be
     * written: the Logic_op hardware goldens (BlendPrecedence,
     * NoopDepthStencil). xemu stores both and draws neither. */
    uint32_t logic_op_enable, logic_op;
    /* SET_COLOR_MASK, inverted: the ARGB bits a draw leaves alone. 0 (the
     * reset state) writes every channel; 0xFFFFFFFF writes none, as for a
     * stencil- or depth-only pass. */
    uint32_t color_keep;
    Texture  tex;
    uint32_t sema_dma, sema_offset;     /* SET_CONTEXT_DMA_SEMAPHORE / _OFFSET */
    int      sema_offset_set;           /* offset 0 is a real address (0x80000000) */
};

/* A vertex after the transform program: what the CPU rasteriser consumes. */
typedef struct {
    float x, y, z, w;           /* screen pixels, depth units, clip w */
    float d0[4], d1[4];
    float b0[4], b1[4];         /* oB0, oB1: a back face's colours under two-sided lighting */
    float t[4][4];              /* oT0..oT3 */
    float fog;                  /* fog distance (oFog.x); its factor per pixel */
    float psize;                /* point size, pixels (POINTS, point mode) */
    int   ok;
} XfVert;

/* The transform unit, combiners, depth and cull state, plus survey counters. */
struct nv2a_pb_vsh {
    uint32_t prog[NV2A_VSH_SLOTS][4];
    uint32_t load, start;
    float    c[NV2A_VSH_CONSTANTS][4];
    uint32_t cload;
    uint32_t mode;
    int      cxt_write;
    /* Fixed-function texture coordinates per stage: SET_TEXGEN_S/T/R/Q
     * (0x03C0 + 16 * stage, GL enums: 0 off, 0x2400 eye linear, 0x2401
     * object linear, 0x2402 sphere map, 0x8511 normal map, 0x8512
     * reflection map) and SET_TEXTURE_MATRIX_ENABLE (0x0420 + 4 * stage). */
    uint32_t texgen[4][4];
    uint32_t texmat_en[4];
    uint32_t normalize_en;   /* SET_NORMALIZATION_ENABLE (0x03A4) */
    /* Fixed-function skinning and lighting (xemu NV_PGRAPH_CSV0_C/D):
     * SET_SKIN_MODE (0x0328), SET_LIGHTING_ENABLE (0x0314),
     * SET_LIGHT_ENABLE_MASK (0x03BC, two bits a light), SET_COLOR_MATERIAL
     * (0x0298, front fields bits 0-7, back 8-15). The light colours and
     * geometry: nv2a_pb_exec.c s_fflt. two_side: SET_LIGHT_TWO_SIDE_ENABLE
     * (0x17C4): a polygon facing away takes oB0/oB1 for its colours
     * (nv2a_two_side; the fixed-function program lights them with the back
     * light colours and material). */
    uint32_t skin_mode, lighting_en, light_mask, color_material, two_side;
    float    vp_off[4], vp_scale[4];
    float    inl[NV_VERTEX_ATTRS][4];   /* SET_VERTEX_DATA* current values */
    int      cull_enable, depth_enable, depth_mask;
    uint32_t cull_face, front_face, depth_func;
    uint32_t shade_mode;     /* SET_SHADE_MODE (0x037C): 0x1D00 flat, else smooth */
    /* SET_FLAT_SHADE_OP (0x09FC, xemu SET_PROVOKING_VERTEX): the vertex a
     * flat-shaded primitive takes its colour from, 0 last, 1 first. */
    uint32_t flat_first;
    /* Polygon stipple [verified: nxdk lib/pbkit/nv_regs.h
     * NV097_SET_STIPPLE_ENABLE 0x147C, NV097_SET_STIPPLE_PATERN_0 0x1480,
     * 32 words]: a 32 x 32 mask over filled polygons (points and lines are
     * not stippled: Stipple_tests goldens), nv2a_stipple_pass. */
    uint32_t stipple_en, stipple[32];
    /* SET_EDGE_FLAG (0x16BC [verified: nv_regs.h NV097_SET_EDGE_FLAG]) and
     * SET_FRONT/BACK_POLYGON_MODE (0x038C, 0x0390: 0x1B00 point, 0x1B01
     * line, 0x1B02 fill; 0 before any is sent, taken as fill;
     * nv2a_poly_mode). The edge flag only shows in line and point mode
     * (Edge_flag goldens); it is on until a title sends one
     * (edge_flag_sent, nv2a_edge_flag). An immediate-mode vertex takes the
     * value current when it completes (nv2a_pb_draw.edge). */
    uint32_t edge_flag, edge_flag_sent, poly_mode_front, poly_mode_back;
    uint32_t zeta_offset, zclear;
    /* Register combiners and the texture shader, as last programmed. */
    uint32_t rc_cicw[8], rc_aicw[8], rc_cocw[8], rc_aocw[8];
    uint32_t rc_f0[8], rc_f1[8], rc_ctl, rc_fcw0, rc_fcw1, rc_sf[2];
    uint32_t shader_prog, fog_color;
    uint32_t clip_plane_mode;           /* SET_SHADER_CLIP_PLANE_MODE: per stage
                                         * and component, kill at >= 0 (1) or < 0 */
    float    clip_min, clip_max;        /* SET_CLIP_MIN / SET_CLIP_MAX (0x394,
                                         * 0x398): the depth range, in depth
                                         * units, fragments are kept in */
    uint32_t shadow_func;               /* SET_SHADOW_COMPARE_FUNC (0x1E6C): a
                                         * depth-format texture's compare, NEVER 0
                                         * .. ALWAYS 7 (xemu psh.c) */
    uint32_t shader_ctl;                /* NV_PGRAPH_SHADERCTL as xemu keeps it:
                                         * [11:0] SET_DOT_RGBMAPPING (4 bits per
                                         * stage 1..3), [27:12]
                                         * SET_SHADER_OTHER_STAGE_INPUT (stage 2's
                                         * input stage at [19:16], stage 3's at
                                         * [23:20]) */
    int      rc_set, shader_set, fog_enable, atest_enable;
    uint32_t atest_func, atest_ref;
    int      poly_offset;
    float    poly_factor, poly_bias;
    /* SET_CONTROL0: bit 16 Z_PERSPECTIVE_ENABLE (w-buffered depth), bit 12
     * Z_FORMAT float, bit 0 STENCIL_WRITE_ENABLE. */
    uint32_t control0;
    /* Fog and specular, as xemu's vsh.c turns them into vtxFog and vtxD1.
     * fog_mode and fog_gen are the raw SET_FOG_MODE / SET_FOG_GEN_MODE
     * parameters (0x800 EXP, 0x801 EXP2, 0x802 EXP_ABS, 0x803 EXP2_ABS,
     * 0x804 LINEAR_ABS, 0x2601 LINEAR); fog_param is SET_FOG_PARAMS. */
    uint32_t fog_mode, fog_gen, spec_enable, light_ctl;
    float    fog_param[3];
    /* oFog carried between programs (nv2a_vsh_run_fog): what a program
     * batch's last vertex left in oFog, the start value of oFog for the
     * next program batch's vertices. (0, 0, 0, 1) at reset, as xemu's
     * pgraph_vsh_carryover_reset. Updated by the walker after every program
     * batch, drawn or not (nxdk_pgraph_tests CarryoverNopDraw), not by
     * fixed-function ones (xemu updates only in program mode). */
    float    fog_carry[4];
    /* Stencil, as xemu's CONTROL_1/2 hold it: func is the low nibble of
     * SET_STENCIL_FUNC (0 NEVER .. 7 ALWAYS), ref and the masks are 8 bits,
     * the ops are the raw GL codes (0x1E00 KEEP, 0 ZERO, 0x1E01 REPLACE,
     * 0x1E02/3 INCR/DECR_SAT, 0x150A INVERT, 0x8507/8 INCR/DECR wrap) for
     * fail, zfail, zpass. Only a Z24S8 zeta surface has a stencil buffer. */
    int      stencil_enable;
    uint32_t stencil_func, stencil_ref, stencil_rmask, stencil_wmask;
    uint32_t stencil_op[3];
    /* SET_TEXGEN_VIEW_MODEL (0x09CC: 0 local viewer, 1 infinite viewer;
     * Nv2aFfpConfig.infinite_viewer). Stored for later work, not drawn
     * yet (ANTBOX.md "Sweep 2026-12-13 batch 2: renderer"):
     * SET_COLOR_KEY_COLOR (0x0AE0 + 4i, stage i's key, ARGB) and
     * SET_DITHER_ENABLE (0x0310). */
    uint32_t color_key[4];
    uint32_t texgen_view_model;
    int      dither_enable;
    /* SET_CLIP_MIN / SET_CLIP_MAX (floats, window z) and SET_ZMIN_MAX_CONTROL
     * (bits 7:4 ZCLAMP_EN: 0 cull fragments outside [clip_min, clip_max],
     * 1 clamp), as xemu keeps them (BO-332); clip_set once either is set. */
    uint32_t zminmax;                  /* clip_min and clip_max are the floats above */
    int      clip_set;
    /* Points, as xemu keeps them: SET_POINT_SIZE (0x43C, 1/8 pixels, at
     * most 0x1FF, not taken inside BEGIN/END), SET_POINT_PARAMS_ENABLE
     * (0x318), SET_POINT_SMOOTH_ENABLE (0x31C: a point list is a sprite,
     * stage 3 reading the point coordinate) and SET_POINT_PARAMS (0xA30,
     * eight floats). ff_prog: the batch is the fixed-function transform run
     * as a program (nv2a_vsh_ff_program), so its oPts.x is the eye distance
     * for the point-size formula, not a size. */
    uint32_t point_size, point_params_en, point_smooth_en;
    float    point_params[8];
    /* SET_LINE_WIDTH (0x380): 1/8 pixels, a value past 0x1FF ignored, 0
     * draws no line [verified: nxdk_pgraph_tests Line_width goldens,
     * Line_0000.0 and Line_0064.x]; line_width_set 0 reads as 1 pixel
     * (nv2a_line_width). */
    uint32_t line_width, line_width_set;
    int      ff_prog;
    /* A W-buffered draw with a polygon offset slope: 1, the batch's program
     * leaves its triangle's offset (raw w) in oPts.y (nv2a_pb_exec.c
     * tri_rewrite_draw); 2, the backend works it out itself (tri_slope),
     * from wbuf_tri: the clip rectangle x0 y0 x1 y1 and the pixels a
     * surface pixel is across and down (nv2a_aa_factor). */
    int      wbuf_tri_offset;
    float    wbuf_tri[6];
    /* SET_EYE_VECTOR (0x181C, three floats): the eye the texture shader's
     * DOT_RFLCT_SPEC_CONST reflects (nxdk_pgraph_tests
     * texture_cubemap_tests.cpp; d3d8_combiners_parse.h). */
    float    eye_vec[3];
    /* survey */
    uint32_t prog_dwords, prog_loads, prog_starts, const_dwords, const_loads;
    uint32_t mode_sets, ff_matrix_dwords, vp_dwords;
    /* Vertex state programs: SET_TRANSFORM_DATA (0x1E80..0x1E8C), the input
     * LAUNCH_TRANSFORM_PROGRAM runs a program on once; launches counted. */
    float    tdata[4];
    uint32_t launches;
    uint32_t batches_prog, batches_fixed, verts_run, verts_bad;
    uint32_t tris, tris_culled, tris_clipped, tris_textured;
    uint64_t z_rejected, a_rejected;
    uint32_t clears_seen, zclears, batches_3d, dumps_3d;
    uint32_t zclear_color_off, zclear_zeta_off, zclear_batch;
    uint32_t batches_rc, batches_norc, stage_mode_seen[4][32];
    uint32_t fmt_seen[NV_VERTEX_ATTRS][8];  /* per slot: batches by type */
    int      disabled;
};

/* Every texture-stage register (methods NV_TEX_FIRST..NV_TEX_LAST), as the
 * title last set it. Register i is method NV_TEX_FIRST + 4*i. */
#define NV_TEX_FIRST 0x1B00
#define NV_TEX_LAST  0x1BFC
#define NV_TEX_REGS  ((NV_TEX_LAST - NV_TEX_FIRST) / 4 + 1)

/* Read-only views of the executor's state. */
const struct nv2a_pb_gpu *nv2a_pb_gpu_state(void);
/* The index-batch counters of the [GPU] summary line: the largest batch,
 * the batches that lost indices past NV_MAX_INDICES, and the indices past
 * 0xFFFF truncated to 16 bits. For the backend smoke test. */
void nv2a_pb_exec_idx_stats(uint32_t *max, uint32_t *overflowed, uint32_t *over_ffff);

/* The walker's block path (BO-282): n parameter words w of one
 * non-incrementing header on subchannel 0 whose method is ARRAY_ELEMENT16
 * (0x1800) or INLINE_ARRAY (0x1818), handled as n calls of
 * nv2a_pb_exec_method would handle them. Returns 0, having done nothing,
 * for another method or before the executor's first method; the caller
 * then sends the words one at a time. */
int nv2a_pb_exec_run(uint32_t method, const uint32_t *w, uint32_t n);
/* The same for immediate-mode vertex methods (BO-282.12): n parameter
 * words w of an incrementing header on subchannel 0 from `method`, as
 * SET_VERTEX3F/4F, the named attribute methods (SET_DIFFUSE_COLOR*,
 * SET_TEXCOORDn_*, ...) or SET_VERTEX_DATA* would take them one at a time.
 * Returns how many it took (the words up to the end of the method range
 * the run starts in), 0 for another method, before the executor's first
 * method, or with RECOMP_DEBUG=pb_imm=0. */
uint32_t nv2a_pb_exec_imm(uint32_t method, const uint32_t *w, uint32_t n);
/* The same for SET_TRANSFORM_CONSTANT (0x0B80..0x0BFC): n parameter words w
 * of one header on subchannel 0 from `method`, incrementing (noninc 0: the
 * words up to the end of the range are taken) or not (all n, each to the
 * same component), as vsh_method would take them one at a time: the same
 * c[cload][] stores, cload moved on after component 3, const_dwords
 * counted. Returns how many it took, 0 for another method, before the
 * executor's first method, or with RECOMP_DEBUG=pb_const=0. */
uint32_t nv2a_pb_exec_const(uint32_t method, int noninc, const uint32_t *w, uint32_t n);
const struct nv2a_pb_vsh *nv2a_pb_vsh_state(void);
const uint32_t *nv2a_pb_tex_regs(void);       /* NV_TEX_REGS words */
const uint8_t  *nv2a_pb_tex_regs_set(void);   /* 1 where the title wrote one */

/* A DMA-object offset (surface, zeta, semaphore) as a guest address. Vertex
 * array and texture offsets in the state above are already resolved. */
uint32_t nv2a_pb_dma_resolve(uint32_t offset);

/* Moves each time the 2D engine copies into guest memory (nv2a_pb_exec.c,
 * blit_2d): a backend that checks a texture's bytes once a flip checks again
 * when this has moved, so a picture built by copies is seen the frame it is
 * built in. */
uint32_t nv2a_pb_blit_generation(void);

/* The colour surface a flip presents, as the walker picks it at FLIP_STALL
 * (nv2a_pb_exec.c, present_pick): of the surfaces the size of the display's,
 * the one drawn into most recently since the last flip, else the one cleared
 * most recently; else the previous choice stays. A surface is a colour offset
 * plus the size its clip gave it (clip_x + clip_w by clip_y + clip_h) when it
 * was drawn, with the pitch and format it had then. offset is 0 until the
 * first pick. Valid inside on_flip and after it.
 *
 * Walker thread only: present_pick writes it on the NV2A ack thread, and
 * every reader (the backends' on_flip, nv2a_pb_exec_report) runs there too.
 * There is no lock. The pick is stored with a single struct assignment, but
 * that is not atomic: a reader on another thread (a separate presenter, say)
 * needs a generation counter or a lock added here first. */
struct nv2a_pb_present {
    uint32_t offset;      /* DMA offset, as SET_SURFACE_COLOR_OFFSET set it */
    uint32_t w, h;
    uint32_t pitch, format;
    /* The part of it the frame's draws were clipped to (clears aside), in
     * guest pixels: x0, y0 to x1, y1. All of w x h when they covered it, or
     * when nothing was drawn. A title that draws its HD picture inside the
     * TV-safe area (Double-S.T.E.A.L 2 at 720p: 1152x648 at 64,36) has it
     * here; present.crop = "clip" shows only that. */
    uint32_t draw_x0, draw_y0, draw_x1, draw_y1;
};
const struct nv2a_pb_present *nv2a_pb_present_state(void);

/* RECOMP_FB_DUMP_AT: whether `flip` is listed. The executor dumps listed
 * flips for the CPU path and backends that write back; a backend that
 * presents from its own surfaces (D3D11) asks this at each present and dumps
 * the frame itself, as <prefix>flip_NNNNN.bmp. */
int nv2a_pb_dump_at_listed(uint32_t flip);
/* RECOMP_DEBUG=fb_dump_host=1: a scaled target's host pixels (BGRA, hw x
 * hh, rows hw * 4 bytes) while a listed flip is dumped, written beside it as
 * <prefix>host_flip_NNNNN.bmp; nothing otherwise. For the GPU backends'
 * scaled write-back. */
void nv2a_pb_dump_host_px(const uint8_t *px, uint32_t hw, uint32_t hh);

/* Stream marks (BO-110): a place in the title's push buffer that a host
 * names from the guest's thread, as the title builds the stream. `va` is
 * where the title's next command will go (Xbox D3D: the device's m_pPut);
 * when the walker reaches that word it makes `tag` the stream tag, in order
 * with the methods around it, although the executor runs behind the guest.
 * The tag stays until the next mark or nv2a_pb_stream_tag_set. A mark the
 * walker never reaches (a walk that stops) is dropped with everything
 * queued after it. Any thread may queue; one producer at a time. */
void nv2a_pb_stream_mark(uint32_t va, uint32_t tag);
uint32_t nv2a_pb_stream_tag(void);
void nv2a_pb_stream_tag_set(uint32_t tag);

/* A host's own work at every flip (a title's debug monitor: Burnout 3's
 * BO3_HUD_MON walks its 2D scenes): `fn` is called on the thread that
 * executes the flip, the guest's, after the frame was presented and the
 * RECOMP_FB_DUMP_AT dump of this flip was written, with the flip's number
 * (the one in fb_flip_NNNNN.bmp and in the flip log). NULL, the default:
 * nothing is called. Set it before the guest runs. */
void nv2a_pb_set_flip_hook(void (*fn)(uint32_t flip));
/* The frame of the last flip as a BMP at `path`, as RECOMP_FB_DUMP_AT writes
 * it (guest memory, made current by the backend first); for the flip hook,
 * which decides by what it finds which flips are worth a picture. 0 when
 * there is no frame to write. */
int nv2a_pb_dump_frame(const char *path);
/* The same from any other thread (the bug report, xbox_report.h): asks the
 * executor for the frame it presented last and waits up to timeout_ms for
 * it. The executor writes it at its next flip, or at once while it holds
 * for a pause (kernel_pause.h), so a paused title's frame is the one on
 * screen. 1 when `path` was written; 0 when no flip came in time or there
 * was no frame. One request at a time. */
int nv2a_pb_capture_frame(const char *path, unsigned timeout_ms);

/* One batch, at SET_BEGIN_END(0).
 *
 * attr[i].offset is a guest address, unless `inline_data` is set: then the
 * batch came from INLINE_ARRAY or SET_VERTEX4F, and the offsets are byte
 * offsets into `inline_buf` (inline_bytes long). Vertices are idx[0..idx_count)
 * either way; DRAW_ARRAYS runs arrive expanded into indices. `program` is set
 * when the batch runs the vertex program in nv2a_pb_vsh_state()->prog from
 * ->start; otherwise attribute 0 is already in screen space. */
struct nv2a_pb_draw {
    uint32_t          prim;          /* NV_PRIM_* */
    const VertexAttr *attr;          /* NV_VERTEX_ATTRS streams */
    const uint16_t   *idx;
    uint32_t          idx_count;
    int               inline_data;
    const uint32_t   *inline_buf;
    uint32_t          inline_bytes;
    int               program;
    /* Per vertex of the batch (as idx), the edge flag it was sent with
     * (immediate mode, SET_EDGE_FLAG between vertices); NULL: every vertex
     * takes nv2a_edge_flag. Read in polygon line and point modes only. */
    const uint8_t    *edge;
};

/* The backend's events. A NULL member ignores that event.
 *
 * on_clear / on_zclear: NV097_CLEAR_SURFACE, with its parameter (colour mask
 *   0xF0, Z bit 0x1, stencil 0x2). Both run for every clear, zclear first, and
 *   each decides from `param` whether it has anything to do.
 * on_draw: one batch; see struct nv2a_pb_draw.
 * on_flip: NV097_FLIP_STALL. `surface` is the DMA offset of the finished frame
 *   and `pitch` its row pitch: nv2a_pb_present_state() (else, before its first
 *   pick, drawn_offset or color_offset; 0 if none). The walker has already
 *   completed the flip for the guest. */
struct nv2a_pb_backend {
    void (*on_clear)(uint32_t param);
    void (*on_zclear)(uint32_t param);
    void (*on_draw)(const struct nv2a_pb_draw *draw);
    void (*on_flip)(uint32_t surface, uint32_t pitch);

    /* Visibility tests (optional, NULL to leave them to the walker, which
     * counts fragments on the CPU path and reports RECOMP_ZPASS_FIXED for a
     * backend without these). on_zpass: SET_ZPASS_PIXEL_COUNT_ENABLE;
     * on_zpass_clear: CLEAR_REPORT_VALUE. on_report: GET_REPORT for the
     * 16-byte report at guest address va; returning 1 means the backend
     * writes it -- {timestamp, count, status 0} -- now or later, and until it
     * does the status keeps the 0xFFFFFFFF D3D put there (TESTINCOMPLETE).
     * on_poll: called on the ack thread every pass of its loop, pushbuffer
     * or not, so a report can complete while the title spins on it. */
    void (*on_zpass)(int enable);
    void (*on_zpass_clear)(void);
    int  (*on_report)(uint32_t va);
    void (*on_poll)(void);
    /* Capabilities. writes_back: the backend's frames are dumped from guest
     * memory (RECOMP_FB_DUMP, fb_dump_at, RECOMP_FB_DUMP_FLIPS), after
     * sync_guest when it has one (Metal); D3D11 presents and dumps from its
     * own swap chain and the null backend draws nothing. */
    int  writes_back;
    /* sync_guest (optional): the executor is about to read the guest bytes
     * of the surface at colour offset `offset`, w x h at `pitch` (a frame
     * dump); a backend that keeps the surface on the GPU writes it back now.
     * Called on the ack thread only, like on_flip. NULL: guest memory is
     * already current (CPU) or never read (D3D11 dumps itself). */
    void (*sync_guest)(uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h);
    /* on_flip_ready (optional): the executor has reached the frame's
     * FLIP_STALL -- every draw of it is in -- and may now hold for the
     * vblank before on_flip. A backend submits the frame's GPU work here so
     * the GPU draws it during the hold rather than after it (BO-74: the
     * frame is done by the vblank, as the console's would be). Ack thread. */
    void (*on_flip_ready)(void);
    /* guest_write (optional): the executor writes guest bytes [lo, lo + n)
     * itself (a 2D blit; lo physical, & 0x07FFFFFF). after 0, before the
     * write: a backend holding a target or depth buffer over them writes
     * it back now, so what the write leaves alone survives; after 1: it
     * forgets its images of those bytes, and their next use takes the
     * guest's (nxdk_pgraph_tests Image_blit DirtyOverlappedDestSurf,
     * BlitRenderBlit; xemu #950). Ack thread. NULL: guest memory is the
     * only copy (CPU). */
    void (*guest_write)(uint32_t lo, uint32_t n, int after);
    /* tri_slope (optional): 1 when the backend adds a W-buffered triangle's
     * polygon offset slope itself (nv2a_pb_vsh.wbuf_tri_offset 2). Without
     * it, or at 0, the executor runs the vertex programs of such draws. */
    int  (*tri_slope)(void);
};

/* Route the executor's events to `backend`. NULL restores the CPU rasteriser.
 * Call before the executor starts, or from the ack thread. */
void nv2a_pb_set_backend(const struct nv2a_pb_backend *backend);
const struct nv2a_pb_backend *nv2a_pb_get_backend(void);
/* The CPU rasteriser, so another backend can fall back to it or A/B against it. */
const struct nv2a_pb_backend *nv2a_pb_cpu_backend(void);

/* The CPU rasteriser's decoded-texture cache (fast path), for tests: live
 * entries, and since startup the binds, the binds an entry served (hits),
 * the entries built or rebuilt for a bind that missed, and the entries whose
 * guest bytes changed (their decoded tiles dropped). Walker thread only. */
struct nv2a_pb_tc_stats {
    uint32_t entries;
    uint64_t binds, hits, builds, dropped;
};
void nv2a_pb_exec_tc_stats(struct nv2a_pb_tc_stats *out);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_NV2A_PB_STATE_H */

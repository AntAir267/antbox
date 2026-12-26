/**
 * nv2a_backend_smoke: a GPU render backend against the CPU rasteriser, on a
 * POSIX host, frame by frame.
 *
 * The POSIX, backend-neutral successor of tests/d3d11_backend_smoke for the
 * scenes a backend draws first. Each scene is a hand-written method stream
 * (surface, clear, quads, FLIP_STALL) sent to nv2a_pb_exec_method() twice:
 * once with the CPU rasteriser, once with the backend under test. Both leave
 * the presented frame in guest memory -- the CPU path draws there, a GPU
 * backend writes its present surface back when asked (sync_guest, as the
 * executor's dumps ask) -- so the comparison is the same bytes RECOMP_FB_DUMP
 * reads.
 *
 * Then the write-back itself (Metal): nothing is written at a flip under the
 * default metal_writeback=lazy, sync_guest writes the frame once and a second
 * call finds it clean, render.scale 2 writes the box-filtered host pixels,
 * and metal_writeback=always writes at the flip as before. With the argument
 * "guard" it runs metal_fb_guard alone (the guard is decided at the first
 * flip, so it needs its own process): a read of the present surface after a
 * lazy flip switches the run to writing back at every flip.
 *
 * Then the clip extents (metal-present-mirror, D3D11's clip_cases), each on
 * the CPU path and on Metal, the whole frame compared: a clear bounded by its
 * clip, one bounded by SET_CLEAR_RECT, a target grown from 320x240 to
 * 640x480 (contents kept, margin seeded from the guest bytes, at scale 1 and
 * 2), a quad over the whole surface drawn under a 640x448 clip at y 16
 * (the clip scissors draws, as xemu's glScissor does), and a flip of a grown
 * target showing only the 320x240 frame. The CPU
 * halves of the first two also run before the backend check, for a Mac run
 * without the Metal backend; Proton's check is d3d11_backend_smoke's
 * cpu_clip_cases (this test builds on macOS only).
 *
 * Then render-target ownership (rt-stale-alias, Metal): a target the title
 * rewrote from the CPU samples the new texels and is not written back; one
 * left alone still samples its rendered image; a new target overlapping a
 * dirty one writes that one back first and seeds from it. With the argument
 * "noalias" the same cases run under rt_alias_check=0 and the first must
 * fail, which shows the cases catch the stale target.
 *
 * Scenes:
 *   clear_quad   colour clear + a solid quad (pre-transformed, INLINE_ARRAY)
 *   checker      + a swizzled A8R8G8B8 checker, stage 0, wrap addressing
 *   yuy2         + a linear YUY2 ramp (the movie texture's format), clamp,
 *                converted by CONTROL0 after the combiners (D3DRS_YUVENABLE)
 *   blend        + an alpha-blended quad over the checker (SRC_ALPHA,
 *                  ONE_MINUS_SRC_ALPHA)
 *   bigidx       a grid of 1200 quads from vertex arrays in guest memory,
 *                indexed by 4800 ARRAY_ELEMENT16 indices in one batch: the
 *                quads from index 4096 on have their own colour
 *   elem32       a triangle list whose last (odd) index is an
 *                ARRAY_ELEMENT32
 *
 * Then a far quad (BO-43), on the CPU path before the backend check and on
 * the backend after: a vertex-program quad at z = zmax, LEQUAL against a
 * depth cleared to zmax, must cover every pixel (the XMV movie quad; the CPU
 * path's depth interpolation landed an ulp past the clear on a pixel grid).
 *
 * Then frames in flight (BO-57, Metal): eight frames of 1200 quads into the
 * two buffers in turn, flips that do not wait, each buffer then read back
 * with its last frame's colour.
 *
 * Then clears, on the CPU path before the backend check and on the backend
 * after: a 16-bit surface takes COLOR_CLEAR_VALUE's low half as it is (not
 * A8R8G8B8 reduced), and CLEAR_SURFACE's R/G/B/A bits clear only their own
 * channels (xemu pgraph_get_clear_color, vk/draw.c). With Vulkan, the
 * native renderer (nvr_backend) runs them too.
 *
 * Then many surfaces (BO-49), CPU path: two back buffers in turn among 18
 * off-screen targets; the walker's pick stays the 640x480 buffer just
 * drawn (a 16-entry surface table flipped it between extents).
 *
 * Then the walker's index limit (overflow): a batch past NV_MAX_INDICES
 * warns, counts one overflowed batch and keeps the first NV_MAX_INDICES; with
 * one slot left an ARRAY_ELEMENT16 word still lands its first half; an
 * ARRAY_ELEMENT32 index past 0xFFFF is counted. Read back through
 * nv2a_pb_exec_idx_stats, the summary line's counters.
 *
 * The CPU and GPU paths both draw the walker's index list, so a batch the
 * walker cut short gives two identical, equally wrong frames. bigidx and
 * elem32 therefore also check the colour of a pixel inside a quad past
 * index 4096 and inside the last triangle, on both paths.
 *
 * Pass: per scene, an exact match. Every scene is screen-space with nearest
 * sampling, so the two paths compute the same bytes; the golden-limit
 * statistics (MAE per channel, share off by more than 8)
 * are printed alongside. The presented surface must also be the one drawn.
 *
 * With the argument "fmt16", fmt16_case: 16-bit back buffers (X1R5G5B5,
 * R5G6B5) in guest memory and through RECOMP_FB_DUMP's writer, on the CPU
 * path, the backend and (Vulkan) the native renderer.
 *
 * With the argument "cube2d", only cube2d_case: a 2D texture on a CUBEMAP
 * stage, on the CPU path, the backend and (Vulkan) the native renderer.
 * With "texshader", only dot_case: the texture shader's dot-product modes
 * (DOT_STR_CUBE, DOT_RFLCT_SPEC(_CONST), DOT_RFLCT_DIFF, DOT_STR_3D,
 * DOT_ZW) and a CUBEMAP zero direction, on the same three. With "signed",
 * only signed_filter_case: signed channels filtered as signed, likewise;
 * with "border", border_case: the border colour, raw ARGB; with "flat",
 * flat_case: flat shading's provoking vertex per primitive kind. With
 * "rbatch", rbatch_cases: the 2026-12-13 sweep's renderer batch (semaphore
 * release write-back, BEGIN inside BEGIN, inline-array alignment, a 2D
 * blit into a drawn target, colour into a KEEP stencil, a texture
 * rewritten in the frame that made it).
 *
 * Backend under test: RECOMP_SMOKE_BACKEND, default "metal" ("vulkan" for
 * the Vulkan backend, the default where there is no Metal; fb_guard is
 * Metal's alone; the only one
 * that writes back on POSIX). RECOMP_SMOKE_DUMP=<prefix> writes
 * <prefix><scene>_{cpu,gpu}.bmp.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "d3d8_swizzle.h"
#include "nv2a_pb_state.h"
#include "xbox_memory_layout.h"
#include "nv2a_backend_common.h"
#include "nv2a_texrep.h"
#include "recomp_env.h"

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
#ifdef __APPLE__
const struct nv2a_pb_backend *nv2a_pb_metal_backend(void);
uint64_t nv2a_pb_metal_writebacks(void);
const uint8_t *nv2a_pb_metal_host_pixels(uint32_t offset, uint32_t *hw, uint32_t *hh);
int nv2a_pb_metal_shown(uint32_t offset, uint32_t *tw, uint32_t *th,
                        uint32_t *sw, uint32_t *sh);
#endif
#ifdef XBOXRECOMP_HAVE_VULKAN
const struct nv2a_pb_backend *nv2a_pb_vulkan_backend(void);
const struct nv2a_pb_backend *nvr_backend(void);
uint64_t nv2a_pb_vulkan_writebacks(void);
int vsh_hw_gpu(int verbose);
int vsh_hw_cost(void);
const uint8_t *nv2a_pb_vulkan_host_pixels(uint32_t offset, uint32_t *hw, uint32_t *hh);
int nv2a_pb_vulkan_shown(uint32_t offset, uint32_t *tw, uint32_t *th,
                         uint32_t *sw, uint32_t *sh);
#endif
#if defined(__APPLE__) || defined(XBOXRECOMP_HAVE_VULKAN)
#define HAVE_GPU 1
/* The backend under test's own test hooks (same shapes on Metal and
 * Vulkan) and its "write back at every flip" switch. */
static struct {
    uint64_t (*writebacks)(void);
    const uint8_t *(*host_pixels)(uint32_t offset, uint32_t *hw, uint32_t *hh);
    int (*shown)(uint32_t offset, uint32_t *tw, uint32_t *th, uint32_t *sw, uint32_t *sh);
    int wb_key;
    int metal;
} G;
#define nv2a_pb_metal_writebacks() G.writebacks()
#define nv2a_pb_metal_host_pixels(o, w, h) G.host_pixels((o), (w), (h))
#define nv2a_pb_metal_shown(o, a, b, c, d) G.shown((o), (a), (b), (c), (d))
#endif

/* The kernel library expects these from the title's generated code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define M(method, param) nv2a_pb_exec_method(0, (method), (param))

#define W 640u
#define H 480u
#define BUF0      0x01000000u
#define BUF1      0x0112C000u
#define BUF2      0x01258000u   /* the render.scale 2 case: a new target */
#define BUF3      0x01600000u   /* clip_cases' grow: clear of every other buffer */
#define BUF4      0x01740000u   /* and its render.scale 2 twin */
#define REPORT    0x00F00000u   /* occ_case's report: GET_REPORT takes 24 bits */
#define TEX_GUEST 0x02800000u   /* 64x64 swizzled A8R8G8B8, then YUY2 64x32 */
#define RTT0      0x01400000u   /* 64x64 render-to-texture targets, pitch 256 */
#define RTT1      0x01500000u
#define RTT2      0x01900000u   /* alias_cases' eviction: it and 40 more 64x64 */
#define TEX_LOG2  6
#define VB_GUEST  0x02000000u   /* bigidx and elem32 vertex arrays */

static uint8_t *guest(uint32_t va)
{
    return (uint8_t *)xbox_GetMemoryOffset() + va;
}

static uint32_t f2u(float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    return u;
}

/* Inline vertex: attr0 float4 position (pixels), attr3 D3DCOLOR, and with
 * `uv`, attr9 float2 texture coordinate. */
static void vertex_uv(float x, float y, uint32_t argb, const float *uv)
{
    M(0x1818, f2u(x));
    M(0x1818, f2u(y));
    M(0x1818, f2u(0.0f));
    M(0x1818, f2u(1.0f));
    M(0x1818, argb);
    if (uv) {
        M(0x1818, f2u(uv[0]));
        M(0x1818, f2u(uv[1]));
    }
}

static void quad_uv(float x0, float y0, float x1, float y1, const uint32_t c[4],
                    const float uv[4][2])
{
    M(0x17FC, 8);                          /* BEGIN_END: QUADS */
    vertex_uv(x0, y0, c[0], uv ? uv[0] : NULL);
    vertex_uv(x1, y0, c[1], uv ? uv[1] : NULL);
    vertex_uv(x1, y1, c[2], uv ? uv[2] : NULL);
    vertex_uv(x0, y1, c[3], uv ? uv[3] : NULL);
    M(0x17FC, 0);
}

/* The composite (context rows 0..3) of a screen-space title: identity.
 * Fixed-function immediate batches go through it since 154c6418 (BO-198); a
 * zero composite divides by w = 0 and drops the batch, on both paths alike, so
 * every case that draws a quad loads it first (surf, surf_clip, scene). */
static void identity_composite(void)
{
    uint32_t i;

    M(0x1EA4, 0);                          /* CONSTANT_LOAD: row 0 */
    for (i = 0; i < 16; i++)
        M(0x0B80 + 4 * i, f2u((i % 5) == 0 ? 1.0f : 0.0f));
}

/* The swizzled checker (8x8-texel orange/blue squares, white top row, green
 * left column so orientation shows) and the YUY2 ramp after it: luma left
 * to right, Cr top to bottom. The same images as d3d11_backend_smoke. */
/* Every swizzled texture here sets FORMAT's BORDER_SOURCE (bit 3) to the
 * border colour, as D3D does for every texture it makes (XDK
 * D3DFORMAT_BORDERSOURCE_COLOR): with it clear the image in memory is the
 * bordered one twice the size (nv2a_inset_dim), which border_ext_case
 * draws on purpose. */
static void make_textures(void)
{
    uint32_t n = 1u << TEX_LOG2, x, y;
    uint32_t *p = (uint32_t *)guest(TEX_GUEST);
    uint8_t *y8 = guest(TEX_GUEST) + n * n * 4;

    for (y = 0; y < n; y++)
        for (x = 0; x < n; x++) {
            uint32_t c = (((x >> 3) ^ (y >> 3)) & 1) ? 0xFF2040FFu : 0xFFFF8000u;
            if (y == 0) c = 0xFFFFFFFFu;
            if (x == 0) c = 0xFF00FF00u;
            p[swizzle_offset(x, y, n, n)] = c;
        }
    for (y = 0; y < 32; y++)
        for (x = 0; x < 64; x += 2) {
            uint8_t *g = y8 + y * 128 + x * 2;
            g[0] = (uint8_t)(16 + x * 219 / 63);
            g[1] = 128;
            g[2] = (uint8_t)(16 + (x + 1) * 219 / 63);
            g[3] = (uint8_t)(128 + y * 3);
        }
}

enum { SC_CLEAR_QUAD, SC_CHECKER, SC_YUY2, SC_BLEND, SC_BIGIDX, SC_ELEM32, SC_COUNT };
static const char *const s_scene_name[SC_COUNT] = {"clear_quad", "checker", "yuy2", "blend",
                                                   "bigidx", "elem32"};

/* bigidx: 40 x 30 cells of 16 pixels, a 12-pixel quad in each, one batch. */
#define GRID_COLS  40u
#define GRID_QUADS 1200u
#define COL_LOW    0xFF2080E0u          /* quads before index 4096 */
#define COL_HIGH   0xFFE0C020u          /* quads from index 4096 on */
#define COL_TRI    0xFF40E040u          /* elem32's last triangle */

/* Pixels whose colour each path must show (x, y, expected X8R8G8B8). */
struct probe { uint32_t x, y, argb; };
static const struct probe s_probe_bigidx[] = {
    {20 * 16 + 8, 27 * 16 + 8, COL_HIGH},   /* quad 1100: index 4400 */
    {10 * 16 + 8,  0 * 16 + 8, COL_LOW},    /* quad 10 */
};
static const struct probe s_probe_elem32[] = {
    {470, 370, COL_TRI},                    /* the last triangle's corner */
    {150, 330, 0xFFE02020u},                /* the red rectangle */
};

/* Vertex arrays at VB_GUEST: attr0 float4 position (pixels, w 1) and attr3
 * D3DCOLOR, interleaved with a 20-byte stride. */
static void vb_vertex(uint32_t i, float x, float y, uint32_t argb)
{
    uint8_t *v = guest(VB_GUEST) + i * 20u;
    float p[4] = {x, y, 0.0f, 1.0f};
    memcpy(v, p, 16);
    memcpy(v + 16, &argb, 4);
}

static void vb_arrays(void)
{
    int a;
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? (20u << 8) | 0x42u : a == 3 ? (20u << 8) | 0x40u : 0x02u);
    M(0x1720 + 4 * 0, VB_GUEST);           /* VERTEX_DATA_ARRAY_OFFSET */
    M(0x1720 + 4 * 3, VB_GUEST + 16u);
}

/* One quad list of GRID_QUADS * 4 indices, sent as ARRAY_ELEMENT16 pairs. */
static void scene_bigidx(void)
{
    uint32_t q, i;

    for (q = 0; q < GRID_QUADS; q++) {
        float x = (float)((q % GRID_COLS) * 16u + 2u), y = (float)((q / GRID_COLS) * 16u + 2u);
        uint32_t c = q * 4u >= 4096u ? COL_HIGH : COL_LOW;
        vb_vertex(q * 4u + 0u, x, y, c);
        vb_vertex(q * 4u + 1u, x + 12.0f, y, c);
        vb_vertex(q * 4u + 2u, x + 12.0f, y + 12.0f, c);
        vb_vertex(q * 4u + 3u, x, y + 12.0f, c);
    }
    vb_arrays();
    M(0x17FC, 8);                          /* BEGIN_END: QUADS */
    for (i = 0; i < GRID_QUADS * 4u; i += 2)
        M(0x1800, i | ((i + 1u) << 16));   /* ARRAY_ELEMENT16 */
    M(0x17FC, 0);
}

/* Five triangles, fifteen indices: two rectangles of two triangles each
 * and a degenerate one between them, so the count is odd and every visible
 * edge is axis-aligned (the paths agree exactly only there). Seven
 * ARRAY_ELEMENT16 words, then the fifteenth index as ARRAY_ELEMENT32, as
 * the XDK sends an odd count. Without it the green rectangle loses its
 * bottom-left half. */
static void scene_elem32(void)
{
    static const uint16_t list[15] = {0, 1, 2, 0, 2, 3, 4, 4, 4, 5, 6, 7, 5, 7, 8};
    uint32_t k;

    vb_vertex(0, 100, 280, 0xFFE02020u);   /* red rectangle */
    vb_vertex(1, 220, 280, 0xFFE02020u);
    vb_vertex(2, 220, 380, 0xFFE02020u);
    vb_vertex(3, 100, 380, 0xFFE02020u);
    vb_vertex(4, 300, 300, 0xFFE02020u);   /* the degenerate triangle */
    vb_vertex(5, 450, 280, COL_TRI);       /* green rectangle */
    vb_vertex(6, 570, 280, COL_TRI);
    vb_vertex(7, 570, 380, COL_TRI);
    vb_vertex(8, 450, 380, COL_TRI);
    vb_arrays();
    M(0x17FC, 5);                          /* BEGIN_END: TRIANGLES */
    for (k = 0; k < 14; k += 2)
        M(0x1800, list[k] | ((uint32_t)list[k + 1] << 16));
    M(0x1808, list[14]);                   /* ARRAY_ELEMENT32 */
    M(0x17FC, 0);
}

static void stage0_checker(void)
{
    M(0x1B00, TEX_GUEST);                  /* TEXTURE_OFFSET(0) */
    M(0x1B04, (0x06u << 8) | (TEX_LOG2 << 20) | (TEX_LOG2 << 24)
              | (1u << 4) | (1u << 3) | (2u << 0));    /* A8R8G8B8, 2D, 64x64 */
    M(0x1B08, 0x00000101u);                /* wrap u, wrap v */
    M(0x1B0C, 0x40000000u);                /* CONTROL0: enable */
}

/* One scene into the surface at `buf`, then the flip. */
static void scene(int sc, uint32_t buf, uint32_t other)
{
    /* One colour per quad: the CPU rasteriser's screen-space path shades
     * flat (the first vertex's colour), so a Gouraud quad would measure the
     * reference, not the backend. */
    static const uint32_t solid[4] = {0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u};
    static const uint32_t white[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    int a;

    identity_composite();
    M(0x0200, W << 16);                    /* SURFACE_CLIP_HORIZONTAL */
    M(0x0204, H << 16);                    /* SURFACE_CLIP_VERTICAL   */
    M(0x0208, 0x00000128u);                /* SURFACE_FORMAT: A8R8G8B8, Z24S8 */
    M(0x020C, W * 4u);                     /* SURFACE_PITCH           */
    M(0x0210, buf);                        /* SURFACE_COLOR_OFFSET    */
    M(0x0214, 0x02400000u);                /* SURFACE_ZETA_OFFSET     */
    M(0x1D90, 0xFF603010u);                /* COLOR_CLEAR_VALUE       */
    M(0x1D94, 0xF0);                       /* CLEAR_SURFACE: colour   */
    M(0x0304, 0);                          /* BLEND_ENABLE off        */
    M(0x1B0C, 0);                          /* stage 0 off */
    for (a = 0; a < 16; a++)               /* VERTEX_DATA_ARRAY_FORMAT */
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);

    if (sc == SC_BIGIDX || sc == SC_ELEM32) {
        if (sc == SC_BIGIDX)
            scene_bigidx();
        else
            scene_elem32();
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        M(0x0210, other);
        M(0x0130, 0);
        return;
    }

    quad_uv(80.0f, 120.0f, 240.0f, 360.0f, solid, NULL);
    /* Fractional edges: a half-pixel offset in either rasteriser (pixel
     * centres at .5, the top-left rule) moves a whole row or column here. */
    {
        static const uint32_t green[4] = {0xFF00C040u, 0xFF00C040u, 0xFF00C040u, 0xFF00C040u};
        quad_uv(80.3f, 380.5f, 239.6f, 460.4f, green, NULL);
    }

    if (sc >= SC_CHECKER) {
        /* Off by TIE of a texel: from 0, every 45th pixel centre lies on a
         * texel's edge and either texel is right there (the CPU path and the
         * cards differed in just those rows and columns). */
#define TIE (10.5f / 45.0f)
        static const float o = TIE / (float)(1 << TEX_LOG2);
        const float uv[4][2] = {{o, o}, {2 + o, o}, {2 + o, 2 + o}, {o, 2 + o}};
        stage0_checker();
        M(0x1760 + 4 * 9, 0x22u);          /* attr9: float2 */
        quad_uv(440.0f, 40.0f, 620.0f, 220.0f, white, uv);
    }
    if (sc >= SC_YUY2) {
        static const float uv[4][2] = {{TIE, TIE}, {64 + TIE, TIE}, {64 + TIE, 32 + TIE},
                                       {TIE, 32 + TIE}};
        M(0x1B00, TEX_GUEST + (4u << (2 * TEX_LOG2)));
        M(0x1B04, (0x24u << 8) | (1u << 4) | (2u << 0)); /* LC_CR8YB8CB8YA8 */
        M(0x1B08, 0x00000303u);            /* clamp */
        M(0x1B0C, 0x40000000u);
        M(0x1B10, 128u << 16);             /* CONTROL1: pitch */
        M(0x1B1C, (64u << 16) | 32u);      /* IMAGE_RECT */
        M(0x1760 + 4 * 9, 0x22u);
        /* CONTROL0 COLOR_SPACE_CONVERT 1, as D3DRS_YUVENABLE sets it: the
         * texels are sampled raw and the conversion follows the final
         * combiner (nv2a_csc_mode), on the CPU path and the backend alike. */
        M(0x0290, 1u << 28);
        quad_uv(440.0f, 260.0f, 620.0f, 350.0f, white, uv);
        M(0x0290, 0);
    }
    if (sc >= SC_BLEND) {
        /* A half-transparent quad (alpha 0x80) across the solid quad and
         * the background; untextured. */
        static const uint32_t c[4] = {0x8000FFFFu, 0x8000FFFFu, 0x8000FFFFu, 0x8000FFFFu};
        M(0x1B0C, 0);
        M(0x1760 + 4 * 9, 0x02u);
        M(0x0304, 1);                      /* BLEND_ENABLE */
        M(0x0344, 0x0302);                 /* SFACTOR: SRC_ALPHA */
        M(0x0348, 0x0303);                 /* DFACTOR: ONE_MINUS_SRC_ALPHA */
        M(0x0350, 0x8006);                 /* EQUATION: ADD */
        quad_uv(160.0f, 200.0f, 400.0f, 300.0f, c, NULL);
        M(0x0304, 0);
    }
    M(0x1760 + 4 * 9, 0x02u);
    M(0x1B0C, 0);

    M(0x0210, other);                      /* next buffer, as the XDK does */
    M(0x0130, 0);                          /* FLIP_STALL */
}

static void write_bmp(const char *path, const uint32_t *px)
{
    uint32_t row = W * 3, filesz = 54 + row * H, y, x;
    uint8_t hdr[54];
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54; hdr[14] = 40;
    { uint32_t w = W, h = H; memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4); }
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, sizeof hdr, f);
    for (y = H; y-- > 0; )
        for (x = 0; x < W; x++) {
            uint32_t v = px[y * W + x];
            uint8_t bgr[3] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16)};
            fwrite(bgr, 1, 3, f);
        }
    fclose(f);
}

/* Run scene sc with backend b; its frame into out (W*H X8R8G8B8). The
 * surface is filled with a pattern first, so a backend that writes nothing
 * back cannot pass on the CPU path's leftovers. */
static int run(const struct nv2a_pb_backend *b, int sc, uint32_t *out, int k)
{
    uint32_t buf = (k & 1) ? BUF1 : BUF0, other = (k & 1) ? BUF0 : BUF1, i;
    uint32_t *g = (uint32_t *)guest(buf);
    const struct nv2a_pb_present *p;

    for (i = 0; i < W * H; i++)
        g[i] = 0xFFFF00FFu;
    nv2a_pb_set_backend(b);
    scene(sc, buf, other);
    p = nv2a_pb_present_state();
    if (p->offset != buf) {
        fprintf(stderr, "[backend-smoke] %s: flip presented 0x%08X, drew 0x%08X\n",
                s_scene_name[sc], p->offset, buf);
        return 0;
    }
    if (b->sync_guest)
        b->sync_guest(p->offset, p->pitch, p->w, p->h);
    memcpy(out, g, W * H * 4);
    return 1;
}

static int compare(const char *name, const uint32_t *a, const uint32_t *b)
{
    const int tol = 8;
    uint64_t sum[3] = {0, 0, 0};
    uint32_t bad = 0, i, maxd[3] = {0, 0, 0};
    double mae[3], bad_frac;
    int c, ok;

    for (i = 0; i < W * H; i++) {
        int off = 0;
        for (c = 0; c < 3; c++) {
            int d = (int)((a[i] >> (8 * c)) & 0xFF) - (int)((b[i] >> (8 * c)) & 0xFF);
            if (d < 0) d = -d;
            sum[c] += (uint64_t)d;
            if ((uint32_t)d > maxd[c]) maxd[c] = (uint32_t)d;
            if (d > tol) off = 1;
        }
        bad += (uint32_t)off;
    }
    for (c = 0; c < 3; c++)
        mae[c] = (double)sum[c] / (double)(W * H);
    bad_frac = (double)bad / (double)(W * H);
    ok = maxd[0] == 0 && maxd[1] == 0 && maxd[2] == 0;   /* exact */
    fprintf(stderr, "[backend-smoke] %-10s %s: mae b/g/r %.3f/%.3f/%.3f max %u/%u/%u"
            " bad %.4f%% at tol %d (exact match required)\n", name,
            ok ? "PASS" : "FAIL", mae[0], mae[1], mae[2], maxd[0], maxd[1], maxd[2],
            100.0 * bad_frac, tol);
    return ok;
}

#ifdef HAVE_GPU
static int all_pattern(const uint32_t *g)
{
    uint32_t i;
    for (i = 0; i < W * H; i++)
        if (g[i] != 0xFFFF00FFu)
            return 0;
    return 1;
}

static int check(int ok, const char *what)
{
    fprintf(stderr, "[backend-smoke] write-back: %-58s %s\n", what, ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

/* The write-back on demand (metal-zero-copy-present), with clear_quad. `ref`
 * is the CPU rasteriser's clear_quad frame. Returns the failures. */
static int writeback_cases(const struct nv2a_pb_backend *b, const uint32_t *ref,
                           uint32_t *tmp)
{
    const struct nv2a_pb_present *p;
    uint32_t *g;
    uint64_t n0;
    int f = 0;
    uint32_t i;

    nv2a_pb_set_backend(b);

    /* lazy: the flip leaves guest memory alone. */
    g = (uint32_t *)guest(BUF0);
    for (i = 0; i < W * H; i++)
        g[i] = 0xFFFF00FFu;
    n0 = nv2a_pb_metal_writebacks();
    scene(SC_CLEAR_QUAD, BUF0, BUF1);
    p = nv2a_pb_present_state();
    f += check(all_pattern(g) && nv2a_pb_metal_writebacks() == n0,
               "lazy flip: guest untouched, no write-back");
    b->sync_guest(p->offset, p->pitch, p->w, p->h);
    f += check(!memcmp(g, ref, W * H * 4) && nv2a_pb_metal_writebacks() == n0 + 1,
               "sync_guest: the CPU frame, one write-back");
    b->sync_guest(p->offset, p->pitch, p->w, p->h);
    f += check(nv2a_pb_metal_writebacks() == n0 + 1, "sync_guest again: clean, no write-back");

    /* always: written at the flip, before any sync. */
    recomp_env_set(G.wb_key, "always");
    for (i = 0; i < W * H; i++)
        g[i] = 0xFFFF00FFu;
    scene(SC_CLEAR_QUAD, BUF0, BUF1);
    f += check(!memcmp(g, ref, W * H * 4), "metal_writeback=always: the CPU frame at the flip");
    recomp_env_set(G.wb_key, NULL);

    /* render.scale 2 on a new target: the box filter of the host pixels. */
    {
        struct nv2a_host_opts o;
        const uint8_t *hp;
        uint32_t hw = 0, hh = 0;
        memset(&o, 0, sizeof o);
        o.render_scale = 2;
        nv2a_host_opts_set(&o);
        g = (uint32_t *)guest(BUF2);
        for (i = 0; i < W * H; i++)
            g[i] = 0xFFFF00FFu;
        scene(SC_CLEAR_QUAD, BUF2, BUF0);
        p = nv2a_pb_present_state();
        n0 = nv2a_pb_metal_writebacks();
        b->sync_guest(p->offset, p->pitch, p->w, p->h);
        hp = nv2a_pb_metal_host_pixels(BUF2, &hw, &hh);
        if (hp && hw == 2 * W && hh == 2 * H)
            nv2a_downscale_box32(hp, hw * 4u, W, H, 2, (uint8_t *)tmp, W * 4u);
        f += check(hp && hw == 2 * W && !memcmp(g, tmp, W * H * 4)
                   && nv2a_pb_metal_writebacks() == n0 + 1,
                   "render.scale 2: the box-filtered host pixels");
        memset(&o, 0, sizeof o);
        nv2a_host_opts_set(&o);
    }
    nv2a_pb_set_backend(NULL);
    return f;
}

/* A 32-bit surface at buf, w x h, pitch w * 4; with `clear`, cleared to argb. */
static void surf(uint32_t buf, uint32_t w, uint32_t h, int clear, uint32_t argb)
{
    identity_composite();
    M(0x0200, w << 16);
    M(0x0204, h << 16);
    M(0x0208, 0x00000128u);
    M(0x020C, w * 4u);
    M(0x0210, buf);
    M(0x0214, 0x02400000u);
    M(0x0304, 0);
    M(0x1B0C, 0);
    if (clear) {
        M(0x1D90, argb);
        M(0x1D94, 0xF0);
    }
}

/* The present surface drawn, then the flip: the flip count is what tells a
 * target drawn now from one drawn before. */
static void flip_buf0(void)
{
    surf(BUF0, W, H, 1, 0xFF000000u);
    M(0x0210, BUF1);
    M(0x0130, 0);
}

static uint32_t px_at(uint32_t buf, uint32_t pitch, uint32_t x, uint32_t y)
{
    return *(const uint32_t *)(guest(buf) + y * pitch + x * 4u) | 0xFF000000u;
}

/* BUF0 with a quad at (100,100)-(164,164) sampling the 64x64 linear
 * A8R8G8B8 texture at tex, then the flip; returns the quad's centre. */
static uint32_t sample_rtt(const struct nv2a_pb_backend *b, uint32_t tex)
{
    static const uint32_t white[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    static const float uv[4][2] = {{0, 0}, {64, 0}, {64, 64}, {0, 64}};
    const struct nv2a_pb_present *p;
    int a;

    surf(BUF0, W, H, 1, 0xFF0000FFu);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : a == 9 ? 0x22u : 0x02u);
    M(0x1B00, tex);
    M(0x1B04, (0x12u << 8) | (1u << 4) | (2u << 0));   /* linear A8R8G8B8 */
    M(0x1B08, 0x00000303u);
    M(0x1B0C, 0x40000000u);
    M(0x1B10, 256u << 16);
    M(0x1B1C, (64u << 16) | 64u);
    quad_uv(100.0f, 100.0f, 164.0f, 164.0f, white, uv);
    M(0x1B0C, 0);
    M(0x1760 + 4 * 9, 0x02u);
    M(0x0210, BUF1);
    M(0x0130, 0);
    p = nv2a_pb_present_state();
    b->sync_guest(p->offset, p->pitch, p->w, p->h);
    return px_at(BUF0, W * 4u, 132, 132);
}

/* Render-target ownership. Returns the failures. */
static int alias_cases(const struct nv2a_pb_backend *b)
{
    uint64_t n0;
    uint32_t i, c;
    int f = 0;

    nv2a_pb_set_backend(b);

    /* Drawn red, then the title writes green over its memory: the texture
     * is the green, and the red is never written back over it. */
    surf(RTT0, 64, 64, 1, 0xFFFF0000u);
    flip_buf0();
    for (i = 0; i < 64 * 64; i++)
        ((uint32_t *)guest(RTT0))[i] = 0xFF00FF00u;
    n0 = nv2a_pb_metal_writebacks();
    c = sample_rtt(b, RTT0);
    f += check(c == 0xFF00FF00u && px_at(RTT0, 256, 10, 10) == 0xFF00FF00u
               && nv2a_pb_metal_writebacks() == n0 + 1,
               "rewritten target: the title's texels, no write-back");

    /* Drawn red and left alone: render-to-texture as before. */
    surf(RTT1, 64, 64, 1, 0xFFFF0000u);
    flip_buf0();
    c = sample_rtt(b, RTT1);
    f += check(c == 0xFFFF0000u, "untouched target: its rendered image");

    /* A 64x32 target over the lower half of the dirty RTT1: RTT1 is written
     * back first, so the new target's seed is the red RTT1 drew. */
    surf(RTT1, 64, 64, 1, 0xFF00FFFFu);   /* dirty again, cyan, memory still red */
    n0 = nv2a_pb_metal_writebacks();
    {
        static const uint32_t blue[4] = {0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu};
        int a;
        surf(RTT1 + 32u * 256u, 64, 32, 0, 0);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        quad_uv(0.0f, 0.0f, 8.0f, 8.0f, blue, NULL);
    }
    flip_buf0();
    b->sync_guest(RTT1 + 32u * 256u, 256, 64, 32);
    f += check(px_at(RTT1, 256, 10, 10) == 0xFF00FFFFu
               && px_at(RTT1 + 32u * 256u, 256, 40, 20) == 0xFF00FFFFu
               && px_at(RTT1 + 32u * 256u, 256, 2, 2) == 0xFF0000FFu
               && nv2a_pb_metal_writebacks() == n0 + 2,
               "overlapping target: the old one written back, then seeded");

    /* Drawn red over green memory, then 40 other off-screen targets drawn
     * (more than the backend keeps): the texture is still the red. Burnout
     * 3 draws 14 targets a frame; with 8 slots its blur passes sampled
     * evicted targets and got the bytes from before (BO-47). */
    for (i = 0; i < 64 * 64; i++)
        ((uint32_t *)guest(RTT2))[i] = 0xFF00FF00u;
    surf(RTT2, 64, 64, 1, 0xFFFF0000u);
    for (i = 0; i < 40; i++)
        surf(RTT2 + 0x4000u * (i + 1), 64, 64, 1, 0xFF000080u + i);
    c = sample_rtt(b, RTT2);
    if (c != 0xFFFF0000u)
        fprintf(stderr, "[backend-smoke] target past 40 others: got 0x%08X\n", c);
    f += check(c == 0xFFFF0000u, "target past 40 others: its rendered image");
    nv2a_pb_set_backend(NULL);
    return f;
}

#endif

/* ---- clip extents (metal-present-mirror) ------------------------------------ */

#define PATTERN 0xFFFF00FFu

/* A 32-bit surface at buf with a w x h clip and the 640-pixel pitch every
 * clip case keeps (another pitch is another surface). */
static void surf_clip(uint32_t buf, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    identity_composite();
    M(0x0200, (w << 16) | x);
    M(0x0204, (h << 16) | y);
    M(0x0208, 0x00000128u);
    M(0x020C, W * 4u);
    M(0x0210, buf);
    M(0x0214, 0x02400000u);
    M(0x0304, 0);
    M(0x1B0C, 0);
}

static void clear_to(uint32_t argb)
{
    M(0x1D90, argb);
    M(0x1D94, 0xF0);
}

/* SET_CLEAR_RECT (x0, y0)-(x1, y1), both inclusive. */
static void clear_rect(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
{
    M(0x1D98, (x1 << 16) | x0);
    M(0x1D9C, (y1 << 16) | y0);
}

enum { CC_CLIP, CC_RECT, CC_GROW, CC_GROW2, CC_DRAW };

static void clip_stream(int cc)
{
    switch (cc) {
    case CC_CLIP:   /* red over 640x480, then a 160x120 clip at (100,100) blue */
        surf_clip(BUF0, 0, 0, W, H);
        clear_to(0xFFFF0000u);
        surf_clip(BUF0, 100, 100, 160, 120);
        clear_to(0xFF0000FFu);
        break;
    case CC_RECT:   /* red, then the whole clip with a clear rect, green */
        surf_clip(BUF0, 0, 0, W, H);
        clear_to(0xFFFF0000u);
        clear_rect(300, 300, 339, 339);
        clear_to(0xFF00FF00u);
        clear_rect(0, 0, W - 1, H - 1);
        break;
    case CC_DRAW: { /* red over 640x480, then a 640x448 clip at y 16 and a
                     * blue quad over the whole surface: the clip is a
                     * scissor (xemu glScissor), the bands keep their red */
        static const uint32_t blue[4] = {0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu, 0xFF0000FFu};
        int a;
        surf_clip(BUF0, 0, 0, W, H);
        clear_to(0xFFFF0000u);
        surf_clip(BUF0, 0, 16, W, 448);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        quad_uv(0.0f, 0.0f, (float)W, (float)H, blue, NULL);
        break;
    }
    default: {      /* 320x240 red, then 640x480 with its lower right green */
        uint32_t buf = cc == CC_GROW ? BUF3 : BUF4;
        surf_clip(buf, 0, 0, 320, 240);
        clear_to(0xFFFF0000u);
        surf_clip(buf, 0, 0, W, H);
        clear_rect(320, 240, W - 1, H - 1);
        clear_to(0xFF00FF00u);
        clear_rect(0, 0, W - 1, H - 1);
        break;
    }
    }
}

static void fill(uint32_t buf, uint32_t argb)
{
    uint32_t *g = (uint32_t *)guest(buf), i;
    for (i = 0; i < W * H; i++)
        g[i] = argb;
}

/* The pixels each clip case must show, on both paths. */
/* The clear rect's (339,339) and (340,339) pin its inclusive max edge. */
static const struct probe s_clip_probe[5][6] = {
    {{50, 50, 0xFFFF0000u}, {150, 150, 0xFF0000FFu}, {300, 300, 0xFFFF0000u}, {0}},
    {{320, 320, 0xFF00FF00u}, {350, 350, 0xFFFF0000u}, {299, 320, 0xFFFF0000u},
     {339, 339, 0xFF00FF00u}, {340, 339, 0xFFFF0000u}, {0}},
    {{100, 100, 0xFFFF0000u}, {400, 300, 0xFF00FF00u}, {400, 100, PATTERN}, {100, 300, PATTERN}},
    {{100, 100, 0xFFFF0000u}, {400, 300, 0xFF00FF00u}, {400, 100, PATTERN}, {100, 300, PATTERN}},
    {{100, 15, 0xFFFF0000u}, {100, 16, 0xFF0000FFu}, {100, 463, 0xFF0000FFu},
     {100, 464, 0xFFFF0000u}, {0}},
};
static const char *const s_clip_name[5] = {"clip clear", "clear rect", "grow", "grow x2",
                                           "clip draw"};

static int clip_probes(int cc, const char *path, const uint32_t *px)
{
    int k, ok = 1;
    for (k = 0; k < 6 && s_clip_probe[cc][k].argb; k++) {
        const struct probe *p = &s_clip_probe[cc][k];
        uint32_t got = px[p->y * W + p->x] | 0xFF000000u;
        int hit = got == p->argb;
        fprintf(stderr, "[backend-smoke] %-10s %s pixel (%u,%u) 0x%08X want 0x%08X %s\n",
                s_clip_name[cc], path, p->x, p->y, got, p->argb, hit ? "PASS" : "FAIL");
        ok &= hit;
    }
    return ok;
}

/* The CPU halves of the clip clear and clear rect cases, before the backend
 * check: the CPU path's clear box (nv2a_clear_box) needs no GPU, so a Mac run
 * without the Metal backend still checks it. On a Metal run clip_cases
 * repeats them. Proton never builds this test; its check is
 * d3d11_backend_smoke's cpu_clip_cases. Returns the failures. */
static int clip_cpu_cases(void)
{
    static uint32_t px[W * H];
    int cc, f = 0;

    nv2a_pb_set_backend(nv2a_pb_cpu_backend());
    for (cc = CC_CLIP; cc <= CC_RECT; cc++) {
        fill(BUF0, PATTERN);
        clip_stream(cc);
        memcpy(px, guest(BUF0), W * H * 4);
        f += !clip_probes(cc, "cpu", px);
    }
    surf_clip(BUF0, 0, 0, W, H);
    nv2a_pb_set_backend(NULL);
    return f;
}

/* far quad (BO-43): a vertex-program quad at z = zmax, tilted so its edges
 * cross pixels at every fraction, depth-tested LEQUAL against a depth
 * cleared to 0xFFFFFF with depth writes off -- Burnout 3's XMV movie quad.
 * The NV2A compares integer depth, so every pixel the quad covers passes.
 * The CPU rasteriser used to weight the three vertex depths separately and
 * land an ulp above 1.0 on a regular grid of pixels, which failed the test
 * and left the clear colour there: black dots over every movie. Counted in
 * an inner box well inside all four edges. Returns the failures. */
static void far_vertex(float x, float y, uint32_t argb)
{
    M(0x1818, f2u(x));
    M(0x1818, f2u(y));
    M(0x1818, f2u(16777215.0f));
    M(0x1818, f2u(0.1f));
    M(0x1818, argb);
}

/* frames in flight (BO-57, Metal): eight frames into BUF0/BUF1 in turn,
 * each 1200 quads of its own colour from vertex arrays (a ring's worth of
 * vertices a frame) and a flip that does not wait. Then each buffer, read
 * back, holds its last frame's colour in every quad: a slot reused before
 * its frame finished would have fed the GPU the next frame's vertices.
 * Returns the failures. */
static int inflight_case(const struct nv2a_pb_backend *b)
{
    static const uint32_t col[8] = {0xFFE02020u, 0xFF20E020u, 0xFF2020E0u, 0xFFE0E020u,
                                    0xFF20E0E0u, 0xFFE020E0u, 0xFF808080u, 0xFFFFFFFFu};
    int k, bad = 0;
    uint32_t q, i;

    nv2a_pb_set_backend(b);
    for (k = 0; k < 8; k++) {
        uint32_t buf = (k & 1) ? BUF1 : BUF0;
        surf(buf, W, H, 1, 0xFF000000u);
        for (q = 0; q < GRID_QUADS; q++) {
            float x = (float)((q % GRID_COLS) * 16u + 2u), y = (float)((q / GRID_COLS) * 16u + 2u);
            vb_vertex(q * 4u + 0u, x, y, col[k]);
            vb_vertex(q * 4u + 1u, x + 12.0f, y, col[k]);
            vb_vertex(q * 4u + 2u, x + 12.0f, y + 12.0f, col[k]);
            vb_vertex(q * 4u + 3u, x, y + 12.0f, col[k]);
        }
        vb_arrays();
        M(0x17FC, 8);                          /* BEGIN_END: QUADS */
        for (i = 0; i < GRID_QUADS * 4u; i += 2)
            M(0x1800, i | ((i + 1u) << 16));
        M(0x17FC, 0);
        M(0x0210, (k & 1) ? BUF0 : BUF1);
        M(0x012C, 0);                          /* FLIP_INCREMENT_WRITE */
        M(0x0130, 0);                          /* FLIP_STALL */
    }
    for (k = 6; k < 8; k++) {
        uint32_t buf = (k & 1) ? BUF1 : BUF0;
        b->sync_guest(buf, W * 4u, W, H);
        for (q = 0; q < GRID_QUADS; q += 37)
            bad += px_at(buf, W * 4u, (q % GRID_COLS) * 16u + 8u, (q / GRID_COLS) * 16u + 8u)
                   != col[k];
    }
    for (i = 0; i < 16; i++)
        M(0x1760 + 4 * i, i == 0 ? 0x42u : i == 3 ? 0x40u : 0x02u);
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] frames in flight: %d quads off their frame's colour %s\n",
            bad, bad ? "FAIL" : "PASS");
    return bad != 0;
}

/* polygon offset (BO-10, Metal): a red quad at z 8e6 written LEQUAL, then
 * a blue one at the same z tested LESS with POLY_OFFSET_FILL and bias -64
 * (depth units): the offset pulls it in front, so it draws; without the
 * offset it is equal and fails. Pre-transformed quads (vs_pass). The CPU
 * path does not apply polygon offset yet. Returns the failures. */
static void z_vertex(float x, float y, float z, uint32_t argb)
{
    M(0x1818, f2u(x));
    M(0x1818, f2u(y));
    M(0x1818, f2u(z));
    M(0x1818, f2u(1.0f));
    M(0x1818, argb);
}

/* swizzled target (BO-24, Metal): a 64x64 surface of format type 2 cleared
 * blue with a red quad over its top left, then written back: the guest
 * bytes are the CPU path's, Z order and all. Returns the failures. */
static void swz_stream(void)
{
    static const uint32_t red[4] = {0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u};
    int a;
    M(0x0200, 64u << 16);
    M(0x0204, 64u << 16);
    M(0x0208, 0x06060228u);                /* A8R8G8B8, swizzled, 64x64 */
    M(0x020C, 256u);
    M(0x0210, RTT2);
    M(0x0214, 0x02400000u);
    M(0x0304, 0);
    M(0x1B0C, 0);
    M(0x1D90, 0xFF0000FFu);
    M(0x1D94, 0xF0);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    quad_uv(0.0f, 0.0f, 24.0f, 40.0f, red, NULL);
}

static int swizzled_case(const struct nv2a_pb_backend *b)
{
    static uint8_t cpu[64 * 64 * 4];
    int diff = 0, i;

    memset(guest(RTT2), 0x55, sizeof cpu);
    nv2a_pb_set_backend(nv2a_pb_cpu_backend());
    swz_stream();
    memcpy(cpu, guest(RTT2), sizeof cpu);
    memset(guest(RTT2), 0x55, sizeof cpu);
    nv2a_pb_set_backend(b);
    swz_stream();
    b->sync_guest(RTT2, 256, 64, 64);
    for (i = 0; i < 64 * 64; i++)
        diff += (((const uint32_t *)guest(RTT2))[i] | 0xFF000000u)
                != (((const uint32_t *)cpu)[i] | 0xFF000000u);
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    fprintf(stderr, "[backend-smoke] swizzled target: %d of 4096 texels differ from the"
            " CPU path's %s\n", diff, diff ? "FAIL" : "PASS");
    return diff != 0;
}

/* DXT as BC (RECOMP_DEBUG=tex_bc): a 64x64 DXT1, DXT3 and DXT5 texture of
 * random blocks with its seven levels (down to 2x2 and 1x1, each one block),
 * drawn by the backend with tex_bc=0 (decoded on the CPU, BGRA8) and
 * tex_bc=1 (the guest's blocks as BC1/2/3): magnified x4 nearest and
 * bilinear, and minified to 32..1 pixels nearest-of-nearest-level, so every
 * level is sampled. The two frames must agree within the BC decode
 * tolerance (D3D10's, which Vulkan's BC formats follow: the endpoints
 * exact, the interpolated colours within a few steps of 255). Returns the
 * frames' largest channel difference in *maxd. */
#define TEX_DXT 0x02A00000u

static void dxt_fill(uint32_t fmt, uint32_t seed)
{
    uint32_t bb = fmt == 0x0C ? 8u : 16u, n = 0, l, i, x = seed * 2654435761u + 1u;
    uint8_t *p = guest(TEX_DXT);
    for (l = 0; l < 7; l++) {
        uint32_t d = 64u >> l;
        n += ((d + 3u) / 4u) * ((d + 3u) / 4u) * bb;
    }
    for (i = 0; i < n; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        p[i] = (uint8_t)x;
    }
}

static void dxt_stream(uint32_t fmt, uint32_t buf)
{
    static const uint32_t white[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    static const float uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    static const float sz[6] = {32, 16, 8, 4, 2, 1};
    float x = 0.0f;
    int k;

    surf(buf, W, H, 1, 0xFF603010u);
    M(0x1B00, TEX_DXT);                     /* TEXTURE_OFFSET(0) */
    M(0x1B04, (fmt << 8) | (6u << 20) | (6u << 24) | (7u << 16)
              | (2u << 4) | (1u << 3) | (2u << 0));     /* 64x64, 7 levels, 2D */
    M(0x1B08, 0x00000303u);                 /* clamp */
    M(0x1B0C, 0x40000000u | (0xFFFu << 6)); /* enabled, LOD max 15.99 */
    M(0x1760 + 4 * 9, 0x22u);               /* attr9: float2 */
    M(0x1B14, 0x01010000u);                 /* MAG nearest, MIN nearest */
    quad_uv(0.0f, 0.0f, 256.0f, 256.0f, white, uv);
    M(0x1B14, 0x02020000u);                 /* MAG and MIN linear */
    quad_uv(264.0f, 0.0f, 520.0f, 256.0f, white, uv);
    M(0x1B14, 0x01030000u);                 /* MIN nearest of the nearest level */
    for (k = 0; k < 6; k++) {
        quad_uv(x, 300.0f, x + sz[k], 300.0f + sz[k], white, uv);
        x += sz[k] + 8.0f;
    }
    M(0x1760 + 4 * 9, 0x02u);
    M(0x1B0C, 0);
    M(0x0210, buf == BUF0 ? BUF1 : BUF0);
    M(0x0130, 0);                           /* FLIP_STALL */
}

static int dxt_case(const struct nv2a_pb_backend *b, const char *dump, uint32_t *maxd_out)
{
    static const uint32_t fmts[3] = {0x0C, 0x0E, 0x0F};
    uint32_t *f0 = (uint32_t *)malloc(W * H * 4), *f1 = (uint32_t *)malloc(W * H * 4);
    uint32_t maxd = 0, i, f;
    int fails = 0, run_i;

    if (!f0 || !f1)
        return 1;
    for (f = 0; f < 3; f++) {
        uint32_t fm = 0, nd = 0, seed;
        for (seed = 1; seed <= 4; seed++) {
            dxt_fill(fmts[f], seed + 10u * f);
            for (run_i = 0; run_i < 2; run_i++) {
                uint32_t *dst = run_i ? f1 : f0;
                recomp_env_set(RENV_TEX_BC, run_i ? "1" : "0");
                for (i = 0; i < W * H; i++)
                    ((uint32_t *)guest(BUF0))[i] = 0xFFFF00FFu;
                nv2a_pb_set_backend(b);
                dxt_stream(fmts[f], BUF0);
                b->sync_guest(BUF0, W * 4u, W, H);
                memcpy(dst, guest(BUF0), W * H * 4);
            }
            if (dump && seed == 1) {
                char path[512];
                snprintf(path, sizeof path, "%sdxt%02X_decoded.bmp", dump, fmts[f]);
                write_bmp(path, f0);
                snprintf(path, sizeof path, "%sdxt%02X_bc.bmp", dump, fmts[f]);
                write_bmp(path, f1);
            }
            for (i = 0; i < W * H; i++) {
                int c, any = 0;
                for (c = 0; c < 4; c++) {
                    int d = (int)((f0[i] >> (8 * c)) & 0xFF) - (int)((f1[i] >> (8 * c)) & 0xFF);
                    if (d < 0) d = -d;
                    if ((uint32_t)d > fm) fm = (uint32_t)d;
                    any |= d != 0;
                }
                nd += (uint32_t)any;
            }
        }
        /* Nothing drawn would pass as identical: the quad's corner must
         * not be the clear colour nor the fill on both. */
        if ((f0[W * 128 + 128] & 0xFFFFFFu) == 0x603010u && (f0[W * 129 + 128] & 0xFFFFFFu) == 0x603010u)
            fails++;
        fprintf(stderr, "[backend-smoke] dxt fmt %02X as BC: %u of %u pixels differ from the"
                " decoded upload, by at most %u\n", fmts[f], nd, 4u * W * H, fm);
        if (fm > maxd)
            maxd = fm;
    }
    recomp_env_set(RENV_TEX_BC, NULL);
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    free(f0);
    free(f1);
    *maxd_out = maxd;
    return fails;
}

/* Volume textures (PROJECT3D of a DIMENSIONALITY 3 texture): known boxes
 * drawn through a one-stage combiner that outputs texture 0, nearest
 * filtered, one quad per slice at r = the slice's centre; each texel's
 * pixels must hold that texel. A 4x4x4 A8R8G8B8 (swizzled in 3D), an 8x8x8
 * DXT1 whose blocks lie as xemu's s3tc_decompress_3d reads them (slices in
 * groups of four: block row, block column, slice), and the second level of
 * an 8x8x4 A8R8G8B8 (4x4x2) drawn minified. */
#define TEX_VOL 0x02B00000u

static uint32_t vol_a(uint32_t x, uint32_t y, uint32_t z)
{
    return 0xFF000000u | ((x * 64u + 32u) << 16) | ((y * 64u + 32u) << 8) | (z * 64u + 32u);
}

static uint16_t vol_dxt_c(uint32_t bx, uint32_t by, uint32_t z)
{
    return (uint16_t)(((bx * 20u + 4u) << 11) | ((by * 40u + 8u) << 5) | (z * 3u + 2u));
}

static uint32_t vol_dxt_argb(uint32_t bx, uint32_t by, uint32_t z)
{
    uint32_t c = vol_dxt_c(bx, by, z);
    return 0xFF000000u | (d3d8_expand_channel(c >> 11, 5) << 16)
         | (d3d8_expand_channel((c >> 5) & 0x3F, 6) << 8) | d3d8_expand_channel(c & 0x1F, 5);
}

static void vertex_uvw(float x, float y, float u, float v, float w)
{
    M(0x1818, f2u(x));
    M(0x1818, f2u(y));
    M(0x1818, f2u(0.0f));
    M(0x1818, f2u(1.0f));
    M(0x1818, 0xFFFFFFFFu);
    M(0x1818, f2u(u));
    M(0x1818, f2u(v));
    M(0x1818, f2u(w));
}

static void quad_uvw(float x0, float y0, float x1, float y1, float r)
{
    M(0x17FC, 8);                          /* BEGIN_END: QUADS */
    vertex_uvw(x0, y0, 0, 0, r);
    vertex_uvw(x1, y0, 1, 0, r);
    vertex_uvw(x1, y1, 1, 1, r);
    vertex_uvw(x0, y1, 0, 1, r);
    M(0x17FC, 0);
}

static void vol_stage(uint32_t off, uint32_t fmt, uint32_t lw, uint32_t ld, uint32_t levels,
                      uint32_t filter)
{
    M(0x1B00, off);
    M(0x1B04, (ld << 28) | (lw << 24) | (lw << 20) | (levels << 16) | (fmt << 8)
              | (3u << 4) | (1u << 3) | (2u << 0));    /* square, DIMENSIONALITY 3 */
    M(0x1B08, 0x00030303u);                /* clamp u, v and p */
    M(0x1B0C, 0x40000000u | (0xFFFu << 6));
    M(0x1B14, filter);
}

static void vol_stream(uint32_t buf)
{
    uint32_t x, y, z;
    surf(buf, W, H, 1, 0xFF603010u);
    /* One combiner stage: spare0 = texture 0 * 1, rgb and alpha; the final
     * combiner D = spare0, G = spare0's alpha. Stage 0 samples PROJECT3D. */
    M(0x1E60, 1);                          /* COMBINER_CONTROL: one stage */
    M(0x0AC0, 0x08200000u);                /* COLOR_ICW 0: A t0.rgb, B 1 */
    M(0x0260, 0x18200000u);                /* ALPHA_ICW 0: A t0.a, B 1 */
    M(0x1E40, 0x000000C0u);                /* COLOR_OCW 0: AB to spare0 */
    M(0x0AA0, 0x000000C0u);                /* ALPHA_OCW 0 */
    M(0x0288, 0x0000000Cu);                /* final: D spare0 */
    M(0x028C, 0x00001C00u);                /* final: G spare0.a */
    M(0x1E70, 2u);                         /* SHADER_STAGE_PROGRAM: stage 0 PROJECT3D */
    M(0x1760 + 4 * 9, 0x32u);              /* attr9: float3 */

    /* 4x4x4 A8R8G8B8 at TEX_VOL, a 64x64 quad per slice. */
    vol_stage(TEX_VOL, 0x06, 2, 2, 1, 0x01010000u);
    for (z = 0; z < 4; z++)
        quad_uvw(16.0f + z * 80.0f, 16.0f, 80.0f + z * 80.0f, 80.0f, (z + 0.5f) / 4.0f);
    /* 8x8x8 DXT1 at TEX_VOL + 0x1000, a 32x32 quad per slice. */
    vol_stage(TEX_VOL + 0x1000, 0x0C, 3, 3, 1, 0x01010000u);
    for (z = 0; z < 8; z++)
        quad_uvw(16.0f + z * 40.0f, 120.0f, 48.0f + z * 40.0f, 152.0f, (z + 0.5f) / 8.0f);
    /* 8x8x4 A8R8G8B8, two levels, at TEX_VOL + 0x2000: a 4x4 quad (two
     * texels a pixel: level 1, nearest of the nearest level) at r 0.25. */
    vol_stage(TEX_VOL + 0x2000, 0x06, 3, 2, 2, 0x01030000u);
    quad_uvw(16.0f, 200.0f, 20.0f, 204.0f, 0.25f);
    (void)x; (void)y;
    M(0x1E70, 0);
    M(0x1E60, 0);
    M(0x1760 + 4 * 9, 0x02u);
    M(0x1B0C, 0);
    M(0x0210, buf == BUF0 ? BUF1 : BUF0);
    M(0x0130, 0);
}

static int vol_case(const struct nv2a_pb_backend *b, const char *who)
{
    uint32_t *m = (uint32_t *)guest(TEX_VOL), x, y, z, bad = 0, n = 0, i;
    uint8_t *d = guest(TEX_VOL + 0x1000);
    const uint32_t *px = (const uint32_t *)guest(BUF0);

    for (z = 0; z < 4; z++)
        for (y = 0; y < 4; y++)
            for (x = 0; x < 4; x++)
                m[xbox_swizzle_offset_3d(x, y, z, 4, 4, 4)] = vol_a(x, y, z);
    {   /* DXT1, xemu's order: two groups of four slices */
        uint32_t z0, bx, by, s2;
        for (z0 = 0; z0 < 8; z0 += 4)
            for (by = 0; by < 2; by++)
                for (bx = 0; bx < 2; bx++)
                    for (s2 = 0; s2 < 4; s2++, d += 8) {
                        uint16_t c = vol_dxt_c(bx, by, z0 + s2);
                        d[0] = (uint8_t)c; d[1] = (uint8_t)(c >> 8);
                        d[2] = (uint8_t)c; d[3] = (uint8_t)(c >> 8);
                        d[4] = d[5] = d[6] = d[7] = 0;
                    }
    }
    {   /* 8x8x4 level 0 grey, level 1 (4x4x2) its own colours */
        uint32_t *l0 = (uint32_t *)guest(TEX_VOL + 0x2000), *l1 = l0 + 8 * 8 * 4;
        for (i = 0; i < 8 * 8 * 4; i++)
            l0[i] = 0xFF808080u;
        for (z = 0; z < 2; z++)
            for (y = 0; y < 4; y++)
                for (x = 0; x < 4; x++)
                    l1[xbox_swizzle_offset_3d(x, y, z, 4, 4, 2)] = 0xFF000000u | (x << 20) | (y << 12) | (z << 4) | 0x0F0F0Fu;
    }
    for (i = 0; i < W * H; i++)
        ((uint32_t *)guest(BUF0))[i] = 0xFFFF00FFu;
    nv2a_pb_set_backend(b);
    vol_stream(BUF0);
    b->sync_guest(BUF0, W * 4u, W, H);

#define VOL_PROBE(px_, py_, want_, what_) do { \
        uint32_t got_ = px[(py_) * W + (px_)]; n++; \
        if ((got_ & 0xFFFFFFu) != ((want_) & 0xFFFFFFu)) { \
            if (bad++ < 6) \
                fprintf(stderr, "[backend-smoke] volume %s: %s (%u,%u) 0x%08X want 0x%08X\n", \
                        who, what_, (unsigned)(px_), (unsigned)(py_), got_, (want_)); } } while (0)
    for (z = 0; z < 4; z++)
        for (y = 0; y < 4; y++)
            for (x = 0; x < 4; x++)
                VOL_PROBE(16 + z * 80 + x * 16 + 8, 16 + y * 16 + 8, vol_a(x, y, z), "A8R8G8B8 4x4x4");
    for (z = 0; z < 8; z++)
        for (y = 0; y < 2; y++)
            for (x = 0; x < 2; x++)
                VOL_PROBE(16 + z * 40 + x * 16 + 8, 120 + y * 16 + 8, vol_dxt_argb(x, y, z), "DXT1 8x8x8");
    /* Pixel (1, 1) of the 4x4 quad: s = t = 1.5 / 4 -> level 1 texel 1,
     * r 0.25 of 2 slices -> slice 0. */
    VOL_PROBE(17, 201, 0xFF000000u | (1u << 20) | (1u << 12) | 0x0F0F0Fu, "level 1");
#undef VOL_PROBE
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    fprintf(stderr, "[backend-smoke] volume %s: %u of %u probes off %s\n", who, bad, n,
            bad ? "FAIL" : "PASS");
    return bad != 0;
}

/* A 2D texture on a CUBEMAP stage (xemu #1622, PR #2472): the hardware
 * samples it at the direction's coordinates on its major axis's face, in
 * [-1, 1] (no bias to [0, 1]), xemu's turn of the faces: +X (-z, y), -X
 * (z, y), +Y (x, -z), -Y (x, z), +Z (x, y), -Z (-x, y), each over the
 * major axis's length; a zero direction reads texel (0, 0). A 4x4 swizzled
 * A8R8G8B8 texture, nearest, wrapped (so a negative coordinate reads from
 * the far side); one 32x32 quad per direction, the same direction at every
 * corner, each probed at its centre for the texel worked out by hand here.
 * Before, every path sampled it as 2D at (s, t). */
#define TEX_CUBE2D 0x02C00000u

static uint32_t cube2d_texel(uint32_t x, uint32_t y)
{
    return 0xFF000080u | ((x * 60u + 20u) << 16) | ((y * 60u + 20u) << 8);
}

static int cube2d_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const struct { float d[3]; uint32_t x, y; } c[8] = {
        { {  1.0f,  0.3f, -0.55f }, 2, 1 },   /* +X: (0.55, 0.3) */
        { { -1.0f,  0.6f,  0.3f  }, 1, 2 },   /* -X: (0.3, 0.6) */
        { {  0.3f,  1.0f,  0.6f  }, 1, 1 },   /* +Y: (0.3, -0.6), t wraps */
        { {  0.6f, -1.0f,  0.1f  }, 2, 0 },   /* -Y: (0.6, 0.1) */
        { {  0.1f,  0.6f,  1.0f  }, 0, 2 },   /* +Z: (0.1, 0.6) */
        { {  0.3f,  0.8f, -1.0f  }, 2, 3 },   /* -Z: (-0.3, 0.8), s wraps */
        { {  0.4f,  1.2f, -2.0f  }, 3, 2 },   /* -Z over 2: (-0.2, 0.6) */
        { {  0.0f,  0.0f,  0.0f  }, 0, 0 },   /* zero: (0, 0) */
    };
    uint32_t *tex = (uint32_t *)guest(TEX_CUBE2D), x, y, bad = 0, k;
    const uint32_t *px = (const uint32_t *)guest(BUF0);

    for (y = 0; y < 4; y++)
        for (x = 0; x < 4; x++)
            tex[swizzle_offset(x, y, 4, 4)] = cube2d_texel(x, y);
    for (k = 0; k < W * H; k++)
        ((uint32_t *)guest(BUF0))[k] = 0xFFFF00FFu;
    nv2a_pb_set_backend(b);
    surf(BUF0, W, H, 1, 0xFF603010u);
    M(0x1E60, 1);                          /* as vol_stream: spare0 = t0 */
    M(0x0AC0, 0x08200000u);
    M(0x0260, 0x18200000u);
    M(0x1E40, 0x000000C0u);
    M(0x0AA0, 0x000000C0u);
    M(0x0288, 0x0000000Cu);
    M(0x028C, 0x00001C00u);
    M(0x1E70, 3u);                         /* SHADER_STAGE_PROGRAM: stage 0 CUBEMAP */
    for (k = 0; k < 16; k++)               /* position, colour, attr9 float3 */
        M(0x1760 + 4 * k, k == 0 ? 0x42u : k == 3 ? 0x40u : k == 9 ? 0x32u : 0x02u);
    M(0x1B00, TEX_CUBE2D);
    M(0x1B04, (2u << 24) | (2u << 20) | (1u << 16) | (0x06u << 8)
              | (2u << 4) | (1u << 3) | (2u << 0));    /* A8R8G8B8 4x4, one level, 2D, no CUBEMAP_ENABLE */
    M(0x1B08, 0x00000101u);                /* wrap u, wrap v */
    M(0x1B0C, 0x40000000u | (0xFFFu << 6));
    M(0x1B14, 0x01010000u);                /* nearest */
    /* A vertex program, as far_quad_case's (mov oPos, v0; mov oD0, v3) and
     * mov oT0, v9: the CPU path's pre-transformed draws carry two texture
     * coordinates, its programs all four. */
    M(0x1E9C, 0);                          /* PROGRAM_LOAD: slot 0 */
    for (k = 0; k < 3; k++) {
        uint32_t o = k == 2 ? 9u : k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 2 ? 1u : 0u));
    }
    M(0x1EA0, 0);                          /* PROGRAM_START */
    M(0x1E94, 2);                          /* EXECUTION_MODE: program */
    for (k = 0; k < 8; k++) {
        float x0 = 16.0f + 48.0f * (float)k, y0 = 16.0f;
        const float *d = c[k].d;
        M(0x17FC, 8);                      /* BEGIN_END: QUADS */
        vertex_uvw(x0, y0, d[0], d[1], d[2]);
        vertex_uvw(x0 + 32.0f, y0, d[0], d[1], d[2]);
        vertex_uvw(x0 + 32.0f, y0 + 32.0f, d[0], d[1], d[2]);
        vertex_uvw(x0, y0 + 32.0f, d[0], d[1], d[2]);
        M(0x17FC, 0);
    }
    M(0x1E94, 0);                          /* fixed function again */
    M(0x1E70, 0);
    M(0x1E60, 0);
    M(0x1760 + 4 * 9, 0x02u);
    M(0x1B0C, 0);
    if (b->sync_guest)
        b->sync_guest(BUF0, W * 4u, W, H);
    for (k = 0; k < 8; k++) {
        uint32_t got = px[32u * W + 32u + 48u * k], want = cube2d_texel(c[k].x, c[k].y);
        if ((got & 0xFFFFFFu) != (want & 0xFFFFFFu)) {
            bad++;
            fprintf(stderr, "[backend-smoke] cube2d %s: direction %u (%g, %g, %g) 0x%08X"
                    " want texel (%u, %u) 0x%08X\n", who, k, c[k].d[0], c[k].d[1], c[k].d[2],
                    got, c[k].x, c[k].y, want);
        }
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    fprintf(stderr, "[backend-smoke] cube2d %s: %u of 8 probes off %s\n", who, bad,
            bad ? "FAIL" : "PASS");
    return bad != 0;
}

/* The texture shader's dot-product modes (d3d8_combiners_parse.h
 * NV2ATextureMode), after nxdk_pgraph_tests' Texture_cubemap
 * Dot*ZeroVector scenes: stage 0 a white 4x4 texture, so with
 * SET_DOT_RGBMAPPING 0 each dot is its coordinate's x + y + z (only x is
 * set); a 16x16 cube map whose texel (x, y) on face f is
 * (x * 16 + 8, y * 16 + 8, f * 40 + 20); nearest, clamped. One quad per
 * case, the same coordinates at every corner, probed at its centre for the
 * texel worked out by hand. The cases marked [golden] are the hardware
 * results of Texture_cubemap/DotSTRCubeZeroVector, DotReflectSpecZeroVector,
 * DotReflectSpecConstZeroVector and CubemapZeroVector; `near` allows one
 * texel where the coordinate lands on a texel edge (a face centre). Before,
 * every path sampled these modes as 2D at stage 3's (s, t). */
#define TEX_DOT_WHITE 0x02D00000u
#define TEX_DOT_CUBE  0x02D10000u

static uint32_t dot_texel(uint32_t f, uint32_t x, uint32_t y)
{
    return 0xFF000000u | ((x * 16u + 8u) << 16) | ((y * 16u + 8u) << 8) | (f * 40u + 20u);
}

static void dot_tex_stage(uint32_t n, uint32_t off, uint32_t lw, int cube)
{
    uint32_t b = 0x1B00u + 0x40u * n;
    M(b + 0x00, off);
    M(b + 0x04, (lw << 24) | (lw << 20) | (1u << 16) | (0x06u << 8) | (2u << 4)
                | (1u << 3) | ((cube ? 1u : 0u) << 2) | 2u);   /* A8R8G8B8, one level */
    M(b + 0x08, 0x00030303u);              /* clamp u, v, p */
    M(b + 0x0C, 0x40000000u | (0xFFFu << 6));
    M(b + 0x14, 0x01010000u);              /* nearest */
}

static void dot_vertex(float x, float y, const float t[4][4])
{
    int k, j;
    M(0x1818, f2u(x));
    M(0x1818, f2u(y));
    M(0x1818, f2u(0.0f));
    M(0x1818, f2u(1.0f));
    M(0x1818, 0xFFFFFFFFu);
    for (k = 0; k < 4; k++)
        for (j = 0; j < 4; j++)
            M(0x1818, f2u(t[k][j]));
}

static int dot_case(const struct nv2a_pb_backend *b, const char *who)
{
    enum { ST2D = 1, CUBEMAP = 3, DOTZW = 10, DIFF = 11, SPEC = 12, STR3D = 13, STRCUBE = 14,
           DOTP = 17, SPECC = 18 };
    static const struct {
        const char *what;
        uint32_t m2, m3;                   /* stage 2 and 3 modes (0 and 1: 2D, DOTPRODUCT) */
        int cube_stage, cube;              /* the stage with the encoded texture; a cube map */
        float n[3], e[3], eye[3];          /* the dots (T1..T3 x), T1..T3 w, SET_EYE_VECTOR */
        uint32_t f, x, y;                  /* the texel; f 9: black */
        int near;
    } c[] = {
        { "str_cube zero [golden]", DOTP, STRCUBE, 3, 1, {0, 0, 0}, {1, 1, 1}, {0}, 0, 0, 0, 0 },
        { "str_cube +X", DOTP, STRCUBE, 3, 1, {1.0f, 0.3f, -0.55f}, {0}, {0}, 0, 12, 5, 0 },
        { "str_cube -Y", DOTP, STRCUBE, 3, 1, {0.2f, -1.0f, 0.4f}, {0}, {0}, 3, 9, 4, 0 },
        { "spec N=1,1,0 E=+Y [golden]", DOTP, SPEC, 3, 1, {1, 1, 0}, {0, 1, 0}, {0}, 0, 8, 8, 1 },
        { "spec N=0 E=+X [golden]", DOTP, SPEC, 3, 1, {0, 0, 0}, {1, 0, 0}, {0}, 0, 0, 0, 0 },
        { "spec +Z", DOTP, SPEC, 3, 1, {0, 0, 2}, {0.3f, 0.2f, 1.0f}, {0}, 4, 5, 9, 0 },
        { "spec_const N=0 [golden]", DOTP, SPECC, 3, 1, {0, 0, 0}, {1, 1, 1}, {1, 0, 0}, 0, 0, 0, 0 },
        { "spec_const +Z", DOTP, SPECC, 3, 1, {0, 0, 2}, {9, 9, 9}, {0.3f, 0.2f, 1.0f}, 4, 5, 9, 0 },
        /* r = (0.3, 0.6, 1): rc_cube_2d's z face (0.3, 0.6), on face 0's texels */
        { "spec 2D texture", DOTP, SPEC, 3, 0, {0, 0, 2}, {-0.3f, -0.6f, 1.0f}, {0}, 0, 4, 9, 0 },
        { "diffuse -Z", DIFF, SPEC, 2, 1, {0.4f, 0.2f, -1.0f}, {0}, {0}, 5, 4, 6, 0 },
        { "str_3d 2D texture", DOTP, STR3D, 3, 0, {0.3f, 0.6f, 0.9f}, {0}, {0}, 0, 4, 9, 0 },
        { "cubemap zero [golden]", 0, CUBEMAP, 3, 1, {0, 0, 0}, {0}, {0}, 0, 0, 0, 0 },
        { "dot_zw", DOTP, DOTZW, 3, 1, {0.5f, 0.5f, 0.5f}, {0}, {0}, 9, 0, 0, 0 },
    };
    const uint32_t nc = (uint32_t)(sizeof c / sizeof c[0]);
    uint32_t *white = (uint32_t *)guest(TEX_DOT_WHITE), *cube = (uint32_t *)guest(TEX_DOT_CUBE);
    const uint32_t *px = (const uint32_t *)guest(BUF0);
    uint32_t stride = nv2a_tex_face_stride(0x06, 16, 16, 0, 1), x, y, f, k, bad = 0;

    for (k = 0; k < 16; k++)
        white[k] = 0xFFFFFFFFu;
    for (f = 0; f < 6; f++)
        for (y = 0; y < 16; y++)
            for (x = 0; x < 16; x++)
                cube[f * stride / 4u + swizzle_offset(x, y, 16, 16)] = dot_texel(f, x, y);
    for (k = 0; k < W * H; k++)
        ((uint32_t *)guest(BUF0))[k] = 0xFFFF00FFu;
    nv2a_pb_set_backend(b);
    surf(BUF0, W, H, 1, 0xFF603010u);
    M(0x1E74, 0);                          /* SET_DOT_RGBMAPPING: 0..1 */
    M(0x1E78, 0);                          /* every dot reads stage 0 */
    for (k = 0; k < 16; k++)               /* position, colour, attr9-12 float4 */
        M(0x1760 + 4 * k, k == 0 ? 0x42u : k == 3 ? 0x40u : k >= 9 && k <= 12 ? 0x42u : 0x02u);
    /* mov oPos, v0; mov oD0, v3; mov oT0..oT3, v9..v12 (as cube2d_case) */
    M(0x1E9C, 0);
    for (k = 0; k < 6; k++) {
        uint32_t o = k == 0 ? 0u : k == 1 ? 3u : 7u + k;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 5 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);                          /* EXECUTION_MODE: program */
    for (k = 0; k < nc; k++) {
        uint32_t cs = (uint32_t)c[k].cube_stage, reg = 8u + cs, i;
        float t[4][4], x0 = 16.0f + 40.0f * (float)(k % 14), y0 = 16.0f + 48.0f * (float)(k / 14);
        memset(t, 0, sizeof t);
        t[0][0] = t[0][1] = 0.5f;
        t[0][3] = 1.0f;
        for (i = 0; i < 3; i++) {
            t[1 + i][0] = c[k].n[i];
            t[1 + i][3] = c[k].e[i];
        }
        if (c[k].m3 == CUBEMAP) {          /* the direction in T3 itself */
            memset(t[3], 0, sizeof t[3]);
            t[3][3] = 1.0f;
        }
        for (i = 1; i < 4; i++)
            M(0x1B0C + 0x40u * i, 0);      /* stages 1-3 off, but the encoded one */
        dot_tex_stage(0, TEX_DOT_WHITE, 2, 0);
        dot_tex_stage(cs, TEX_DOT_CUBE, 4, c[k].cube);
        M(0x1E70, ST2D | ((c[k].m3 == CUBEMAP ? 0u : DOTP) << 5) | (c[k].m2 << 10)
                  | (c[k].m3 << 15));
        M(0x181C, f2u(c[k].eye[0]));       /* SET_EYE_VECTOR */
        M(0x1820, f2u(c[k].eye[1]));
        M(0x1824, f2u(c[k].eye[2]));
        M(0x1E60, 1);                      /* spare0 = t<cs> * 1 */
        M(0x0AC0, (reg << 24) | 0x00200000u);
        M(0x0260, ((0x10u | reg) << 24) | 0x00200000u);
        M(0x1E40, 0x000000C0u);
        M(0x0AA0, 0x000000C0u);
        M(0x0288, 0x0000000Cu);
        M(0x028C, 0x00001C00u);
        M(0x17FC, 8);                      /* BEGIN_END: QUADS */
        dot_vertex(x0, y0, t);
        dot_vertex(x0 + 32.0f, y0, t);
        dot_vertex(x0 + 32.0f, y0 + 32.0f, t);
        dot_vertex(x0, y0 + 32.0f, t);
        M(0x17FC, 0);
    }
    M(0x1E94, 0);
    M(0x1E70, 0);
    M(0x1E60, 0);
    for (k = 9; k <= 12; k++)
        M(0x1760 + 4 * k, 0x02u);
    for (k = 0; k < 4; k++)
        M(0x1B0C + 0x40u * k, 0);
    M(0x181C, 0); M(0x1820, 0); M(0x1824, 0);
    if (b->sync_guest)
        b->sync_guest(BUF0, W * 4u, W, H);
    for (k = 0; k < nc; k++) {
        uint32_t got = px[(32u + 48u * (k / 14)) * W + 32u + 40u * (k % 14)] & 0xFFFFFFu;
        int ok;
        if (c[k].f == 9) {
            ok = got == 0;
        } else {
            uint32_t gx = ((got >> 16) & 0xFFu) / 16u, gy = ((got >> 8) & 0xFFu) / 16u;
            uint32_t want = dot_texel(c[k].f, c[k].x, c[k].y) & 0xFFFFFFu;
            ok = got == want
              || (c[k].near && (got & 0xFFu) == (want & 0xFFu)
                  && gx + 1u >= c[k].x && gx <= c[k].x + 1u
                  && gy + 1u >= c[k].y && gy <= c[k].y + 1u);
        }
        if (!ok) {
            bad++;
            fprintf(stderr, "[backend-smoke] texshader %s: %s 0x%06X want face %u texel (%u, %u)"
                    " 0x%06X\n", who, c[k].what, got, c[k].f, c[k].x, c[k].y,
                    c[k].f == 9 ? 0u : dot_texel(c[k].f, c[k].x, c[k].y) & 0xFFFFFFu);
        }
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    fprintf(stderr, "[backend-smoke] texshader %s: %u of %u probes off %s\n", who, bad, nc,
            bad ? "FAIL" : "PASS");
    return bad != 0;
}

/* DOT_ZW's depth (nv2a_dotzw_depth): stage 0 a white 2D texture, stage 1
 * DOTPRODUCT (z = T1.x), stage 2 DOT_ZW (w = T2.x), on a Z24S8 zeta, at
 * vertex z 0 and depth ALWAYS: a red quad per case, then over it a green
 * one with no texture shader at window z `p` and the case's test. Green
 * shows the test passed against the depth the DOT_ZW quad wrote: z / w in
 * zeta units, truncated on a fixed-point zeta, clamped to its maximum
 * [documented: nxdk_pgraph_tests DotZW_Z24 readbacks], kept on a float one
 * (DotZW_Z24F). Before, the quads wrote their vertex z (0), and every probe
 * that wants green after LESS was red. Returns the failures. */
static void dotzw_vertex(float x, float y, float z, float zz, float ww, uint32_t argb)
{
    int k, j;
    M(0x1818, f2u(x));
    M(0x1818, f2u(y));
    M(0x1818, f2u(z));
    M(0x1818, f2u(1.0f));
    M(0x1818, argb);
    for (k = 0; k < 4; k++)
        for (j = 0; j < 4; j++)
            M(0x1818, f2u(k == 0 ? (j == 3 ? 1.0f : 0.5f) : k == 1 && j == 0 ? zz
                          : k == 2 && j == 0 ? ww : j == 3 ? 1.0f : 0.0f));
}

static int dotzw_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const struct {
        const char *what;
        int zfloat;
        float z, w, p;
        uint32_t func, green;               /* the probe's test; whether it passes */
    } c[] = {
        { "300/1, probe 200 LESS", 0, 300.0f, 1.0f, 200.0f, 0x201, 1 },
        { "300/1, probe 400 LESS", 0, 300.0f, 1.0f, 400.0f, 0x201, 0 },
        { "601/2 truncated to 300, probe 300.5 GREATER", 0, 601.0f, 2.0f, 300.5f, 0x204, 1 },
        { "601/2 truncated to 300, probe 299.5 LESS", 0, 601.0f, 2.0f, 299.5f, 0x201, 1 },
        { "2e7/1 clamped, probe 16777000 LESS", 0, 2.0e7f, 1.0f, 16777000.0f, 0x201, 1 },
        { "float 1.5/1 kept, probe 1.25 GREATER", 1, 1.5f, 1.0f, 1.25f, 0x204, 0 },
        { "float 1.5/1 kept, probe 1.75 GREATER", 1, 1.5f, 1.0f, 1.75f, 0x204, 1 },
    };
    const uint32_t nc = (uint32_t)(sizeof c / sizeof c[0]);
    uint32_t *white = (uint32_t *)guest(TEX_DOT_WHITE), k, a, bad = 0;
    const uint32_t *px = (const uint32_t *)guest(BUF0);

    for (k = 0; k < 16; k++)
        white[k] = 0xFFFFFFFFu;
    for (k = 0; k < W * H; k++)
        ((uint32_t *)guest(BUF0))[k] = 0xFFFF00FFu;
    nv2a_pb_set_backend(b);
    surf(BUF0, W, H, 1, 0xFF0000FFu);
    M(0x1E74, 0);                          /* SET_DOT_RGBMAPPING: 0..1 */
    M(0x1E78, 0);                          /* every dot reads stage 0 */
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : a >= 9 && a <= 12 ? 0x42u : 0x02u);
    M(0x1E9C, 0);                          /* as dot_case's program */
    for (k = 0; k < 6; k++) {
        uint32_t o = k == 0 ? 0u : k == 1 ? 3u : 7u + k;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 5 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);
    M(0x1E60, 1);                          /* spare0 = diffuse * 1 */
    M(0x0AC0, (4u << 24) | 0x00200000u);
    M(0x0260, ((0x10u | 4u) << 24) | 0x00200000u);
    M(0x1E40, 0x000000C0u);
    M(0x0AA0, 0x000000C0u);
    M(0x0288, 0x0000000Cu);
    M(0x028C, 0x00001C00u);
    M(0x030C, 1);                          /* DEPTH_TEST_ENABLE */
    M(0x035C, 1);                          /* DEPTH_MASK */
    for (k = 0; k < nc; k++) {
        float x0 = 20.0f + 24.0f * (float)k, y0 = 100.0f;
        M(0x0290, c[k].zfloat ? 1u << 12 : 0u);   /* CONTROL0: Z_FORMAT */
        clear_rect((uint32_t)x0, 100, (uint32_t)x0 + 15u, 115);
        M(0x1D8C, c[k].zfloat ? 0x88F40000u : 0xFFFFFF00u);   /* 1000.0 / the maximum */
        M(0x1D94, 0x03);
        clear_rect(0, 0, W - 1, H - 1);
        M(0x1B0C, 0);
        dot_tex_stage(0, TEX_DOT_WHITE, 2, 0);
        M(0x1E70, 1u | (17u << 5) | (10u << 10));   /* 2D, DOTPRODUCT, DOT_ZW */
        M(0x0354, 0x207);                  /* ALWAYS */
        M(0x17FC, 8);
        dotzw_vertex(x0, y0, 0.0f, c[k].z, c[k].w, 0xFFFF0000u);
        dotzw_vertex(x0 + 16.0f, y0, 0.0f, c[k].z, c[k].w, 0xFFFF0000u);
        dotzw_vertex(x0 + 16.0f, y0 + 16.0f, 0.0f, c[k].z, c[k].w, 0xFFFF0000u);
        dotzw_vertex(x0, y0 + 16.0f, 0.0f, c[k].z, c[k].w, 0xFFFF0000u);
        M(0x17FC, 0);
        M(0x1E70, 0);                      /* no texture shader */
        M(0x1B0C, 0);
        M(0x0354, c[k].func);
        M(0x17FC, 8);
        dotzw_vertex(x0, y0, c[k].p, 0, 0, 0xFF00FF00u);
        dotzw_vertex(x0 + 16.0f, y0, c[k].p, 0, 0, 0xFF00FF00u);
        dotzw_vertex(x0 + 16.0f, y0 + 16.0f, c[k].p, 0, 0, 0xFF00FF00u);
        dotzw_vertex(x0, y0 + 16.0f, c[k].p, 0, 0, 0xFF00FF00u);
        M(0x17FC, 0);
    }
    M(0x1E94, 0);
    M(0x1E60, 0);
    M(0x030C, 0);
    M(0x0354, 0x201);
    M(0x0290, 0);
    for (a = 9; a <= 12; a++)
        M(0x1760 + 4 * a, 0x02u);
    if (b->sync_guest)
        b->sync_guest(BUF0, W * 4u, W, H);
    for (k = 0; k < nc; k++) {
        uint32_t got = px[108u * W + 28u + 24u * k] & 0xFFFFFFu;
        uint32_t want = c[k].green ? 0x00FF00u : 0xFF0000u;
        if (got != want) {
            bad++;
            fprintf(stderr, "[backend-smoke] dot_zw depth %s: %s: 0x%06X want 0x%06X\n", who,
                    c[k].what, got, want);
        }
    }
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] dot_zw depth %s: %u of %u probes off %s\n", who, bad, nc,
            bad ? "FAIL" : "PASS");
    return bad != 0;
}

/* Signed filtering (SET_TEXTURE_FILTER bits 28-31), after nxdk_pgraph_tests'
 * Texture_signed_component_tests/FilterDomain: two texels, 0x7F (+1) and
 * 0x81 (-1) in R, G and B, read as signed and tent-filtered from one texel
 * centre to the other, through a combiner that shows (t + 1) / 2 (the
 * register as SIGNED_IDENTITY times C0 0.5, plus C0). The hardware's bar
 * runs smoothly from white to black: the filter works on the signed values.
 * Filtered as unsigned bytes (0x7F..0x81, about 0.5 as a colour) it is a flat
 * 0.75 grey. Probed at three columns against the expected ramp, 3 off at
 * most. Before, the CPU path read signed channels as unsigned. The same bar
 * from a cube map (every face that 2x2 texture; +X swept by the direction's
 * z) and from a 2x2x2 volume (PROJECT3D; not on the CPU path, which has no
 * volumes): before, neither was uploaded offset, and both bars were grey. */
#define TEX_SIGNED 0x02D20000u

static int signed_filter_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t col[3] = { 2, 31, 61 };
    static const char *const kind_name[3] = { "2D", "cube", "volume" };
    uint32_t *tex = (uint32_t *)guest(TEX_SIGNED), k, kind, bad = 0, probes = 0;
    uint32_t *cube = (uint32_t *)guest(TEX_SIGNED + 0x1000u), *vol = (uint32_t *)guest(TEX_SIGNED + 0x2000u);
    uint32_t stride = nv2a_tex_face_stride(0x06, 2, 2, 0, 1), f;
    const uint32_t *px = (const uint32_t *)guest(BUF0);
    const int has_vol = strcmp(who, "cpu") != 0;

    for (k = 0; k < 4; k++)                /* 2x2 swizzled: x 0 0x7F, x 1 0x81 */
        tex[swizzle_offset(k & 1, k >> 1, 2, 2)] = (k & 1) ? 0xFF818181u : 0xFF7F7F7Fu;
    for (f = 0; f < 6; f++)
        for (k = 0; k < 4; k++)
            cube[f * stride / 4u + swizzle_offset(k & 1, k >> 1, 2, 2)]
                = (k & 1) ? 0xFF818181u : 0xFF7F7F7Fu;
    for (k = 0; k < 8; k++)                /* 2x2x2: x is the offset's bit 0 */
        vol[k] = (k & 1) ? 0xFF818181u : 0xFF7F7F7Fu;
    for (k = 0; k < W * H; k++)
        ((uint32_t *)guest(BUF0))[k] = 0xFFFF00FFu;
    nv2a_pb_set_backend(b);
    surf(BUF0, W, H, 1, 0xFF603010u);
    for (k = 0; k < 16; k++)
        M(0x1760 + 4 * k, k == 0 ? 0x42u : k == 3 ? 0x40u : k == 9 ? 0x32u : 0x02u);
    M(0x1B08, 0x00030303u);                /* clamp */
    M(0x1B0C, 0x40000000u | (0xFFFu << 6));
    M(0x1B14, 0xE2020000u);                /* R, G, B signed; MIN, MAG linear */
    M(0x1E60, 1);
    M(0x0A60, 0x80808080u);                /* C0 */
    M(0x0AC0, 0xC8010120u);                /* t0 (signed identity) * C0 + C0 * 1 */
    M(0x0260, 0x20200000u);                /* alpha 1 * 1 */
    M(0x1E40, 0x00000C00u);                /* sum -> spare0 */
    M(0x0AA0, 0x000000C0u);
    M(0x0288, 0x0000000Cu);
    M(0x028C, 0x00001C00u);
    /* A vertex program, as cube2d_case's (the CPU path's combiners run on
     * its programs' draws): mov oPos, v0; mov oD0, v3; mov oT0, v9. */
    M(0x1E9C, 0);
    for (k = 0; k < 3; k++) {
        uint32_t o = k == 2 ? 9u : k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 2 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);
    for (kind = 0; kind < 3; kind++) {
        float y0 = 200.0f + 30.0f * (float)kind;
        if (kind == 2 && !has_vol)
            continue;
        if (kind == 0) {
            M(0x1E70, 1u);                 /* stage 0 PROJECT2D */
            M(0x1B00, TEX_SIGNED);
            M(0x1B04, (1u << 24) | (1u << 20) | (1u << 16) | (0x06u << 8) | (2u << 4)
                      | (1u << 3) | 2u);
        } else if (kind == 1) {
            M(0x1E70, 3u);                 /* stage 0 CUBEMAP */
            M(0x1B00, TEX_SIGNED + 0x1000u);
            M(0x1B04, (1u << 24) | (1u << 20) | (1u << 16) | (0x06u << 8) | (2u << 4)
                      | (1u << 3) | (1u << 2) | 2u);
        } else {
            M(0x1E70, 2u);                 /* stage 0 PROJECT3D */
            M(0x1B00, TEX_SIGNED + 0x2000u);
            M(0x1B04, (1u << 28) | (1u << 24) | (1u << 20) | (1u << 16) | (0x06u << 8)
                      | (3u << 4) | (1u << 3) | 2u);
        }
        M(0x17FC, 8);                      /* BEGIN_END: QUADS */
        if (kind == 1) {                   /* +X: s = (1 - z) / 2, t = (1 - y) / 2 */
            vertex_uvw(16.0f, y0, 1.0f, 0.0f, 0.5f);
            vertex_uvw(80.0f, y0, 1.0f, 0.0f, -0.5f);
            vertex_uvw(80.0f, y0 + 16.0f, 1.0f, 0.0f, -0.5f);
            vertex_uvw(16.0f, y0 + 16.0f, 1.0f, 0.0f, 0.5f);
        } else {
            vertex_uvw(16.0f, y0, 0.25f, 0.25f, 0.5f);
            vertex_uvw(80.0f, y0, 0.75f, 0.25f, 0.5f);
            vertex_uvw(80.0f, y0 + 16.0f, 0.75f, 0.25f, 0.5f);
            vertex_uvw(16.0f, y0 + 16.0f, 0.25f, 0.25f, 0.5f);
        }
        M(0x17FC, 0);
    }
    M(0x1E94, 0);
    M(0x1E70, 0);
    M(0x1E60, 0);
    M(0x1B0C, 0);
    M(0x1B14, 0x01010000u);
    M(0x0A60, 0);
    M(0x1760 + 4 * 9, 0x02u);
    if (b->sync_guest)
        b->sync_guest(BUF0, W * 4u, W, H);
    for (kind = 0; kind < 3; kind++) {
        if (kind == 2 && !has_vol)
            continue;
        for (k = 0; k < 3; k++) {
            float w = ((float)col[k] + 0.5f) / 64.0f, c0 = 128.0f / 255.0f;
            float want = (c0 * (1.0f - 2.0f * w) + c0) * 255.0f;
            uint32_t got = px[(208u + 30u * kind) * W + 16u + col[k]], j;
            probes++;
            for (j = 0; j < 3; j++) {
                float g = (float)((got >> (8 * j)) & 0xFFu);
                if (g < want - 3.0f || g > want + 3.0f) {
                    bad++;
                    fprintf(stderr, "[backend-smoke] signed filter %s: %s column %u 0x%06X want"
                            " %.1f per channel\n", who, kind_name[kind], col[k],
                            got & 0xFFFFFFu, want);
                    break;
                }
            }
        }
    }
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] signed filter %s: %u of %u probes off %s\n", who, bad,
            probes, bad ? "FAIL" : "PASS");
    return bad != 0;
}

/* The border colour (address mode 4, FORMAT BORDER_SOURCE colour), after
 * nxdk_pgraph_tests' Texture_border_color/TextureBorderColor: a 4x4 texture
 * of 0x80 bytes, border 0x33FF22CC, u and v from -0.5 to 1.5 over a 64x64
 * quad. The hardware draws the same raw A8R8G8B8 colour around every format
 * (A8R8G8B8 and A8B8G8R8 here, whose red and blue are swapped). Probed: the
 * corner (border), the centre (the texel), with a linear filter the texel's
 * left edge (half the colour, half the texel), and a quad that borders u
 * only, its v clamping to the edge texel. Then BorderSigned: RGB signed,
 * texels 0x40 (+0.5), border 0xFFFFFFFF reading +1 (the byte as the offset
 * form, not 0xFF's two's complement -1/127): white around 0x80 grey. Before,
 * every path clamped to the edge. Output the stage's colour, 3 off at most. */
#define TEX_BORDER 0x02D30000u

static int border_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t white[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    static const float uv[4][2] = {{-0.5f, -0.5f}, {1.5f, -0.5f}, {1.5f, 1.5f}, {-0.5f, 1.5f}};
    static const struct {
        const char *what;
        uint32_t fmt, addr, filter, border, texel;
        uint32_t px, py, want;           /* probe offset in the quad; ARGB */
    } c[] = {
        { "A8R8G8B8 border", 0x06, 0x00040404u, 0x01010000u, 0x33FF22CCu, 0xFF808080u, 4, 4, 0xFF22CC },
        { "A8R8G8B8 texel", 0x06, 0x00040404u, 0x01010000u, 0x33FF22CCu, 0xFF808080u, 32, 32, 0x808080 },
        { "A8B8G8R8 border", 0x3A, 0x00040404u, 0x01010000u, 0x33FF22CCu, 0xFF808080u, 4, 4, 0xFF22CC },
        { "linear edge", 0x06, 0x00040404u, 0x02020000u, 0x33FF22CCu, 0xFF808080u, 16, 32, 0xB857A1 },
        { "u only: v clamps", 0x06, 0x00040304u, 0x01010000u, 0x33FF22CCu, 0xFF808080u, 32, 4, 0x808080 },
        { "u only: u border", 0x06, 0x00040304u, 0x01010000u, 0x33FF22CCu, 0xFF808080u, 4, 32, 0xFF22CC },
        { "signed border", 0x06, 0x00040404u, 0xE1010000u, 0xFFFFFFFFu, 0xFF404040u, 4, 4, 0xFFFFFF },
        { "signed texel", 0x06, 0x00040404u, 0xE1010000u, 0xFFFFFFFFu, 0xFF404040u, 32, 32, 0x818181 },
    };
    const uint32_t nc = (uint32_t)(sizeof c / sizeof c[0]);
    uint32_t *tex = (uint32_t *)guest(TEX_BORDER), k, i, bad = 0;
    const uint32_t *px = (const uint32_t *)guest(BUF0);

    for (k = 0; k < W * H; k++)
        ((uint32_t *)guest(BUF0))[k] = 0xFFFF00FFu;
    nv2a_pb_set_backend(b);
    surf(BUF0, W, H, 1, 0xFF603010u);
    for (k = 0; k < 16; k++)
        M(0x1760 + 4 * k, k == 0 ? 0x42u : k == 3 ? 0x40u : k == 9 ? 0x22u : 0x02u);
    M(0x1E70, 1u);                         /* stage 0 PROJECT2D */
    M(0x1E60, 1);                          /* spare0 = t0 * 1, as dot_case */
    M(0x0AC0, 0x08200000u);
    M(0x0260, 0x18200000u);
    M(0x1E40, 0x000000C0u);
    M(0x0AA0, 0x000000C0u);
    M(0x0288, 0x0000000Cu);
    M(0x028C, 0x00001C00u);
    M(0x1E9C, 0);                          /* mov oPos, v0; mov oD0, v3; mov oT0, v9 */
    for (k = 0; k < 3; k++) {
        uint32_t o = k == 2 ? 9u : k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 2 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);
    for (k = 0; k < nc; k++) {
        uint32_t off = TEX_BORDER + 0x100u * k;
        float x0 = 16.0f + 72.0f * (float)k;
        for (i = 0; i < 16; i++)
            ((uint32_t *)guest(off))[i] = c[k].texel;
        M(0x1B00, off);
        M(0x1B04, (2u << 24) | (2u << 20) | (1u << 16) | (c[k].fmt << 8) | (2u << 4)
                  | (1u << 3) | 2u);       /* 4x4, one level, 2D, BORDER_SOURCE colour */
        M(0x1B08, c[k].addr);
        M(0x1B0C, 0x40000000u | (0xFFFu << 6));
        M(0x1B14, c[k].filter);
        M(0x1B24, c[k].border);            /* SET_TEXTURE_BORDER_COLOR */
        quad_uv(x0, 300.0f, x0 + 64.0f, 364.0f, white, uv);
    }
    M(0x1E94, 0);
    M(0x1E70, 0);
    M(0x1E60, 0);
    M(0x1B0C, 0);
    M(0x1B08, 0x00000101u);
    M(0x1B14, 0x01010000u);
    M(0x1B24, 0);
    M(0x1760 + 4 * 9, 0x02u);
    if (b->sync_guest)
        b->sync_guest(BUF0, W * 4u, W, H);
    (void)tex;
    for (k = 0; k < nc; k++) {
        uint32_t got = px[(300u + c[k].py) * W + 16u + 72u * k + c[k].px], j;
        for (j = 0; j < 3; j++) {
            int g = (int)((got >> (8 * j)) & 0xFFu), w = (int)((c[k].want >> (8 * j)) & 0xFFu);
            if (g < w - 3 || g > w + 3) {
                bad++;
                fprintf(stderr, "[backend-smoke] border %s: %s 0x%06X want 0x%06X\n", who,
                        c[k].what, got & 0xFFFFFFu, c[k].want);
                break;
            }
        }
    }
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] border %s: %u of %u probes off %s\n", who, bad, nc,
            bad ? "FAIL" : "PASS");
    return bad != 0;
}

/* The border beyond 2D stages and the texture's own border texels:
 *  - BORDER_SOURCE texture (nv2a_inset_dim): a 1x1 texture stored as a 16x16
 *    swizzled image, the texture at texel (4, 4), u and v from -4 to 5 over
 *    72 pixels, nearest: (0, 0) reads image texel (4, 4), the corner (0, 0),
 *    the right edge (8, 4) [measured: Texture_border 2D_BorderTex_SZ B1x1];
 *    a cube map likewise, 4x4 faces stored 16x16, +X at (s 0.8, t 0.6) reads
 *    the face's texel (7, 6) (Cube_BorderTex_SZ: each face its centre);
 *  - the border colour on a dependent stage (DOT_ST at u = -1) and on a
 *    volume's p axis (PROJECT3D at r = 1.5; not the CPU path, which has no
 *    volumes) [guess: the 2D rule, no golden]: 0x33FF22CC there.
 * Before, the image was read from its corner as a 1x1 or 4x4 texture, and
 * both border colours clamped to the edge texel (0x808080). */
static uint32_t inset_texel(uint32_t f, uint32_t x, uint32_t y)
{
    return 0xFF000000u | (x << 20) | (y << 12) | (f << 4) | 0x8u;
}

static int border_ext_case(const struct nv2a_pb_backend *b, const char *who)
{
    enum { ST2D = 1, VOL = 2, CUBE = 3, DOTST = 9, DOTP = 17 };
    static const struct {
        const char *what;
        uint32_t px, py, want;           /* probe in the quad; ARGB */
        int quad;                        /* which draw */
    } c[] = {
        { "own border 2D centre", 36, 36, 0, 0 },
        { "own border 2D corner", 4, 4, 0, 0 },
        { "own border 2D right", 68, 36, 0, 0 },
        { "own border cube +X", 36, 36, 0, 1 },
        { "border colour DOT_ST", 36, 36, 0xFF22CC, 2 },
        { "border colour volume p", 36, 36, 0xFF22CC, 3 },
    };
    const uint32_t nc = (uint32_t)(sizeof c / sizeof c[0]);
    const uint32_t t2d = TEX_BORDER + 0x1000u, tcube = TEX_BORDER + 0x2000u;
    const uint32_t tgrey = TEX_BORDER + 0x9000u, tvol = TEX_BORDER + 0xA000u;
    uint32_t stride = nv2a_tex_face_stride(0x06, 16, 16, 0, 1), x, y, f, k, bad = 0;
    uint32_t want[6];
    const uint32_t *px = (const uint32_t *)guest(BUF0);
    const int has_vol = strcmp(who, "cpu") != 0;

    for (y = 0; y < 16; y++)
        for (x = 0; x < 16; x++) {
            ((uint32_t *)guest(t2d))[swizzle_offset(x, y, 16, 16)] = inset_texel(0, x, y);
            for (f = 0; f < 6; f++)
                ((uint32_t *)guest(tcube))[f * stride / 4u + swizzle_offset(x, y, 16, 16)]
                    = inset_texel(f + 1, x, y);
        }
    for (k = 0; k < 32; k++) {             /* 4x4 white, then the 4x4 grey */
        ((uint32_t *)guest(tgrey))[k] = k < 16 ? 0xFFFFFFFFu : 0xFF808080u;
        ((uint32_t *)guest(tvol))[k] = 0xFF808080u;
    }
    want[0] = inset_texel(0, 4, 4);
    want[1] = inset_texel(0, 0, 0);
    want[2] = inset_texel(0, 8, 4);
    want[3] = inset_texel(1, 7, 6);
    for (k = 0; k < W * H; k++)
        ((uint32_t *)guest(BUF0))[k] = 0xFFFF00FFu;
    nv2a_pb_set_backend(b);
    surf(BUF0, W, H, 1, 0xFF603010u);
    M(0x1E74, 0);                          /* SET_DOT_RGBMAPPING: 0..1 */
    M(0x1E78, 0);
    for (k = 0; k < 16; k++)
        M(0x1760 + 4 * k, k == 0 ? 0x42u : k == 3 ? 0x40u : k >= 9 && k <= 12 ? 0x42u : 0x02u);
    M(0x1E9C, 0);                          /* as dot_case's program */
    for (k = 0; k < 6; k++) {
        uint32_t o = k == 0 ? 0u : k == 1 ? 3u : 7u + k;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 5 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);
    M(0x1E60, 1);
    M(0x1E40, 0x000000C0u);
    M(0x0AA0, 0x000000C0u);
    M(0x0288, 0x0000000Cu);
    M(0x028C, 0x00001C00u);
    for (k = 0; k < 4; k++) {
        uint32_t cs = k == 2 ? 2u : 0u, reg = 8u + cs, i;
        float t[4][4][4], x0 = 16.0f + 96.0f * (float)k, y0 = 300.0f;
        static const float corner[4][2] = { {0, 0}, {1, 0}, {1, 1}, {0, 1} };
        if (k == 3 && !has_vol)
            continue;
        for (i = 0; i < 4; i++)
            M(0x1B0C + 0x40u * i, 0);
        memset(t, 0, sizeof t);
        for (i = 0; i < 4; i++) {
            float u = corner[i][0], v = corner[i][1];
            t[i][0][3] = t[i][1][3] = t[i][2][3] = t[i][3][3] = 1.0f;
            if (k == 0) {                  /* -4 .. 5 */
                t[i][0][0] = -4.0f + 9.0f * u;
                t[i][0][1] = -4.0f + 9.0f * v;
            } else if (k == 1) {           /* a constant direction */
                t[i][0][0] = 1.0f; t[i][0][1] = -0.2f; t[i][0][2] = -0.6f;
            } else if (k == 2) {           /* dot1 = -1, dot2 = 0.5: (-1, 0.5) */
                t[i][0][0] = t[i][0][1] = 0.5f;
                t[i][1][0] = -1.0f;
                t[i][2][0] = 0.5f;
            } else {
                t[i][0][0] = t[i][0][1] = 0.5f;
                t[i][0][2] = 1.5f;
            }
        }
        M(0x1B14, 0x01010000u);            /* nearest */
        M(0x1B24, 0x33FF22CCu);            /* SET_TEXTURE_BORDER_COLOR */
        if (k == 0) {                      /* 1x1, BORDER_SOURCE texture, u v BORDER */
            M(0x1B00, t2d);
            M(0x1B04, (1u << 16) | (0x06u << 8) | (2u << 4) | 2u);
            M(0x1B08, 0x00030404u);
            M(0x1E70, ST2D);
        } else if (k == 1) {               /* 4x4 cube, BORDER_SOURCE texture */
            M(0x1B00, tcube);
            M(0x1B04, (2u << 24) | (2u << 20) | (1u << 16) | (0x06u << 8) | (2u << 4)
                      | (1u << 2) | 2u);
            M(0x1B08, 0x00030303u);
            M(0x1E70, CUBE);
        } else if (k == 2) {               /* stage 0 white, 2 a 4x4 grey with u BORDER */
            dot_tex_stage(0, tgrey, 2, 0);
            M(0x1B00 + 0x80, tgrey + 0x40u);
            M(0x1B04 + 0x80, (2u << 24) | (2u << 20) | (1u << 16) | (0x06u << 8) | (2u << 4)
                             | (1u << 3) | 2u);
            M(0x1B08 + 0x80, 0x00030304u);
            M(0x1B0C + 0x80, 0x40000000u | (0xFFFu << 6));
            M(0x1B14 + 0x80, 0x01010000u);
            M(0x1B24 + 0x80, 0x33FF22CCu);
            M(0x1E70, ST2D | (DOTP << 5) | (DOTST << 10));
        } else {                           /* 2x2x2 volume, p BORDER */
            M(0x1B00, tvol);
            M(0x1B04, (1u << 28) | (1u << 24) | (1u << 20) | (1u << 16) | (0x06u << 8)
                      | (3u << 4) | (1u << 3) | 2u);
            M(0x1B08, 0x00040303u);
            M(0x1E70, VOL);
        }
        if (k != 2)
            M(0x1B0C, 0x40000000u | (0xFFFu << 6));
        M(0x0AC0, (reg << 24) | 0x00200000u);
        M(0x0260, ((0x10u | reg) << 24) | 0x00200000u);
        M(0x17FC, 8);
        dot_vertex(x0, y0, t[0]);
        dot_vertex(x0 + 72.0f, y0, t[1]);
        dot_vertex(x0 + 72.0f, y0 + 72.0f, t[2]);
        dot_vertex(x0, y0 + 72.0f, t[3]);
        M(0x17FC, 0);
    }
    M(0x1E94, 0);
    M(0x1E70, 0);
    M(0x1E60, 0);
    for (k = 0; k < 4; k++) {
        M(0x1B0C + 0x40u * k, 0);
        M(0x1B08 + 0x40u * k, 0x00000101u);
        M(0x1B14 + 0x40u * k, 0x01010000u);
        M(0x1B24 + 0x40u * k, 0);
    }
    for (k = 9; k <= 12; k++)
        M(0x1760 + 4 * k, 0x02u);
    if (b->sync_guest)
        b->sync_guest(BUF0, W * 4u, W, H);
    for (k = 0; k < nc; k++) {
        uint32_t w = c[k].want ? c[k].want : want[k] & 0xFFFFFFu, got;
        if (c[k].quad == 3 && !has_vol)
            continue;
        got = px[(300u + c[k].py) * W + 16u + 96u * (uint32_t)c[k].quad + c[k].px] & 0xFFFFFFu;
        if (got != w) {
            bad++;
            fprintf(stderr, "[backend-smoke] border ext %s: %s 0x%06X want 0x%06X\n", who,
                    c[k].what, got, w);
        }
    }
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] border ext %s: %u of %u probes off %s\n", who, bad,
            has_vol ? nc : nc - 1, bad ? "FAIL" : "PASS");
    return bad != 0;
}

/* Clears (xemu pgraph_get_clear_color, vk/draw.c): COLOR_CLEAR_VALUE is in
 * the surface's own format, so a 16-bit surface takes its low half as it is;
 * and CLEAR_SURFACE's R/G/B/A bits each clear their own channel. A 64x64
 * linear surface at RTT0, cleared whole first, then by the case's mask; every
 * pixel must hold `want` (16 or 32 bits). */
static const struct clear_case {
    const char *name;
    uint32_t colour;            /* SET_SURFACE_FORMAT colour code */
    uint32_t first, value, mask, want;
} s_clear_cases[] = {
    {"R5G6B5 value as is",          0x3, 0x0000u,     0xF81Fu,     0xF0, 0xF81Fu},
    {"X1R5G5B5 value as is",        0x1, 0x0000u,     0x7C00u,     0xF0, 0x7C00u},
    {"A8R8G8B8 G and A only",       0x8, 0xFF102030u, 0x00AABBCCu, 0xA0, 0x0010BB30u},
    {"A8R8G8B8 R only",             0x8, 0xFF102030u, 0x00AABBCCu, 0x10, 0xFFAA2030u},
    {"R5G6B5 G only",               0x3, 0xF81Fu,     0x07E0u,     0x20, 0xFFFFu},
};

static void clear_case_stream(const struct clear_case *c)
{
    uint32_t bpp = c->colour <= 3 ? 2u : 4u;
    identity_composite();
    M(0x0200, 64u << 16);
    M(0x0204, 64u << 16);
    M(0x0208, 0x00000120u | c->colour);    /* linear, Z24S8 */
    M(0x020C, 64u * bpp);
    M(0x0210, RTT0);
    M(0x0214, 0x02400000u);
    M(0x0304, 0);
    M(0x1B0C, 0);
    clear_rect(0, 0, 63, 63);
    M(0x1D90, c->first);
    M(0x1D94, 0xF0);
    M(0x1D90, c->value);
    M(0x1D94, c->mask);
}

/* Vertex-program arithmetic (xemu glsl/vsh-prog.c _MUL, vsh.c NaNToOne): a
 * quad whose oD0 is "mul oD0, c[100].x, c[100].y" with c[100] = (0, inf):
 * 0 times inf is 0, so black; then "mov oD0, c[101]" with c[101] all NaN:
 * a NaN colour reads 1, so white. Into RTT1 cleared blue, the backend's
 * centre pixel read back. Returns the failures. */
static int vp_arith_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const struct { const char *name; uint32_t w1, w2, want; } cs[3] = {
        /* the control: MOV, const 100, A .yyyy, inf clamps to 1 */
        {"inf colour is 1", (1u << 21) | (100u << 13) | 0x55u, 3u << 26, 0xFFFFFFu},
        /* MUL, const 100, A .xxxx; A and B from the constant, B .yyyy */
        {"0 * inf is 0", (2u << 21) | (100u << 13) | 0x00u,
         (3u << 26) | (0x55u << 17) | (3u << 11), 0x000000u},
        /* MOV, const 101, A .xyzw */
        {"NaN colour is 1", (1u << 21) | (101u << 13) | 0x1Bu, 3u << 26, 0xFFFFFFu},
    };
    const float inf = 1.0f / 0.0f;
    float nan_ = inf - inf;
    int f = 0, k, a, n;
    for (n = 0; n < 3; n++) {
        uint32_t got;
        static const uint32_t w4[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        nv2a_pb_set_backend(b);
        identity_composite();
        M(0x0200, 64u << 16);
        M(0x0204, 64u << 16);
        M(0x0208, 0x00000128u);
        M(0x020C, 256u);
        M(0x0210, RTT1);
        M(0x0214, 0x02400000u);
        M(0x0304, 0);
        M(0x1B0C, 0);
        clear_rect(0, 0, 63, 63);
        M(0x1D90, 0xFF0000FFu);
        M(0x1D94, 0xF0);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        M(0x1EA4, 100);                        /* CONSTANT_LOAD: c[100], c[101] */
        {
            const float cv[8] = {0.0f, inf, 0.0f, 0.0f, nan_, nan_, nan_, nan_};
            for (a = 0; a < 8; a++)                /* SET_TRANSFORM_CONSTANT[a] */
                M(0x0B80 + 4 * (uint32_t)a, f2u(cv[a]));
        }
        M(0x1E9C, 0);                          /* PROGRAM_LOAD: slot 0 */
        for (k = 0; k < 2; k++) {              /* mov oPos, v0; the case into oD0 */
            M(0x0B00 + 16 * k + 0, 0);
            M(0x0B00 + 16 * k + 4, k ? cs[n].w1 : (1u << 21) | 0x1Bu);
            M(0x0B00 + 16 * k + 8, k ? cs[n].w2 : 2u << 26);
            M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | ((k ? 3u : 0u) << 3)
                                    | (k == 1 ? 1u : 0u));
        }
        M(0x1EA0, 0);                          /* PROGRAM_START */
        M(0x1E94, 2);                          /* EXECUTION_MODE: program */
        quad_uv(8.0f, 8.0f, 56.0f, 56.0f, w4, NULL);
        M(0x1E94, 0);
        b->sync_guest(RTT1, 256, 64, 64);
        got = ((const uint32_t *)guest(RTT1))[32 * 64 + 32] & 0xFFFFFFu;
        fprintf(stderr, "[backend-smoke] vertex program %s: %-16s 0x%06X (want 0x%06X) %s\n",
                who, cs[n].name, got, cs[n].want, got == cs[n].want ? "PASS" : "FAIL");
        f += got != cs[n].want;
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* oFog carried between programs (nv2a_vsh_run_fog; nxdk_pgraph_tests
 * Fog_carryover, xemu aa54c34): program P1 writes oFog.x from c[100].x,
 * program P2 does not write oFog at all. Linear fog with params (1, 1)
 * makes the factor oFog.x itself; the fog colour is black and the quads
 * white through one combiner stage (final: fog.a ? spare0 : fog.rgb). A
 * P2 quad after a P1 quad that left 1 is white, after one that left 0
 * black; before the carry it was black both times (oFog.x 0). Returns the
 * failures. */
static void fc_insn(uint32_t slot, uint32_t w1, uint32_t w2, uint32_t w3)
{
    M(0x1E9C, slot);                           /* PROGRAM_LOAD */
    M(0x0B00, 0);
    M(0x0B04, w1);
    M(0x0B08, w2);
    M(0x0B0C, w3);
}

static int fog_carry_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t w4[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    int f = 0, n, a;
    for (n = 0; n < 2; n++) {
        const float carried = n ? 0.0f : 1.0f;
        const uint32_t want = n ? 0x000000u : 0xFFFFFFu;
        uint32_t p1, p2;
        memset(guest(RTT1), 0x55, 64u * 64u * 4u);
        nv2a_pb_set_backend(b);
        identity_composite();
        M(0x0200, 64u << 16);
        M(0x0204, 64u << 16);
        M(0x0208, 0x00000128u);
        M(0x020C, 256u);
        M(0x0210, RTT1);
        M(0x0214, 0x02400000u);
        M(0x0304, 0);
        M(0x1B0C, 0);
        clear_rect(0, 0, 63, 63);
        M(0x1D90, 0xFF0000FFu);
        M(0x1D94, 0xF0);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        M(0x1EA4, 100);                        /* CONSTANT_LOAD: c[100] */
        M(0x0B80, f2u(carried));
        M(0x02A4, 1);                          /* FOG_ENABLE */
        M(0x029C, 0x2601);                     /* FOG_MODE: LINEAR */
        M(0x09C0, f2u(1.0f));                  /* FOG_PARAMS: f = 1 + d - 1 */
        M(0x09C4, f2u(1.0f));
        M(0x09C8, 0);
        M(0x02A8, 0xFF000000u);                /* FOG_COLOR: black */
        M(0x1E60, 1);                          /* COMBINER_CONTROL: one stage */
        M(0x0AC0, 0x04200000u);                /* COLOR_ICW 0: A v0.rgb, B 1 */
        M(0x0260, 0x14200000u);                /* ALPHA_ICW 0: A v0.a, B 1 */
        M(0x1E40, 0x000000C0u);                /* COLOR_OCW 0: AB to spare0 */
        M(0x0AA0, 0x000000C0u);                /* ALPHA_OCW 0 */
        M(0x0288, 0x130C0300u);                /* final: A fog.a, B spare0, C fog */
        M(0x028C, 0x00001C00u);                /* final: G spare0.a */
        /* P1, slots 0-2: mov oPos, v0; mov oD0, v3; mov oFog.x, c[100].x */
        fc_insn(0, (1u << 21) | 0x1Bu, 2u << 26, (0xFu << 12) | (1u << 11));
        fc_insn(1, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, (0xFu << 12) | (1u << 11) | (3u << 3));
        fc_insn(2, (1u << 21) | (100u << 13), 3u << 26, (0x8u << 12) | (1u << 11) | (5u << 3) | 1u);
        /* P2, slots 3-4: the same without oFog */
        fc_insn(3, (1u << 21) | 0x1Bu, 2u << 26, (0xFu << 12) | (1u << 11));
        fc_insn(4, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26,
                (0xFu << 12) | (1u << 11) | (3u << 3) | 1u);
        M(0x1E94, 2);                          /* EXECUTION_MODE: program */
        M(0x1EA0, 0);                          /* PROGRAM_START: P1 */
        quad_uv(4.0f, 8.0f, 28.0f, 56.0f, w4, NULL);
        M(0x1EA0, 3);                          /* PROGRAM_START: P2 */
        quad_uv(36.0f, 8.0f, 60.0f, 56.0f, w4, NULL);
        M(0x1E94, 0);
        M(0x02A4, 0);
        M(0x1E60, 0);
        if (b->sync_guest)
            b->sync_guest(RTT1, 256, 64, 64);
        p1 = ((const uint32_t *)guest(RTT1))[32 * 64 + 16] & 0xFFFFFFu;
        p2 = ((const uint32_t *)guest(RTT1))[32 * 64 + 48] & 0xFFFFFFu;
        fprintf(stderr, "[backend-smoke] fog carry %s: P1 oFog %.0f 0x%06X, P2 0x%06X"
                " (want 0x%06X both) %s\n", who, carried, p1, p2, want,
                p1 == want && p2 == want ? "PASS" : "FAIL");
        f += p1 != want || p2 != want;
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* Float depth (SET_CONTROL0 bit 12, nv2a_zmax_c0): the zeta cleared to a
 * float (Z24S8: e8m16 1000.0; Z16: e4m12 100.0), then a program quad at
 * twice that window z and one at half of it, LESS. As floats the far one
 * fails and the near one passes; read as fixed point the clear is 0.53 /
 * 0.053 of the range and both pass (before the format was read). Returns
 * the failures. */
static void fz_quad(float x0, float x1, float z, uint32_t argb)
{
    M(0x17FC, 8);                          /* BEGIN_END: QUADS */
    z_vertex(x0, 8.0f, z, argb);
    z_vertex(x1, 8.0f, z, argb);
    z_vertex(x1, 56.0f, z, argb);
    z_vertex(x0, 56.0f, z, argb);
    M(0x17FC, 0);
}

static int float_z_case(const struct nv2a_pb_backend *b, const char *who)
{
    int f = 0, n, a, k;
    for (n = 0; n < 2; n++) {
        /* 1000.0f is 0x447A0000, e8m16 0x88F400; 100.0f 0x42C80000, e4m12 0xD900 */
        const int z16 = n == 1;
        const float zc = z16 ? 100.0f : 1000.0f;
        uint32_t far_px, near_px;
        memset(guest(RTT1), 0x55, 64u * 64u * 4u);
        nv2a_pb_set_backend(b);
        identity_composite();
        M(0x0200, 64u << 16);
        M(0x0204, 64u << 16);
        M(0x0208, z16 ? 0x00000118u : 0x00000128u);   /* A8R8G8B8, Z16 / Z24S8 */
        M(0x020C, (256u << 16) | 256u);
        M(0x0210, RTT1);
        M(0x0214, 0x02400000u);
        M(0x0304, 0);
        M(0x1B0C, 0);
        M(0x0290, 1u << 12);                   /* CONTROL0: Z_FORMAT float */
        clear_rect(0, 0, 63, 63);
        M(0x1D8C, z16 ? 0x0000D900u : 0x88F40000u);   /* ZSTENCIL_CLEAR_VALUE */
        M(0x1D90, 0xFF0000FFu);
        M(0x1D94, 0xF3);
        M(0x030C, 1);                          /* DEPTH_TEST_ENABLE */
        M(0x0354, 0x201);                      /* DEPTH_FUNC: LESS */
        M(0x035C, 1);                          /* DEPTH_MASK */
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        M(0x1E9C, 0);                          /* PROGRAM_LOAD: slot 0 */
        for (k = 0; k < 2; k++) {              /* mov oPos, v0; mov oD0, v3 */
            uint32_t o = k ? 3u : 0u;
            M(0x0B00 + 16 * k + 0, 0);
            M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
            M(0x0B00 + 16 * k + 8, 2u << 26);
            M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 1 ? 1u : 0u));
        }
        M(0x1EA0, 0);
        M(0x1E94, 2);                          /* EXECUTION_MODE: program */
        fz_quad(4.0f, 28.0f, zc * 2.0f, 0xFFFFFFFFu);
        fz_quad(36.0f, 60.0f, zc * 0.5f, 0xFF00FF00u);
        M(0x1E94, 0);
        M(0x030C, 0);
        M(0x0290, 0);
        if (b->sync_guest)
            b->sync_guest(RTT1, 256, 64, 64);
        far_px = ((const uint32_t *)guest(RTT1))[32 * 64 + 16] & 0xFFFFFFu;
        near_px = ((const uint32_t *)guest(RTT1))[32 * 64 + 48] & 0xFFFFFFu;
        fprintf(stderr, "[backend-smoke] float depth %s %s: far 0x%06X (want 0x0000FF),"
                " near 0x%06X (want 0x00FF00) %s\n", who, z16 ? "Z16" : "Z24S8", far_px,
                near_px, far_px == 0x0000FFu && near_px == 0x00FF00u ? "PASS" : "FAIL");
        f += far_px != 0x0000FFu || near_px != 0x00FF00u;
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* Image layouts around render-to-texture (vklayout, Vulkan): every image a
 * draw samples is in SHADER_READ_ONLY_OPTIMAL when the draw runs. Run with
 * RECOMP_DEBUG=vk_validation (the ctest entry does, and fails on "VUID-"):
 * a layout the backend's tracking and the recorded barriers disagree on is
 * a VUID-vkCmdDraw-None-09600 / VUID-VkImageMemoryBarrier2-oldLayout-01197
 * from the validation layer. Mercenaries (c1e02752, --vk-validate) drew
 * into a target whose depth buffer lay over the bytes of a target the same
 * draw sampled: the pass's surfsync (dt_check) wrote the sampled one back
 * after the texture loop had taken it to shader read, and the draw read it
 * in TRANSFER_SRC_OPTIMAL. Each case: 64x64 A8R8G8B8 targets A cleared red
 * and B cleared green after it (pitch 256), then one quad into A showing
 * stage 0's texel:
 *   self      stage 0 samples A (the self copy)
 *   self x2   stages 0 and 1 both sample A
 *   other     stage 0 samples B, stage 1 A (both paths in one draw)
 *   zeta      stage 0 samples B; A's depth buffer lies over B's bytes
 *   decode    stage 0 samples B as drawn, stage 1 B's bytes swizzled
 *             (decoded from memory: B written back inside the texture loop)
 * Returns the failures (the texel the quad shows). */
#define VKL_A 0x03000000u
#define VKL_B 0x03010000u
#define VKL_Z 0x03020000u   /* a zeta of its own, where none lies over B */

static void vkl_surf(uint32_t color, uint32_t zeta)
{
    identity_composite();
    M(0x0200, 64u << 16);
    M(0x0204, 64u << 16);
    M(0x0208, 0x00000128u);
    M(0x020C, (256u << 16) | 256u);
    M(0x0210, color);
    M(0x0214, zeta);
    M(0x0304, 0);
    M(0x1B0C, 0);
    M(0x1B4C, 0);
    clear_rect(0, 0, 63, 63);
}

static void vkl_stage(uint32_t k, uint32_t off, int swz)
{
    uint32_t s = 0x40u * k;
    M(0x1B00 + s, off);
    if (swz)       /* A8R8G8B8 swizzled, 64x64 (log2 6) */
        M(0x1B04 + s, (6u << 24) | (6u << 20) | (1u << 16) | (0x06u << 8) | (2u << 4) | 2u);
    else           /* LIN_A8R8G8B8, IMAGE_RECT 64x64, pitch 256 */
        M(0x1B04 + s, (1u << 16) | (0x12u << 8) | (2u << 4) | 2u);
    M(0x1B08 + s, 0x00030303u);
    M(0x1B0C + s, 0x40000000u);
    M(0x1B10 + s, 256u << 16);
    M(0x1B14 + s, 0x01010000u);
    M(0x1B1C + s, (64u << 16) | 64u);
}

/* s0 / s1: what stages 0 and 1 sample: 0 nothing, 'A', 'B', 'S' B's bytes
 * swizzled, 'Z' B with A's depth buffer over B's bytes. */
static int vkl_case(const struct nv2a_pb_backend *b, const char *who, const char *name,
                    int s0, int s1)
{
    static const float uv[4][2] = {{0, 0}, {64, 0}, {64, 64}, {0, 64}};
    const int zeta = s0 == 'Z';
    const uint32_t want = s0 == 'A' ? 0xFFFF0000u : 0xFF00FF00u;
    uint32_t got;
    int a, k;

    memset(guest(VKL_A), 0x55, 64u * 256u);
    memset(guest(VKL_B), 0x55, 64u * 256u);
    nv2a_pb_set_backend(b);
    /* A, red, and its depth (cleared: the depth's generation is A's). */
    vkl_surf(VKL_A, zeta ? VKL_B : VKL_Z);
    M(0x1D8C, 0xFFFFFF00u);
    M(0x1D90, 0xFFFF0000u);
    M(0x1D94, 0xF3);
    /* B, green, drawn after it: newer than a depth over its bytes. */
    vkl_surf(VKL_B, VKL_Z);
    M(0x1D90, 0xFF00FF00u);
    M(0x1D94, 0xF0);
    /* The draw into A: a program quad, oT0 = oT1 = v9, spare0 = t0. */
    vkl_surf(VKL_A, zeta ? VKL_B : VKL_Z);
    if (zeta) {
        M(0x030C, 1);                          /* DEPTH_TEST_ENABLE: the pass takes the depth */
        M(0x0354, 0x207);                      /* ALWAYS */
        M(0x035C, 0);
    }
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : a == 9 ? 0x22u : 0x02u);
    M(0x1E9C, 0);
    for (k = 0; k < 4; k++) {
        uint32_t i = k >= 2 ? 9u : k ? 3u : 0u;
        uint32_t o = k == 3 ? 10u : k == 2 ? 9u : k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (i << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 3 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);                              /* EXECUTION_MODE: program */
    vkl_stage(0, s0 == 'A' ? VKL_A : VKL_B, 0);
    if (s1)
        vkl_stage(1, s1 == 'A' ? VKL_A : VKL_B, s1 == 'S');
    M(0x1E70, 1u | (s1 ? 1u << 5 : 0u));       /* stage 0 (and 1) PROJECT2D */
    M(0x1E60, 1);
    M(0x0AC0, 0x08200000u);
    M(0x0260, 0x18200000u);
    M(0x1E40, 0x000000C0u);
    M(0x0AA0, 0x000000C0u);
    M(0x0288, 0x0000000Cu);
    M(0x028C, 0x00001C00u);
    for (a = 0; a < 2; a++) {   /* twice: the second's barrier is the 01197 */
        M(0x17FC, 8);
        for (k = 0; k < 4; k++)
            vertex_uv(k == 1 || k == 2 ? 64.0f : 0.0f, k >= 2 ? 64.0f : 0.0f, 0xFFFFFFFFu,
                      uv[k]);
        M(0x17FC, 0);
    }
    M(0x1E94, 0);
    M(0x1E70, 0);
    M(0x1E60, 0);
    M(0x1B0C, 0);
    M(0x1B4C, 0);
    M(0x030C, 0);
    M(0x1760 + 4 * 9, 0x02u);
    if (b->sync_guest)
        b->sync_guest(VKL_A, 256, 64, 64);
    got = ((const uint32_t *)guest(VKL_A))[32 * 64 + 32];
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] vklayout %s %-7s: 0x%08X (want 0x%08X) %s\n", who, name,
            got, want, got == want ? "PASS" : "FAIL");
    return got != want;
}

static int vklayout_case(const struct nv2a_pb_backend *b, const char *who)
{
    int f = 0;
    f += vkl_case(b, who, "self", 'A', 0);
    f += vkl_case(b, who, "self x2", 'A', 'A');
    f += vkl_case(b, who, "other", 'B', 'A');
    f += vkl_case(b, who, "zeta", 'Z', 0);
    f += vkl_case(b, who, "decode", 'B', 'S');
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* A depth buffer read back as a texture (the Double-S.T.E.A.L 2 read,
 * dt_for_zcolor): a Z24S8 zeta cleared to 1000.0 (e8m16 0x88F400) or, fixed,
 * to 0x88F400, a program quad over its left half at window z 2.0 (LESS),
 * then the zeta surface sampled as LIN_A8R8G8B8 into a colour target. The
 * console's zeta memory holds the float words: 2.0 is e8m16 0x800000, read
 * as alpha 0x80, red 0, green 0 [verified: the Depth_buffer
 * DepthFmt_z24_Cn_FZy_*_ZB goldens are the raw zeta surface, and their
 * clear M05502e reads back as the word 0x05502E00]; fixed, the left half is
 * the integer 2. Before, the shader packed z / zmax as fixed point, so a
 * float zeta read back as 0 everywhere. The CPU path keeps depth private
 * (nothing at the zeta address): reported only. Returns the failures. */
#define ZETA_FZ  0x01B00000u   /* float_zread_case: the zeta surface, 64 x 64 */
#define RTT_FZ   0x01B10000u   /* and the colour target that reads it */
#define RTT_FZ2  0x01B20000u   /* and the one its shadow compare draws */
static int float_zread_case(const struct nv2a_pb_backend *b, const char *who, int must)
{
    static const uint32_t w4[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    static const float uv[4][2] = {{0, 0}, {64, 0}, {64, 64}, {0, 64}};
    int f = 0, n, a, k;
    for (n = 0; n < 2; n++) {
        const int fz = n == 0;
        const uint32_t want_l = fz ? 0x80000000u : 0x00000200u, want_r = 0x88F40000u;
        uint32_t l, r, sl, sr;
        memset(guest(ZETA_FZ), 0x55, 64u * 64u * 4u);
        memset(guest(RTT_FZ), 0x55, 64u * 64u * 4u);
        nv2a_pb_set_backend(b);
        identity_composite();
        /* The depth: a 64 x 64 Z24S8 zeta under RTT1. */
        M(0x0200, 64u << 16);
        M(0x0204, 64u << 16);
        M(0x0208, 0x00000128u);
        M(0x020C, (256u << 16) | 256u);
        M(0x0210, RTT1);
        M(0x0214, ZETA_FZ);
        M(0x0304, 0);
        M(0x1B0C, 0);
        M(0x0290, fz ? 1u << 12 : 0u);         /* CONTROL0: Z_FORMAT float */
        clear_rect(0, 0, 63, 63);
        M(0x1D8C, 0x88F40000u);                /* ZSTENCIL_CLEAR_VALUE */
        M(0x1D90, 0xFF000000u);
        M(0x1D94, 0xF3);
        M(0x030C, 1);                          /* DEPTH_TEST_ENABLE */
        M(0x0354, 0x201);                      /* LESS */
        M(0x035C, 1);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        M(0x1E9C, 0);                          /* mov oPos, v0; mov oD0, v3; mov oT0, v9 */
        for (k = 0; k < 3; k++) {
            uint32_t o = k == 2 ? 9u : k ? 3u : 0u;
            M(0x0B00 + 16 * k + 0, 0);
            M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
            M(0x0B00 + 16 * k + 8, 2u << 26);
            M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 2 ? 1u : 0u));
        }
        M(0x1EA0, 0);
        M(0x1E94, 2);                          /* EXECUTION_MODE: program */
        M(0x17FC, 8);                          /* the left half at z 2.0 */
        z_vertex(0.0f, 0.0f, 2.0f, 0xFFFFFFFFu);
        z_vertex(32.0f, 0.0f, 2.0f, 0xFFFFFFFFu);
        z_vertex(32.0f, 64.0f, 2.0f, 0xFFFFFFFFu);
        z_vertex(0.0f, 64.0f, 2.0f, 0xFFFFFFFFu);
        M(0x17FC, 0);
        M(0x030C, 0);
        M(0x035C, 0);
        M(0x0290, 0);
        /* The read: RTT_FZ, stage 0 the zeta surface as LIN_A8R8G8B8, texel
         * coordinates, nearest; spare0 = t0 out. */
        M(0x0210, RTT_FZ);
        clear_rect(0, 0, 63, 63);
        M(0x1D90, 0xFF0000FFu);
        M(0x1D94, 0xF0);
        M(0x1B00, ZETA_FZ);
        M(0x1B04, (1u << 16) | (0x12u << 8) | (2u << 4) | 2u);
        M(0x1B08, 0x00030303u);
        M(0x1B0C, 0x40000000u);
        M(0x1B10, 256u << 16);                 /* CONTROL1: pitch */
        M(0x1B14, 0x01010000u);
        M(0x1B1C, (64u << 16) | 64u);          /* IMAGE_RECT */
        M(0x1760 + 4 * 9, 0x22u);              /* attr9: float2 texel coordinates */
        M(0x1E70, 1u);                         /* stage 0 PROJECT2D */
        M(0x1E60, 1);
        M(0x0AC0, 0x08200000u);
        M(0x0260, 0x18200000u);
        M(0x1E40, 0x000000C0u);
        M(0x0AA0, 0x000000C0u);
        M(0x0288, 0x0000000Cu);
        M(0x028C, 0x00001C00u);
        M(0x17FC, 8);
        vertex_uv(0.0f, 0.0f, w4[0], uv[0]);
        vertex_uv(64.0f, 0.0f, w4[1], uv[1]);
        vertex_uv(64.0f, 64.0f, w4[2], uv[2]);
        vertex_uv(0.0f, 64.0f, w4[3], uv[3]);
        M(0x17FC, 0);
        if (b->sync_guest)
            b->sync_guest(RTT_FZ, 256, 64, 64);
        l = ((const uint32_t *)guest(RTT_FZ))[32 * 64 + 16];
        r = ((const uint32_t *)guest(RTT_FZ))[32 * 64 + 48];
        /* The same zeta as a shadow buffer (LIN DEPTH_X8_Y24_FIXED 0x2E,
         * PROJECT3D, SET_SHADOW_COMPARE_FUNC LESS against r / q = 100): the
         * fixed texel is the word as an integer, so float Z's 2.0 (0x800000)
         * is not below 100 and its half is unlit; fixed Z's 2 is. */
        M(0x0210, RTT_FZ2);
        clear_rect(0, 0, 63, 63);
        M(0x1D90, 0xFF0000FFu);
        M(0x1D94, 0xF0);
        M(0x1B04, (1u << 16) | (0x2Eu << 8) | (2u << 4) | 2u);
        M(0x1E6C, 1);                          /* SHADOW_COMPARE_FUNC: LESS */
        M(0x1E70, 2u);                         /* stage 0 PROJECT3D */
        M(0x1760 + 4 * 9, 0x42u);              /* attr9: float4 */
        M(0x17FC, 8);
        for (k = 0; k < 4; k++) {
            M(0x1818, f2u(k == 1 || k == 2 ? 64.0f : 0.0f));
            M(0x1818, f2u(k >= 2 ? 64.0f : 0.0f));
            M(0x1818, f2u(0.0f));
            M(0x1818, f2u(1.0f));
            M(0x1818, 0xFFFFFFFFu);
            M(0x1818, f2u(k == 1 || k == 2 ? 64.0f : 0.0f));
            M(0x1818, f2u(k >= 2 ? 64.0f : 0.0f));
            M(0x1818, f2u(100.0f));
            M(0x1818, f2u(1.0f));
        }
        M(0x17FC, 0);
        M(0x1E94, 0);
        M(0x1E70, 0);
        M(0x1E60, 0);
        M(0x1E6C, 0);
        M(0x1B0C, 0);
        M(0x1B08, 0x00000101u);
        M(0x1760 + 4 * 9, 0x02u);
        if (b->sync_guest)
            b->sync_guest(RTT_FZ2, 256, 64, 64);
        sl = ((const uint32_t *)guest(RTT_FZ2))[32 * 64 + 16] & 0xFFFFFFu;
        sr = ((const uint32_t *)guest(RTT_FZ2))[32 * 64 + 48] & 0xFFFFFFu;
        fprintf(stderr, "[backend-smoke] zeta shadow %s %s: left 0x%06X (want 0x%06X), right 0x%06X"
                " (want 0x000000) %s\n", who, fz ? "float" : "fixed", sl, fz ? 0u : 0xFFFFFFu, sr,
                sl == (fz ? 0u : 0xFFFFFFu) && sr == 0u ? "PASS" : must ? "FAIL" : "(reported, not failed)");
        f += must && (sl != (fz ? 0u : 0xFFFFFFu) || sr != 0u);
        fprintf(stderr, "[backend-smoke] zeta read %s %s: left 0x%08X (want 0x%08X), right 0x%08X"
                " (want 0x%08X) %s\n", who, fz ? "float" : "fixed", l, want_l, r, want_r,
                l == want_l && r == want_r ? "PASS" : must ? "FAIL" : "(reported, not failed)");
        f += must && (l != want_l || r != want_r);
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* A Z24S8 depth buffer read as a LIN_Y16 texture twice its width, as
 * Midtown Madness 3 reads its 640x480 D24S8 buffer as 1280x480 Y16 (xemu
 * issue #1771; nv2a_zcolor_kind 2): a 64 x 64 fixed zeta cleared to
 * 0xC8D9EA (stencil 0), a program quad over its left half at window z
 * 0xA1B280 (LESS), then the zeta surface sampled as a 128 x 64 Y16 texture
 * (pitch 256, texel coordinates, nearest) into a 128 x 64 target. Texel 2i
 * is dword i's low half (depth bits 0-7 over the stencil), 2i + 1 its high
 * half (depth bits 8-23); a Y16 texel is (a 1, r 1, g high byte, b low
 * byte) (nv2a_tex_decode_texel 0x35). Before, the GPU paths uploaded the
 * guest bytes (never written: 0x55) and the cpu read Y16 as grey. Returns
 * the failures. */
static int zread_y16_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const float uv[4][2] = {{0, 0}, {128, 0}, {128, 64}, {0, 64}};
    static const int xs[4] = { 32, 33, 96, 97 };
    static const uint32_t want[4] = { 0xFFFF8000u, 0xFFFFA1B2u, 0xFFFFEA00u, 0xFFFFC8D9u };
    const float zl = (float)0xA1B280;
    int f = 0, a, k;
    memset(guest(ZETA_FZ), 0x55, 64u * 64u * 4u);
    memset(guest(RTT_FZ), 0x55, 128u * 64u * 4u);
    nv2a_pb_set_backend(b);
    identity_composite();
    M(0x0200, 64u << 16);
    M(0x0204, 64u << 16);
    M(0x0208, 0x00000128u);                /* A8R8G8B8, Z24S8 */
    M(0x020C, (256u << 16) | 256u);
    M(0x0210, RTT1);
    M(0x0214, ZETA_FZ);
    M(0x0304, 0);
    M(0x1B0C, 0);
    M(0x0290, 0);                          /* CONTROL0: fixed Z */
    clear_rect(0, 0, 63, 63);
    M(0x1D8C, 0xC8D9EA00u);                /* ZSTENCIL_CLEAR_VALUE */
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);
    M(0x030C, 1);                          /* DEPTH_TEST_ENABLE */
    M(0x0354, 0x201);                      /* LESS */
    M(0x035C, 1);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    M(0x1E9C, 0);                          /* mov oPos, v0; mov oD0, v3; mov oT0, v9 */
    for (k = 0; k < 3; k++) {
        uint32_t o = k == 2 ? 9u : k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 2 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);                          /* EXECUTION_MODE: program */
    M(0x17FC, 8);                          /* the left half at z 0xA1B280 */
    z_vertex(0.0f, 0.0f, zl, 0xFFFFFFFFu);
    z_vertex(32.0f, 0.0f, zl, 0xFFFFFFFFu);
    z_vertex(32.0f, 64.0f, zl, 0xFFFFFFFFu);
    z_vertex(0.0f, 64.0f, zl, 0xFFFFFFFFu);
    M(0x17FC, 0);
    M(0x030C, 0);
    M(0x035C, 0);
    /* The read: a 128 x 64 target, stage 0 the zeta as LIN_Y16 128 x 64. */
    M(0x0200, 128u << 16);
    M(0x020C, (256u << 16) | 512u);
    M(0x0210, RTT_FZ);
    clear_rect(0, 0, 127, 63);
    M(0x1D90, 0xFF0000FFu);
    M(0x1D94, 0xF0);
    M(0x1B00, ZETA_FZ);
    M(0x1B04, (1u << 16) | (0x35u << 8) | (2u << 4) | 2u);
    M(0x1B08, 0x00030303u);
    M(0x1B0C, 0x40000000u);
    M(0x1B10, 256u << 16);                 /* CONTROL1: pitch */
    M(0x1B14, 0x01010000u);
    M(0x1B1C, (128u << 16) | 64u);         /* IMAGE_RECT */
    M(0x1760 + 4 * 9, 0x22u);              /* attr9: float2 texel coordinates */
    M(0x1E70, 1u);                         /* stage 0 PROJECT2D */
    M(0x1E60, 1);
    M(0x0AC0, 0x08200000u);
    M(0x0260, 0x18200000u);
    M(0x1E40, 0x000000C0u);
    M(0x0AA0, 0x000000C0u);
    M(0x0288, 0x0000000Cu);
    M(0x028C, 0x00001C00u);
    M(0x17FC, 8);
    for (k = 0; k < 4; k++)
        vertex_uv(uv[k][0], uv[k][1], 0xFFFFFFFFu, uv[k]);
    M(0x17FC, 0);
    M(0x1E94, 0);
    M(0x1E70, 0);
    M(0x1E60, 0);
    M(0x1B0C, 0);
    M(0x1B08, 0x00000101u);
    M(0x1760 + 4 * 9, 0x02u);
    if (b->sync_guest)
        b->sync_guest(RTT_FZ, 512, 128, 64);
    for (k = 0; k < 4; k++) {
        uint32_t px = ((const uint32_t *)guest(RTT_FZ))[32 * 128 + xs[k]];
        fprintf(stderr, "[backend-smoke] zeta read as Y16 %s x %d: 0x%08X (want 0x%08X) %s\n",
                who, xs[k], px, want[k], px == want[k] ? "PASS" : "FAIL");
        f += px != want[k];
    }
    nv2a_pb_set_backend(NULL);
    M(0x020C, (256u << 16) | 256u);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* SET_ZMIN_MAX_CONTROL (0x1D78) against SET_CLIP_MIN 10 / SET_CLIP_MAX 100,
 * depth test off, as nxdk_pgraph_tests' ZMinMaxControl scenes (the
 * hw_goldens zminmax_Ctrl_* frames are the evidence): ZCLAMP_EN CULL
 * (bits 7:4 = 0) drops each fragment whose depth is outside the range;
 * CLAMP (1) drops none; CULL_NEAR_FAR (bit 0) drops a primitive whose
 * window z are all below or all above; W-buffered (CONTROL0 bit 16) the
 * per-fragment depth is w, the near/far test still z. White quads through
 * a pass-through program into a black 64 x 64 target; columns probed on
 * row 32. Before: cpu culled nothing, no path did CULL_NEAR_FAR, and the
 * GPU paths culled a W-buffer's z for its w. Returns the failures. */
static void zw_vertex(float x, float y, float z, float w)
{
    M(0x1818, f2u(x));
    M(0x1818, f2u(y));
    M(0x1818, f2u(z));
    M(0x1818, f2u(w));
    M(0x1818, 0xFFFFFFFFu);
}

static void zw_quad(float x0, float x1, float z0, float z1, float w0, float w1)
{
    M(0x17FC, 8);                          /* QUADS */
    zw_vertex(x0, 0.0f, z0, w0);
    zw_vertex(x1, 0.0f, z1, w1);
    zw_vertex(x1, 64.0f, z1, w1);
    zw_vertex(x0, 64.0f, z0, w0);
    M(0x17FC, 0);
}

static int zminmax_case(const struct nv2a_pb_backend *b, const char *who)
{
    /* mode, CONTROL0, then the columns probed and whether each is lit */
    static const struct { const char *what; uint32_t mode, c0; int cols[3], lit[3]; } t[5] = {
        {"ZCULL, z 0..150",                0x00, 0,         {2, 20, 50}, {0, 1, 0}},
        {"ZCLAMP, z 0..150",               0x10, 0,         {2, 20, 50}, {1, 1, 1}},
        {"NEARFAR ZCLAMP, z 5 | 5..50",    0x11, 0,         {10, 34, 60}, {0, 1, 1}},
        {"WBuf ZCULL, w 1 | 50, z 50",     0x00, 1u << 16,  {10, 34, 60}, {0, 1, 1}},
        {"WBuf NEARFAR ZCULL, z 5, w 50",  0x01, 1u << 16,  {10, 34, 60}, {0, 0, 0}},
    };
    int f = 0, n, a, k;
    for (n = 0; n < 5; n++) {
        char got[4] = "...", want[4] = "...";
        memset(guest(RTT1), 0x55, 64u * 64u * 4u);
        nv2a_pb_set_backend(b);
        identity_composite();
        M(0x0200, 64u << 16);
        M(0x0204, 64u << 16);
        M(0x0208, 0x00000128u);
        M(0x020C, (256u << 16) | 256u);
        M(0x0210, RTT1);
        M(0x0214, 0x02400000u);
        M(0x0304, 0);
        M(0x1B0C, 0);
        clear_rect(0, 0, 63, 63);
        M(0x1D90, 0xFF000000u);
        M(0x1D94, 0xF0);
        M(0x030C, 0);                          /* depth test off */
        M(0x0394, f2u(10.0f));                 /* CLIP_MIN */
        M(0x0398, f2u(100.0f));                /* CLIP_MAX */
        M(0x1D78, t[n].mode);
        M(0x0290, t[n].c0);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        M(0x1E9C, 0);                          /* mov oPos, v0; mov oD0, v3 */
        for (k = 0; k < 2; k++) {
            uint32_t o = k ? 3u : 0u;
            M(0x0B00 + 16 * k + 0, 0);
            M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
            M(0x0B00 + 16 * k + 8, 2u << 26);
            M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 1 ? 1u : 0u));
        }
        M(0x1EA0, 0);
        M(0x1E94, 2);                          /* EXECUTION_MODE: program */
        switch (n) {
        case 0: case 1: zw_quad(0.0f, 64.0f, 0.0f, 150.0f, 1.0f, 1.0f); break;
        case 2:
            zw_quad(0.0f, 32.0f, 5.0f, 5.0f, 1.0f, 1.0f);
            zw_quad(32.0f, 64.0f, 5.0f, 50.0f, 1.0f, 1.0f);
            break;
        case 3:
            zw_quad(0.0f, 32.0f, 50.0f, 50.0f, 1.0f, 1.0f);
            zw_quad(32.0f, 64.0f, 50.0f, 50.0f, 50.0f, 50.0f);
            break;
        default: zw_quad(0.0f, 64.0f, 5.0f, 5.0f, 50.0f, 50.0f); break;
        }
        M(0x1E94, 0);
        M(0x0290, 0);
        M(0x1D78, 1);
        M(0x0394, f2u(0.0f));
        M(0x0398, f2u(16777215.0f));
        if (b->sync_guest)
            b->sync_guest(RTT1, 256, 64, 64);
        for (k = 0; k < 3; k++) {
            uint32_t px = ((const uint32_t *)guest(RTT1))[32 * 64 + t[n].cols[k]] & 0xFFFFFFu;
            got[k] = px == 0xFFFFFFu ? '#' : px == 0 ? '.' : '?';
            want[k] = t[n].lit[k] ? '#' : '.';
        }
        fprintf(stderr, "[backend-smoke] zminmax %s %s: columns %d %d %d %s (want %s) %s\n",
                who, t[n].what, t[n].cols[0], t[n].cols[1], t[n].cols[2], got, want,
                strcmp(got, want) ? "FAIL" : "PASS");
        f += strcmp(got, want) != 0;
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* Depth seeded from guest memory (branch surfsync; rtaranu 5830e9b's case,
 * OutRun 2's tyre smoke). A zeta surface is the title's memory on the
 * console: depth the title wrote there itself, with the CPU or through a
 * colour pass, is what a draw tests against. Before, every path made a new
 * depth buffer at the far plane (cpu, Vulkan, native alike) and kept a
 * buffer's depth while the title rewrote its bytes. A 64 x 64 colour target,
 * black, a white quad over it through a pass-through program at window z
 * 0x800000 (Z16: 0x8000), LESS, depth writes off; columns 16 and 48 of row
 * 32 probed:
 *   cpu Z24S8    the zeta bytes written by the CPU: left near, right far
 *   cpu Z16      the same, Z16
 *   swizzled     the same, a swizzled Z24S8 surface (and colour target)
 *   stencil      depth far everywhere, stencil 5 left, 0 right; depth test
 *                off, stencil EQUAL 5
 *   colour pass  the zeta's memory drawn first as an A8R8G8B8 target
 *                (cleared 0x40000000 left, 0xC0000000 right)
 *   rewritten    a depth buffer cleared far and flipped, then the title
 *                writes near into its left half: the next flip's draw
 *   resized      a depth buffer cleared near (64 x 64), then the same zeta
 *                under another target 32 wide (a new buffer there: the
 *                first one's depth written back, then seeded) -- both
 *                columns of the narrow quad must fail
 *   colour pass, window  the zeta's RAM bytes near left, far right; a colour
 *                pass at the same offset through the contiguous window
 *                (0x80000000 +), the opposite: this runtime keeps the window
 *                apart from RAM by default (xbox_memory_layout.c), so the seed
 *                takes the RAM bytes on every path, and the GPU paths do not
 *                write the window's target back for it (no wait; Wreckless's
 *                mission, nv2a_rt_seeds_zeta). On the console the two alias,
 *                and with RECOMP_DEBUG=mem_alias=1 they do here too (ctest
 *                nv2a_backend_smoke_zseed_alias): filling the window fills the
 *                RAM bytes, the colour pass is what the zeta holds, so every
 *                path takes its depths (left far, right near: "#."), and the
 *                Vulkan backend seeds them on the card from the target's image
 *                without writing it back (dt_seed_gpu; not with
 *                RECOMP_DEBUG=zseed_gpu=0).
 *   arena zeta   the zeta's offset an arena block's, which resolves into the
 *                window as its colour pass does (Wreckless's mission): RAM at
 *                the offset near left, far right, the colour pass the
 *                opposite. Every renderer reads the window, the colour pass
 *                ("#."). With RECOMP_DEBUG=zeta_window=0 (ctest
 *                nv2a_backend_smoke_zseed_zwin0) the GPU renderers read RAM
 *                (".#", "#." under mem_alias) and the CPU renderer seeds
 *                nothing there ("##").
 * Returns the failures. */
#define ZS_RT 0x01C00000u
#define ZS_RT2 0x01BC0000u
#define ZS_Z  0x01C10000u   /* + 0x10000 a sub-case */
#define ZS_WIN 0x80000000u  /* the contiguous window: its own storage here */

static void zs_fill(uint32_t zeta, int z16, int swz, uint32_t left, uint32_t right)
{
    uint32_t x, y, mx = 0, my = 0;
    if (swz)
        xbox_swizzle_masks(64, 64, &mx, &my);
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            uint32_t v = x < 32 ? left : right;
            size_t o = swz ? (size_t)(swizzle_deposit(x, mx) | swizzle_deposit(y, my))
                           : (size_t)y * 64u + x;
            if (z16) {
                uint16_t v16 = (uint16_t)v;
                memcpy(guest(zeta) + o * 2u, &v16, 2);
            } else {
                memcpy(guest(zeta) + o * 4u, &v, 4);
            }
        }
}

static void zs_surface(uint32_t zeta, int z16, int swz, uint32_t cw)
{
    identity_composite();
    M(0x0200, cw << 16);
    M(0x0204, 64u << 16);
    M(0x0208, swz ? 0x06060228u : z16 ? 0x00000118u : 0x00000128u);
    M(0x020C, ((z16 ? 128u : 256u) << 16) | 256u);
    M(0x0210, ZS_RT);
    M(0x0214, zeta);
    M(0x0304, 0);
    M(0x1B0C, 0);
    M(0x0290, 0);
    clear_rect(0, 0, 63, 63);
}

static void zs_program(void)
{
    int a, k;
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    M(0x1E9C, 0);                          /* mov oPos, v0; mov oD0, v3 */
    for (k = 0; k < 2; k++) {
        uint32_t o = k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 1 ? 1u : 0u));
    }
    M(0x1EA0, 0);
}

/* A colour target and a depth buffer over the same bytes, both drawn since guest
 * memory had them, then guest memory read (guest_write's `before`, which is the
 * same sync as a texture's or a vertex array's): the bytes they share are the
 * later one's, whichever that is. The depth buffer was always written first, so
 * an older colour target went over it. A 64 x 64 colour target at WO_C(n), the
 * depth buffer of the same size 4096 bytes up:
 *   0 colour cleared, then depth       1 depth cleared, then colour
 *   2, 3 as 0 and 1 with a flip between and after: the first one's write must
 *        not look like the title rewriting the second one's bytes
 *   4 as 0, the depth cleared while another colour target is bound
 *   5 .. 9 the same read by the CPU (sync_guest), which wrote the colour first
 *   10 as 1, then a draw that writes no colour and only tests the stencil: the
 *        depth buffer is no newer for it
 * Returns the failures. */
#define WO_C(n)  (0x01E00000u + 0x10000u * (uint32_t)(n))   /* its own targets a case */
#define WO_Z(n)  (WO_C(n) + 0x1000u)
#define WO_RT(n) (WO_C(n) + 0x8000u)

static void wo_surface(uint32_t colour, uint32_t zeta)
{
    zs_surface(zeta, 0, 0, 64);
    M(0x0210, colour);
    M(0x030C, 0);
    M(0x032C, 0);
}

static int wborder_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t Z = 0x40000005u, C = 0xFF112233u;
    int f = 0, n;
    if (!b->guest_write) {
        fprintf(stderr, "[backend-smoke] wborder %s: no guest_write\n", who);
        return 1;
    }
    for (n = 0; n < 11; n++) {
        const int how = n == 10 ? 1 : n % 5, zlast = how != 1 && how != 3;
        uint32_t lone_c, both, lone_z, want = zlast ? Z : C;
        int k, bad;
        nv2a_pb_set_backend(b);
        memset(guest(WO_C(n)), 0, 0x5000);
        wo_surface(WO_C(n), WO_Z(n));
        /* Both made and written back before, the depth buffer last: what the
         * case then writes of the one changes bytes the other knows. */
        M(0x1D90, 0xFF000001u);
        M(0x1D94, 0xF0);
        M(0x1D8C, 0x10000000u);
        M(0x1D94, 0x3);
        b->guest_write(WO_C(n), 0x5000, 0);
        M(0x012C, 0);
        M(0x0130, 0);
        for (k = 0; k < 2; k++) {
            if ((k == 1) == zlast) {
                if (how == 4)
                    wo_surface(WO_RT(n), WO_Z(n));
                M(0x1D8C, Z);
                M(0x1D94, 0x3);
            } else {
                M(0x1D90, C);
                M(0x1D94, 0xF0);
            }
            if (how == 2 || how == 3) {
                M(0x012C, 0);                  /* FLIP_INCREMENT_WRITE */
                M(0x0130, 0);                  /* FLIP_STALL */
            }
        }
        if (n == 10) {
            const float zq = (float)0x800000;
            zs_program();
            M(0x0358, 0);                      /* no colour written */
            M(0x030C, 0);
            M(0x032C, 1);                      /* STENCIL_TEST_ENABLE */
            M(0x0364, 0x202);                  /* EQUAL */
            M(0x0368, 5);
            M(0x036C, 0xFF);
            M(0x0360, 0xFF);
            M(0x0370, 0x1E00);                 /* KEEP, KEEP, KEEP */
            M(0x0374, 0x1E00);
            M(0x0378, 0x1E00);
            M(0x035C, 0);                      /* depth writes off */
            M(0x1E94, 2);                      /* EXECUTION_MODE: program */
            zw_quad(0.0f, 64.0f, zq, zq, 1.0f, 1.0f);
            M(0x1E94, 0);
            M(0x032C, 0);
            M(0x035C, 1);
            M(0x0358, 0x01010101u);
        }
        if (n < 5 || n == 10)
            b->guest_write(WO_C(n), 0x5000, 0);
        else
            b->sync_guest(WO_C(n), 256, 64, 64);
        memcpy(&lone_c, guest(WO_C(n) + 0x800u), 4);
        memcpy(&both, guest(WO_Z(n) + 0x800u), 4);
        memcpy(&lone_z, guest(WO_Z(n) + 0x3800u), 4);
        bad = lone_c != C || both != want || lone_z != Z;
        fprintf(stderr, "[backend-smoke] wborder %s %d: colour's 0x%08X, shared 0x%08X (want"
                " 0x%08X), depth's 0x%08X %s\n", who, n, lone_c, both, want, lone_z,
                bad ? "FAIL" : "PASS");
        f += bad;
        b->guest_write(WO_C(n), 0x5000, 1);       /* the colour target goes */
        b->guest_write(WO_RT(n), 0x4000, 1);
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* The title rewrites a target's bytes, and it is cleared, with flips around
 * both; then guest memory is read (guest_write's `before`). A clear after the
 * rewrite is what memory holds; a rewrite after the clear stays; a clear of a
 * part leaves the title's bytes outside it. The depth buffer kept its record of
 * its bytes from before the clear, and was dropped as rewritten. Returns the
 * failures. */
#define RW_AT(n) (0x01F00000u + 0x10000u * (uint32_t)(n))

static void rw_flip(void)
{
    M(0x012C, 0);                              /* FLIP_INCREMENT_WRITE */
    M(0x0130, 0);                              /* FLIP_STALL */
}

static int rewrite_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const char *const what[7] = {
        "depth, rewritten then cleared", "depth, cleared then rewritten",
        "depth, rewritten then part cleared", "colour, rewritten then cleared",
        "colour, cleared then rewritten", "colour, rewritten then part cleared",
        "depth, cleared, rewritten, cleared in one flip"
    };
    static const uint32_t V[2] = { 0x40000005u, 0xFF112233u }, TITLE = 0x77777777u;
    int f = 0, n;
    for (n = 0; n < 7; n++) {
        const int colour = n >= 3 && n < 6, how = n % 3;
        const uint32_t at = RW_AT(n), v = V[colour];
        uint32_t in, out, want_out = how ? TITLE : v;
        int k, bad;
        nv2a_pb_set_backend(b);
        memset(guest(at), 0, 0x4000);
        zs_surface(colour ? RW_AT(n) + 0x8000u : at, 0, 0, 64);
        M(0x0210, colour ? at : RW_AT(n) + 0x8000u);
        M(0x030C, 0);
        M(0x032C, 0);
        for (k = 0; k < 2; k++) {              /* made, then the case's own clear */
            if (k && how != 1) {
                if (n == 6) {
                    M(0x1D8C, 0x20000000u);
                    M(0x1D94, 0x3);
                }
                memset(guest(at), 0x77, 0x4000);
                if (n != 6)
                    rw_flip();
            }
            if (k && how == 2)
                clear_rect(0, 0, 63, 31);
            M(colour ? 0x1D90 : 0x1D8C, k ? v : 0x10000000u);
            M(0x1D94, colour ? 0xF0 : 0x3);
            clear_rect(0, 0, 63, 63);
            rw_flip();
            if (k && how == 1) {
                memset(guest(at), 0x77, 0x4000);
                rw_flip();
            }
            b->guest_write(at, 0x4000, 0);
        }
        memcpy(&in, guest(at + 8u * 256u + 32u), 4);
        memcpy(&out, guest(at + 48u * 256u + 32u), 4);
        /* A depth clear of a part clears all of the buffer on the card, which
         * is then dropped for the title's bytes: only those are looked at. */
        bad = out != want_out || (n != 2 && in != (how == 1 ? TITLE : v));
        fprintf(stderr, "[backend-smoke] wborder %s %s: 0x%08X, 0x%08X below %s\n", who, what[n],
                in, out, bad ? "FAIL" : "PASS");
        f += bad;
        b->guest_write(at, 0x4000, 1);
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

static int zseed_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const char *const what[9] = {
        "cpu Z24S8", "cpu Z16", "swizzled", "stencil", "colour pass", "rewritten", "resized",
        "colour pass, window", "arena zeta"
    };
    static const char *const want_[9] = { ".#", ".#", ".#", "#.", ".#", ".#", "..", ".#", ".#" };
    static uint32_t arena;
    const char *want[9];
    const char *zw = recomp_env(RENV_ZETA_WINDOW);
    const int zwin = !(zw && zw[0] == '0');
    const int gpu = strcmp(who, "cpu") != 0, alias = xbox_MemAliasOn();
    const char *zg = recomp_env(RENV_ZSEED_GPU);
    const int on_card = alias && !strcmp(who, "vulkan") && !(zg && zg[0] == '0');
    int f = 0, n;
    memcpy(want, want_, sizeof want);
    if (alias)
        want[7] = "#.";
    /* 8: the zeta's offset an arena block's (it resolves into the window, as
     * its colour pass does): RAM at that offset near left, far right; the
     * colour pass the opposite. The GPU renderers read RAM by default; with
     * zeta_window (or mem_alias, where the two are one) the window: the
     * colour pass. The CPU renderer seeds nothing outside RAM by default
     * (far plane: "##"). */
    if (!arena)
        arena = xbox_ContiguousAllocEx(64u * 64u * 4u, 4096, 0, 0xFFFFFFFFu) - ZS_WIN;
    want[8] = zwin || (gpu && alias) ? "#." : gpu ? ".#" : "##";
    for (n = 0; n < 9; n++) {
        const uint32_t zeta = n == 8 ? arena : ZS_Z + 0x10000u * (uint32_t)n;
        const int z16 = n == 1, swz = n == 2;
        const float zq = z16 ? (float)0x8000 : (float)0x800000;
        char got[3] = "..";
        int k;
        memset(guest(ZS_RT), 0x55, 64u * 64u * 4u);
        memset(guest(zeta), 0, 64u * 64u * 4u);
        if (n == 0 || n == 2 || n == 7 || n == 8)
            zs_fill(zeta, 0, swz, 0x40000000u, 0xC0000000u);
        else if (n == 1)
            zs_fill(zeta, 1, 0, 0x4000u, 0xC000u);
        else if (n == 3)
            zs_fill(zeta, 0, 0, 0xFFFFFF05u, 0xFFFFFF00u);
        nv2a_pb_set_backend(b);
        if (n == 7)
            memset(guest(ZS_WIN + zeta), 0x55, 64u * 64u * 4u);
        if (n == 4 || n == 7 || n == 8) {
            /* The colour pass: the zeta's bytes drawn as a target first
             * (7: through the contiguous window, the opposite depths). */
            identity_composite();
            M(0x0200, 64u << 16);
            M(0x0204, 64u << 16);
            M(0x0208, 0x00000128u);
            M(0x020C, (256u << 16) | 256u);
            M(0x0210, n == 7 ? ZS_WIN + zeta : zeta);
            M(0x0214, 0x02400000u);
            M(0x0304, 0);
            M(0x1B0C, 0);
            clear_rect(0, 0, 31, 63);
            M(0x1D90, n >= 7 ? 0xC0000000u : 0x40000000u);
            M(0x1D94, 0xF0);
            clear_rect(32, 0, 63, 63);
            M(0x1D90, n >= 7 ? 0x40000000u : 0xC0000000u);
            M(0x1D94, 0xF0);
        }
        zs_surface(zeta, z16, swz, 64);
        if (n == 5 || n == 6) {
            M(0x1D8C, n == 5 ? 0xFFFFFF00u : 0x40000000u);
            M(0x1D90, 0xFF000000u);
            M(0x1D94, 0xF3);
        }
        if (n == 5) {
            M(0x012C, 0);                      /* FLIP_INCREMENT_WRITE */
            M(0x0130, 0);                      /* FLIP_STALL */
            zs_fill(zeta, 0, 0, 0x40000000u, 0xFFFFFF00u);
        }
        if (n == 6) {
            /* Another target 32 wide: on the GPU paths a new depth buffer
             * (they key it by the target's size). */
            memset(guest(ZS_RT2), 0x55, 64u * 64u * 4u);
            zs_surface(zeta, 0, 0, 32);
            M(0x0210, ZS_RT2);
        }
        M(0x1D90, 0xFF000000u);
        M(0x1D94, 0xF0);
        zs_program();
        if (n == 3) {
            M(0x030C, 0);
            M(0x032C, 1);                      /* STENCIL_TEST_ENABLE */
            M(0x0364, 0x202);                  /* EQUAL */
            M(0x0368, 5);
            M(0x036C, 0xFF);
            M(0x0360, 0);
        } else {
            M(0x030C, 1);                      /* DEPTH_TEST_ENABLE */
            M(0x0354, 0x201);                  /* LESS */
        }
        M(0x035C, 0);                          /* depth writes off */
        M(0x1E94, 2);                          /* EXECUTION_MODE: program */
        zw_quad(0.0f, n == 6 ? 32.0f : 64.0f, zq, zq, 1.0f, 1.0f);
        M(0x1E94, 0);
        M(0x030C, 0);
        M(0x032C, 0);
        M(0x0360, 0xFF);
        M(0x035C, 1);
        if (n == 7 && gpu && (!alias || on_card)) {
            /* The seed read the RAM bytes, which the window's target does
             * not write: it was not written back for it (nothing to wait
             * for), its bytes still the filler. With mem_alias, Vulkan
             * seeds from the target's image on the card: no write-back
             * either. */
            uint32_t w0;
            memcpy(&w0, guest(ZS_WIN + zeta), 4);
            if (w0 != 0x55555555u) {
                fprintf(stderr, "[backend-smoke] zseed %s %s: the window's target was written"
                        " back for the seed (0x%08X) FAIL\n", who, what[n], w0);
                f++;
            }
        }
        if (b->sync_guest)
            b->sync_guest(n == 6 ? ZS_RT2 : ZS_RT, 256, n == 6 ? 32 : 64, 64);
        for (k = 0; k < 2; k++) {
            uint32_t x = k ? (n == 6 ? 24u : 48u) : 16u, px;
            size_t o = 32u * 64u + x;
            if (swz) {
                uint32_t mx, my;
                xbox_swizzle_masks(64, 64, &mx, &my);
                o = swizzle_deposit(x, mx) | swizzle_deposit(32, my);
            }
            px = ((const uint32_t *)guest(n == 6 ? ZS_RT2 : ZS_RT))[o] & 0xFFFFFFu;
            got[k] = px == 0xFFFFFFu ? '#' : px == 0 ? '.' : '?';
        }
        fprintf(stderr, "[backend-smoke] zseed %s %s: columns %s (want %s) %s\n", who, what[n],
                got, want[n], strcmp(got, want[n]) ? "FAIL" : "PASS");
        f += strcmp(got, want[n]) != 0;
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* RECOMP_DEBUG=wbuf_earlyz (branch surfsync, nv2a_wbuf_e): the same
 * W-buffered scene drawn with the mode off and on, on the GPU renderers,
 * the frames compared pixel for pixel. A 64 x 64 target, CONTROL0 W, the
 * depth cleared far, then through a pass-through program, LESS with writes:
 * A red, w 10 at the left edge to 90 at the right (its depth per pixel is
 * the perspective-correct w, the test's sharp edge); B green at w 50 (over
 * A's right part); C blue, A again under EQUAL (A's surviving part, the
 * two passes' depths alike); D yellow, B again under LESS with polygon
 * offset bias -16 (the per-pixel E path when combiners are programmed). With
 * rc, a combiner stage passing the diffuse colour (the fragment shader of a
 * W draw writes depth today); without, the basic fragment shader (it does
 * not). *px gets the frame (64 x 64). */
static void wq(float x0, float x1, float w0, float w1, uint32_t c)
{
    int a;
    M(0x17FC, 8);
    for (a = 0; a < 4; a++) {
        const int r = a == 1 || a == 2;
        M(0x1818, f2u(r ? x1 : x0));
        M(0x1818, f2u(a >= 2 ? 64.0f : 0.0f));
        M(0x1818, f2u(0.0f));
        M(0x1818, f2u(r ? w1 : w0));
        M(0x1818, c);
    }
    M(0x17FC, 0);
}

static void wbuf_scene(const struct nv2a_pb_backend *b, int rc, uint32_t *px)
{
    int a, k;
    memset(guest(RTT1), 0x55, 64u * 64u * 4u);
    nv2a_pb_set_backend(b);
    identity_composite();
    M(0x0200, 64u << 16);
    M(0x0204, 64u << 16);
    M(0x0208, 0x00000128u);
    M(0x020C, (256u << 16) | 256u);
    M(0x0210, RTT1);
    M(0x0214, 0x02400000u);
    M(0x0304, 0);
    M(0x1B0C, 0);
    clear_rect(0, 0, 63, 63);
    M(0x0290, 1u << 16);                   /* CONTROL0: W-buffered */
    M(0x0394, f2u(0.0f));                  /* CLIP_MIN */
    M(0x0398, f2u(16777215.0f));           /* CLIP_MAX: w over it is stored */
    M(0x1D8C, 0xFFFFFF00u);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    M(0x1E9C, 0);                          /* mov oPos, v0; mov oD0, v3 */
    for (k = 0; k < 2; k++) {
        uint32_t o = k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 1 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);
    if (rc) {                              /* spare0 = diffuse * 1; out = spare0 */
        M(0x1E60, 1);
        M(0x0AC0, (4u << 24) | 0x00200000u);
        M(0x0260, ((0x10u | 4u) << 24) | 0x00200000u);
        M(0x1E40, 0x000000C0u);
        M(0x0AA0, 0x000000C0u);
        M(0x0288, 0x0000000Cu);
        M(0x028C, 0x00001C00u);
    }
    M(0x030C, 1);
    M(0x035C, 1);
    M(0x0354, 0x201);                      /* LESS */
    wq(0.0f, 64.0f, 10.0f, 90.0f, 0xFFFF0000u);
    wq(0.0f, 64.0f, 50.0f, 50.0f, 0xFF00FF00u);
    M(0x0354, 0x202);                      /* EQUAL */
    wq(0.0f, 64.0f, 10.0f, 90.0f, 0xFF0000FFu);
    M(0x0354, 0x201);
    M(0x0338, 1);                          /* POLY_OFFSET_FILL */
    M(0x0388, f2u(-16.0f));
    wq(0.0f, 64.0f, 50.0f, 50.0f, 0xFFFFFF00u);
    M(0x0338, 0);
    M(0x0388, 0);
    M(0x030C, 0);
    M(0x1E94, 0);
    M(0x0290, 0);
    if (rc) {
        M(0x1E60, 0);
        M(0x0288, 0);
        M(0x028C, 0);
    }
    if (b->sync_guest)
        b->sync_guest(RTT1, 256, 64, 64);
    memcpy(px, guest(RTT1), 64u * 64u * 4u);
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
}

/* Off against on for one renderer; the pixels that differ, and row 32,
 * reported. C covers what is left of A and D what is left of B, so a frame
 * shows blue then yellow; where they meet is A's w = 34 (D's offset w): x
 * 19.2 when the depth runs linearly across the screen (the basic fragment
 * shader before), x 50.8 with each pixel's own w (the combiners' depth
 * write before; E in this mode either way). Fails when a frame lacks blue
 * or yellow (the scene broke), not on a difference: the mode is off by
 * default until the goldens say it moves no pixel. */
static int wbuf_case(const struct nv2a_pb_backend *b, const char *who)
{
    static uint32_t off[64 * 64], on[64 * 64];
    int rc, f = 0;
    for (rc = 0; rc < 2; rc++) {
        int i, d = 0, seen[2][3] = {{0}};
        nv2a_wbuf_earlyz_test_set(0);
        wbuf_scene(b, rc, off);
        nv2a_wbuf_earlyz_test_set(1);
        wbuf_scene(b, rc, on);
        nv2a_wbuf_earlyz_test_set(-1);
        {   /* row 32, a letter a pixel: r g b y, k black, ? other */
            char row[2][65];
            int x, m;
            for (m = 0; m < 2; m++) {
                for (x = 0; x < 64; x++) {
                    uint32_t p = (m ? on : off)[32 * 64 + x] & 0xFFFFFFu;
                    row[m][x] = p == 0xFF0000u ? 'r' : p == 0x00FF00u ? 'g' : p == 0x0000FFu ? 'b'
                              : p == 0xFFFF00u ? 'y' : p == 0 ? 'k' : '?';
                }
                row[m][64] = 0;
            }
            fprintf(stderr, "[backend-smoke] wbuf_earlyz %s %s row 32 off %s\n"
                    "[backend-smoke] wbuf_earlyz %s %s row 32 on  %s\n", who,
                    rc ? "combiners" : "basic fs", row[0], who, rc ? "combiners" : "basic fs",
                    row[1]);
        }
        for (i = 0; i < 64 * 64; i++) {
            uint32_t p[2] = { off[i] & 0xFFFFFFu, on[i] & 0xFFFFFFu };
            int m;
            d += p[0] != p[1];
            for (m = 0; m < 2; m++) {
                seen[m][0] |= p[m] == 0x0000FFu || p[m] == 0xFFFF00u;
                seen[m][1] |= p[m] == 0x0000FFu;
                seen[m][2] |= p[m] == 0xFFFF00u;
            }
        }
        fprintf(stderr, "[backend-smoke] wbuf_earlyz %s %s: %d of 4096 pixels differ off/on;"
                " colours off %d%d%d on %d%d%d %s\n", who, rc ? "combiners" : "basic fs", d,
                seen[0][0], seen[0][1], seen[0][2], seen[1][0], seen[1][1], seen[1][2],
                (seen[0][0] && seen[0][1] && seen[0][2] && seen[1][0] && seen[1][1] && seen[1][2])
                ? "PASS" : "FAIL");
        f += !(seen[0][0] && seen[0][1] && seen[0][2] && seen[1][0] && seen[1][1] && seen[1][2]);
    }
    return f;
}

/* Polygon stipple (SET_STIPPLE_ENABLE 0x147C, SET_STIPPLE_PATERN 0x1480,
 * nv2a_stipple_pass): nxdk_pgraph_tests' Asymmetric pattern, four blocks of
 * eight rows, over a white 64 x 64 quad. Each row's mask as the hardware
 * drew it (Stipple_tests/Asymmetric_On.png, its 64 x 64 square at (288,
 * 384), rows 0, 8, 16, 24 of each 32; the rows of a block are the same).
 * Before 0x147C was read the quad was solid; the renderers on the GPU
 * stipple in their fragment shader (D3D8_GLSL_STIPPLE). With scale 2 the
 * draw runs at render.scale 2 into a target of its own and is read back
 * box-filtered: the pattern stays on the guest's pixel grid, so every
 * guest pixel is still lit or not. Returns the failures. */
#define RTT_STIP2 0x01580000u   /* stipple_case's render.scale 2 target */
static int stipple_case(const struct nv2a_pb_backend *b, const char *who, int must,
                        unsigned scale)
{
    static const uint32_t pat[4] = {0xC0C0FFFFu, 0x3030FFFFu, 0x00008CEFu, 0x0F000F0Fu};
    static const char *const golden[4] = {
        "....####....####............####",
        "###.#####...##..................",
        "################..##......##....",
        "##################......##......",
    };
    static const uint32_t w4[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    const uint32_t rt = scale > 1 ? RTT_STIP2 : RTT1;
    uint32_t x, y, bad = 0;
    int a, i;
    memset(guest(rt), 0x55, 64u * 64u * 4u);
    nv2a_pb_set_backend(b);
    if (scale > 1) {
        struct nv2a_host_opts o;
        memset(&o, 0, sizeof o);
        o.render_scale = scale;
        nv2a_host_opts_set(&o);
    }
    identity_composite();
    M(0x0200, 64u << 16);
    M(0x0204, 64u << 16);
    M(0x0208, 0x00000128u);
    M(0x020C, 256u);
    M(0x0210, rt);
    M(0x0214, 0x02400000u);
    M(0x0304, 0);
    M(0x1B0C, 0);
    clear_rect(0, 0, 63, 63);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF0);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    for (i = 0; i < 32; i++)
        M(0x1480 + 4 * (uint32_t)i, pat[i / 8]);
    M(0x147C, 1);                          /* STIPPLE_ENABLE */
    quad_uv(0.0f, 0.0f, 64.0f, 64.0f, w4, NULL);
    M(0x147C, 0);
    if (b->sync_guest)
        b->sync_guest(rt, 256, 64, 64);
    if (scale > 1) {
        struct nv2a_host_opts o;
        memset(&o, 0, sizeof o);
        nv2a_host_opts_set(&o);
    }
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            int lit = (((const uint32_t *)guest(rt))[y * 64 + x] & 0xFFFFFFu) == 0xFFFFFFu;
            bad += lit != (golden[(y & 31u) / 8u][x & 31u] == '#');
        }
    fprintf(stderr, "[backend-smoke] polygon stipple %s x%u: %u of 4096 pixels unlike the golden %s\n",
            who, scale, bad, !bad ? "PASS" : must ? "FAIL" : "(not implemented here: not failed)");
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return must && bad != 0;
}

/* The named immediate-mode attribute methods (SET_DIFFUSE_COLOR4UB 0x156C,
 * SET_DIFFUSE_COLOR3F 0x1560, SET_TEXCOORD0_4F 0x15A0; xemu pgraph.c): each
 * sets its slot's current value, as SET_VERTEX_DATA* does, and the value
 * stands for every vertex and draw after it. Four BEGIN/END quads of
 * SET_VERTEX4F positions into RTT1: A after DIFFUSE_COLOR4UB green (the
 * colour set once, before BEGIN), B after DIFFUSE_COLOR3F red, C with no
 * colour method (red carried from B), D through "mov oD0, v9" after
 * TEXCOORD0_4F (0, 0, 1, 1), blue. Before the methods were read every
 * quad was black. Returns the failures. */
static void ia_quad(float x0, float x1)
{
    const float xs[4] = {x0, x1, x1, x0}, ys[4] = {8.0f, 8.0f, 56.0f, 56.0f};
    int v;
    M(0x17FC, 8);                          /* BEGIN_END: QUADS */
    for (v = 0; v < 4; v++) {              /* SET_VERTEX4F: w completes it */
        M(0x1518, f2u(xs[v]));
        M(0x151C, f2u(ys[v]));
        M(0x1520, 0);
        M(0x1524, f2u(1.0f));
    }
    M(0x17FC, 0);
}

static int immattr_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t want[4] = {0x00FF00u, 0xFF0000u, 0xFF0000u, 0x0000FFu};
    uint32_t got[4];
    int a, q, f = 0;
    memset(guest(RTT1), 0x55, 64u * 64u * 4u);
    nv2a_pb_set_backend(b);
    identity_composite();
    M(0x0200, 64u << 16);
    M(0x0204, 64u << 16);
    M(0x0208, 0x00000128u);
    M(0x020C, 256u);
    M(0x0210, RTT1);
    M(0x0214, 0x02400000u);
    M(0x0304, 0);
    M(0x1B0C, 0);
    clear_rect(0, 0, 63, 63);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF0);
    for (a = 0; a < 16; a++)               /* no arrays: the current values */
        M(0x1760 + 4 * a, 0x02u);
    /* slots 0-1: mov oPos, v0; mov oD0, v3. slots 2-3: the same from v9. */
    fc_insn(0, (1u << 21) | 0x1Bu, 2u << 26, (0xFu << 12) | (1u << 11));
    fc_insn(1, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26, (0xFu << 12) | (1u << 11) | (3u << 3) | 1u);
    fc_insn(2, (1u << 21) | 0x1Bu, 2u << 26, (0xFu << 12) | (1u << 11));
    fc_insn(3, (1u << 21) | (9u << 9) | 0x1Bu, 2u << 26, (0xFu << 12) | (1u << 11) | (3u << 3) | 1u);
    M(0x1E94, 2);                          /* EXECUTION_MODE: program */
    M(0x1EA0, 0);                          /* PROGRAM_START: oD0 = v3 */
    M(0x156C, 0xFF00FF00u);                /* DIFFUSE_COLOR4UB: x (R) the low byte */
    ia_quad(2.0f, 14.0f);
    M(0x1560, f2u(1.0f));                  /* DIFFUSE_COLOR3F (1, 0, 0), w 1 */
    M(0x1564, 0);
    M(0x1568, 0);
    ia_quad(18.0f, 30.0f);
    ia_quad(34.0f, 46.0f);                 /* no colour: B's carries */
    M(0x1EA0, 2);                          /* PROGRAM_START: oD0 = v9 */
    M(0x15A0, 0);                          /* TEXCOORD0_4F (0, 0, 1, 1) */
    M(0x15A4, 0);
    M(0x15A8, f2u(1.0f));
    M(0x15AC, f2u(1.0f));
    ia_quad(50.0f, 62.0f);
    M(0x1E94, 0);
    M(0x156C, 0xFFFFFFFFu);                /* leave diffuse white for the next case */
    if (b->sync_guest)
        b->sync_guest(RTT1, 256, 64, 64);
    for (q = 0; q < 4; q++) {
        got[q] = ((const uint32_t *)guest(RTT1))[32 * 64 + 8 + 16 * q] & 0xFFFFFFu;
        f += got[q] != want[q];
    }
    fprintf(stderr, "[backend-smoke] named attributes %s: 4UB 0x%06X, 3F 0x%06X, carried 0x%06X,"
            " TEXCOORD0_4F 0x%06X (want 0x00FF00 0xFF0000 0xFF0000 0x0000FF) %s\n", who,
            got[0], got[1], got[2], got[3], f ? "FAIL" : "PASS");
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f != 0;
}

/* polymode: a 64 x 64 target at RTT1 cleared black, and (prog) the
 * pass-through program in slots 10-11 (mov oPos, v0; mov oD0, v3) or the
 * fixed-function path with the identity composite. */
static void pm_begin(const struct nv2a_pb_backend *b, int prog)
{
    int a;
    memset(guest(RTT1), 0x55, 64u * 64u * 4u);
    nv2a_pb_set_backend(b);
    identity_composite();
    M(0x0200, 64u << 16);
    M(0x0204, 64u << 16);
    M(0x0208, 0x00000128u);
    M(0x020C, 256u);
    M(0x0210, RTT1);
    M(0x0214, 0x02400000u);
    M(0x0304, 0);
    M(0x1B0C, 0);
    clear_rect(0, 0, 63, 63);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF0);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    if (prog) {
        fc_insn(10, (1u << 21) | 0x1Bu, 2u << 26, (0xFu << 12) | (1u << 11));
        fc_insn(11, (1u << 21) | (3u << 9) | 0x1Bu, 2u << 26,
                (0xFu << 12) | (1u << 11) | (3u << 3) | 1u);
        M(0x1E94, 2);                          /* EXECUTION_MODE: program */
        M(0x1EA0, 10);                         /* PROGRAM_START */
    }
}

/* Back to the defaults pm_begin's cases change; the target read back. */
static void pm_end(const struct nv2a_pb_backend *b)
{
    M(0x1E94, 0);
    M(0x037C, 0x1D01);                         /* SHADE_MODE: smooth */
    M(0x09FC, 0);                              /* FLAT_SHADE_OP */
    M(0x038C, 0x1B02);                         /* FRONT_POLYGON_MODE: fill */
    M(0x0390, 0x1B02);                         /* BACK_POLYGON_MODE: fill */
    M(0x16BC, 1);                              /* EDGE_FLAG */
    M(0x0308, 0);                              /* CULL_FACE_ENABLE */
    M(0x03A0, 0x901);                          /* FRONT_FACE: CCW */
    if (b->sync_guest)
        b->sync_guest(RTT1, 256, 64, 64);
}

static uint32_t pm_px(uint32_t x, uint32_t y)
{
    return ((const uint32_t *)guest(RTT1))[y * 64 + x] & 0xFFFFFFu;
}

static void pm_restore(void)
{
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
}

/* Flat shading's provoking vertex (SET_SHADE_MODE 0x037C FLAT 0x1D00,
 * SET_FLAT_SHADE_OP 0x09FC: 1 first, 0 last), as the Shade_model goldens
 * show it: a strip's triangle i takes vertex i or i + 2, a fan's (0, i,
 * i + 1) vertex i or i + 1 (never the hub), a quad its fourth vertex
 * either way. Vertices red, green, blue, white in order; each triangle's
 * centre read. On the fixed-function path and through a program. Before,
 * the CPU path's program triangles were smooth whatever the mode and its
 * fixed-function ones took the first vertex of the primitive (the hub, a
 * quad's first). The GPU renderers shade flat since branch gpustate
 * (nv2a_prim_to_list_pv); all three must pass. Returns the failures. */
static int pm_flat_case(const struct nv2a_pb_backend *b, const char *who, int must)
{
    static const uint32_t c[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu};
    /* probe x, y; the vertex it takes with FLAT_SHADE_OP last, first */
    static const struct { uint32_t x, y, last, first; const char *what; } pr[5] = {
        {12, 12, 2, 0, "strip 0"}, {20, 20, 3, 1, "strip 1"},
        {44, 20, 2, 1, "fan 0"},   {52, 12, 3, 2, "fan 1"},
        {16, 48, 3, 3, "quad"},
    };
    int prog, first, f = 0, i;
    for (prog = 0; prog < 2; prog++)
        for (first = 0; first < 2; first++) {
            int bad = 0;
            pm_begin(b, prog);
            M(0x037C, 0x1D00);                 /* SHADE_MODE: flat */
            M(0x09FC, (uint32_t)first);
            M(0x17FC, 6);                      /* TRIANGLE_STRIP */
            vertex_uv(4.0f, 4.0f, c[0], NULL);
            vertex_uv(4.0f, 28.0f, c[1], NULL);
            vertex_uv(28.0f, 4.0f, c[2], NULL);
            vertex_uv(28.0f, 28.0f, c[3], NULL);
            M(0x17FC, 0);
            M(0x17FC, 7);                      /* TRIANGLE_FAN */
            vertex_uv(36.0f, 4.0f, c[0], NULL);
            vertex_uv(36.0f, 28.0f, c[1], NULL);
            vertex_uv(60.0f, 28.0f, c[2], NULL);
            vertex_uv(60.0f, 4.0f, c[3], NULL);
            M(0x17FC, 0);
            quad_uv(4.0f, 36.0f, 28.0f, 60.0f, c, NULL);
            pm_end(b);
            for (i = 0; i < 5; i++) {
                uint32_t want = c[first ? pr[i].first : pr[i].last] & 0xFFFFFFu;
                uint32_t got = pm_px(pr[i].x, pr[i].y);
                if (got != want) {
                    bad++;
                    fprintf(stderr, "[backend-smoke]   flat %s %s %s: %s 0x%06X, want 0x%06X\n",
                            who, prog ? "program" : "fixed", first ? "first" : "last",
                            pr[i].what, got, want);
                }
            }
            fprintf(stderr, "[backend-smoke] flat shading %s %s %s: %d of 5 probes wrong %s\n",
                    who, prog ? "program" : "fixed", first ? "first" : "last", bad,
                    !bad ? "PASS" : must ? "FAIL" : "(not implemented here: not failed)");
            f += must && bad;
        }
    pm_restore();
    return f;
}

/* Polygon line and point modes (SET_FRONT/BACK_POLYGON_MODE 0x038C /
 * 0x0390) and the edge flag (SET_EDGE_FLAG 0x16BC), white on black:
 *  1 a quad (8.5 .. 55.5) in LINE mode: its outline, no diagonal, nothing
 *    inside (Edge_flag/Enabled golden: quads and polygons have none);
 *  2 the same quad with the edge flag off for every vertex: nothing
 *    (Edge_flag/Disabled golden, "Quad");
 *  3 the quad in immediate mode, the flag off for vertex 1 only: every
 *    edge but the one from vertex 1 to vertex 2 (GL's rule; the golden's
 *    "-IN" columns turn edges off this way);
 *  4 a triangle strip, the flag off: every edge, the diagonal included
 *    (Disabled golden: strips and fans ignore it);
 *  5 front FILL and back LINE (FRONT_FACE CCW): a clockwise quad outlined,
 *    a counter-clockwise one filled (the GPU renderers draw this case with
 *    VkPolygonMode, the quad's diagonal included: not probed);
 *  6 POINT mode: the quad's four corners and nothing else;
 *  7 LINE both ways with back faces culled: the front quad's outline only
 *    (the GPU renderers find the facing on the CPU, nv2a_poly_outline).
 * Each on the fixed-function path and through a program. Before, every
 * renderer filled them. Returns the failures. */
static int pm_lit(uint32_t x, uint32_t y)
{
    return pm_px(x, y) == 0xFFFFFFu;
}

/* Pixels lit away from the axis-aligned outline x0..x1, y0..y1 (more than
 * one pixel from it), and whether each side's middle pixel is lit
 * (bit 0 top, 1 right, 2 bottom, 3 left). */
static uint32_t pm_outline(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                           uint32_t *stray)
{
    uint32_t x, y, sides = 0, mx = (x0 + x1) / 2, my = (y0 + y1) / 2;
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            int near_ = (x + 1 >= x0 && x <= x1 + 1 && y + 1 >= y0 && y <= y1 + 1)
                     && !(x > x0 + 1 && x + 1 < x1 && y > y0 + 1 && y + 1 < y1);
            if (pm_lit(x, y) && !near_)
                (*stray)++;
        }
    sides |= (pm_lit(mx, y0) ? 1u : 0u) | (pm_lit(x1, my) ? 2u : 0u)
           | (pm_lit(mx, y1) ? 4u : 0u) | (pm_lit(x0, my) ? 8u : 0u);
    return sides;
}

/* raster: the hardware's rasterisation rules (branch rasterfix;
 * nv2a_backend_common.h "Kelvin's rasterisation rules"), white on black,
 * each a scene of its own, on the fixed-function path and through a program:
 *  1 a vertical LINES segment on the pixel edge x = 16, y 4 .. 60: column
 *    16 lit and 15 dark (Edge_flag goldens: the line takes the pixel on the
 *    side it runs to); a horizontal one on y = 40 likewise row 40;
 *  2 POINTS of size 1 at (8.0, 8.0) and (56.0, 56.0): pixels (7, 7) and
 *    (55, 55) alone; of size 4 (SET_POINT_SIZE 32) at (40.0, 8.0) and
 *    (40.0, 40.0): 16 pixels each, 38..41 x 6..9 and x 38..41 (two to a
 *    batch: the fixed-function path takes a batch spanning under a pixel
 *    for model units, batch_is_screen_space);
 *  3 a LINE_STRIP of width 3 (SET_LINE_WIDTH 24) on y = 50: rows 49..51;
 *  4 a quad 20.5624 .. 30.5624 square: x and y truncate to 1/16, 20.5,
 *    and the top-left rule takes column and row 20, not 30
 *    (Vertex_shader_rounding goldens).
 * Before, the CPU drew no points or lines and the GPU renderers drew lines
 * one pixel off on a pixel edge and the quad from 21. Returns the
 * failures. */
static int raster_case(const struct nv2a_pb_backend *b, const char *who)
{
    int prog, f = 0;
    for (prog = 0; prog < 2; prog++) {
        const char *path = prog ? "program" : "fixed";
        uint32_t x, y, n;
        int ok;

        /* 1 */
        pm_begin(b, prog);
        M(0x17FC, 2);                          /* LINES */
        vertex_uv(16.0f, 4.0f, 0xFFFFFFFFu, NULL);
        vertex_uv(16.0f, 60.0f, 0xFFFFFFFFu, NULL);
        vertex_uv(4.0f, 40.0f, 0xFFFFFFFFu, NULL);
        vertex_uv(60.0f, 40.0f, 0xFFFFFFFFu, NULL);
        M(0x17FC, 0);
        pm_end(b);
        ok = pm_lit(16, 20) && !pm_lit(15, 20) && !pm_lit(17, 20)
          && pm_lit(30, 40) && !pm_lit(30, 39) && !pm_lit(30, 41);
        fprintf(stderr, "[backend-smoke] raster line on a pixel edge %s %s: x 15/16/17 %d%d%d,"
                " y 39/40/41 %d%d%d (want 010 010) %s\n", who, path,
                pm_lit(15, 20), pm_lit(16, 20), pm_lit(17, 20),
                pm_lit(30, 39), pm_lit(30, 40), pm_lit(30, 41), ok ? "PASS" : "FAIL");
        f += !ok;

        /* 2 */
        pm_begin(b, prog);
        M(0x17FC, 1);                          /* POINTS */
        vertex_uv(8.0f, 8.0f, 0xFFFFFFFFu, NULL);
        vertex_uv(56.0f, 56.0f, 0xFFFFFFFFu, NULL);
        M(0x17FC, 0);
        M(0x043C, 32);                         /* POINT_SIZE: 4 */
        M(0x17FC, 1);
        vertex_uv(40.0f, 8.0f, 0xFFFFFFFFu, NULL);
        vertex_uv(40.0f, 40.0f, 0xFFFFFFFFu, NULL);
        M(0x17FC, 0);
        M(0x043C, 8);
        pm_end(b);
        for (n = 0, y = 0; y < 64; y++)
            for (x = 0; x < 64; x++)
                n += pm_lit(x, y);
        ok = pm_lit(7, 7) && pm_lit(55, 55) && pm_lit(38, 6) && pm_lit(41, 9)
          && !pm_lit(42, 9) && pm_lit(38, 38) && n == 34;
        fprintf(stderr, "[backend-smoke] raster points %s %s: (7,7) %d, 4x4 corners %d%d, %u lit"
                " (want 34) %s\n", who, path, pm_lit(7, 7), pm_lit(38, 6), pm_lit(41, 9), n,
                ok ? "PASS" : "FAIL");
        f += !ok;

        /* 3 */
        pm_begin(b, prog);
        M(0x0380, 24);                         /* LINE_WIDTH: 3 */
        M(0x17FC, 4);                          /* LINE_STRIP */
        vertex_uv(4.0f, 50.0f, 0xFFFFFFFFu, NULL);
        vertex_uv(60.0f, 50.0f, 0xFFFFFFFFu, NULL);
        M(0x17FC, 0);
        M(0x0380, 8);
        pm_end(b);
        ok = !pm_lit(30, 48) && pm_lit(30, 49) && pm_lit(30, 50) && pm_lit(30, 51)
          && !pm_lit(30, 52);
        fprintf(stderr, "[backend-smoke] raster wide line %s %s: rows 48..52 %d%d%d%d%d"
                " (want 01110) %s\n", who, path, pm_lit(30, 48), pm_lit(30, 49),
                pm_lit(30, 50), pm_lit(30, 51), pm_lit(30, 52), ok ? "PASS" : "FAIL");
        f += !ok;

        /* 4 */
        {
            static const uint32_t w4[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
            pm_begin(b, prog);
            quad_uv(20.5624f, 20.5624f, 30.5624f, 30.5624f, w4, NULL);
            pm_end(b);
            ok = pm_lit(20, 20) && pm_lit(29, 29) && !pm_lit(30, 25) && !pm_lit(25, 30)
              && !pm_lit(19, 25) && !pm_lit(25, 19);
            fprintf(stderr, "[backend-smoke] raster sub-pixel quad %s %s: (20,20) %d (29,29) %d"
                    " (30,25) %d (25,30) %d (want 1100) %s\n", who, path, pm_lit(20, 20),
                    pm_lit(29, 29), pm_lit(30, 25), pm_lit(25, 30), ok ? "PASS" : "FAIL");
            f += !ok;
        }
    }
    pm_restore();
    return f;
}

static void pm_vertex_imm(float x, float y)
{
    M(0x194C, 0xFFFFFFFFu);                    /* VERTEX_DATA4UB 3: white */
    M(0x1518, f2u(x));                         /* VERTEX4F */
    M(0x151C, f2u(y));
    M(0x1520, f2u(0.0f));
    M(0x1524, f2u(1.0f));
}

static int polymode_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t w4[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    int prog, f = 0;
    for (prog = 0; prog < 2; prog++) {
        const char *path = prog ? "program" : "fixed";
        uint32_t stray = 0, sides, x, y, lit = 0;
        int ok;

        /* 1 */
        pm_begin(b, prog);
        M(0x038C, 0x1B01);
        M(0x0390, 0x1B01);
        quad_uv(8.5f, 8.5f, 55.5f, 55.5f, w4, NULL);
        pm_end(b);
        sides = pm_outline(8, 8, 55, 55, &stray);
        ok = sides == 15 && !stray && !pm_lit(32, 32) && !pm_lit(20, 20);
        fprintf(stderr, "[backend-smoke] polygon line %s %s: sides %X stray %u centre %d"
                " diagonal %d %s\n", who, path, sides, stray, pm_lit(32, 32), pm_lit(20, 20),
                ok ? "PASS" : "FAIL");
        f += !ok;

        /* 2 */
        pm_begin(b, prog);
        M(0x038C, 0x1B01);
        M(0x0390, 0x1B01);
        M(0x16BC, 0);
        quad_uv(8.5f, 8.5f, 55.5f, 55.5f, w4, NULL);
        pm_end(b);
        for (lit = 0, y = 0; y < 64; y++)
            for (x = 0; x < 64; x++)
                lit += pm_lit(x, y);
        fprintf(stderr, "[backend-smoke] edge flag off %s %s: %u pixels lit (want 0) %s\n",
                who, path, lit, !lit ? "PASS" : "FAIL");
        f += lit != 0;

        /* 3 */
        pm_begin(b, prog);
        M(0x038C, 0x1B01);
        M(0x0390, 0x1B01);
        M(0x17FC, 8);                          /* QUADS */
        pm_vertex_imm(8.5f, 8.5f);
        M(0x16BC, 0);
        pm_vertex_imm(55.5f, 8.5f);
        M(0x16BC, 1);
        pm_vertex_imm(55.5f, 55.5f);
        pm_vertex_imm(8.5f, 55.5f);
        M(0x17FC, 0);
        pm_end(b);
        stray = 0;
        sides = pm_outline(8, 8, 55, 55, &stray);
        ok = sides == 13 && !stray;
        fprintf(stderr, "[backend-smoke] edge flag per vertex %s %s: sides %X (want D) stray %u %s\n",
                who, path, sides, stray, ok ? "PASS" : "FAIL");
        f += !ok;

        /* 4 */
        pm_begin(b, prog);
        M(0x038C, 0x1B01);
        M(0x0390, 0x1B01);
        M(0x16BC, 0);
        M(0x17FC, 6);                          /* TRIANGLE_STRIP */
        vertex_uv(8.5f, 8.5f, w4[0], NULL);
        vertex_uv(8.5f, 55.5f, w4[0], NULL);
        vertex_uv(55.5f, 8.5f, w4[0], NULL);
        vertex_uv(55.5f, 55.5f, w4[0], NULL);
        M(0x17FC, 0);
        pm_end(b);
        stray = 0;
        sides = pm_outline(8, 8, 55, 55, &stray);
        /* the diagonal from (8.5, 55.5) to (55.5, 8.5) crosses the centre */
        ok = sides == 15 && pm_lit(32, 31) + pm_lit(31, 32) + pm_lit(32, 32) + pm_lit(31, 31) > 0
          && !pm_lit(20, 20) && !pm_lit(44, 44);
        fprintf(stderr, "[backend-smoke] strip lines, flag off %s %s: sides %X diagonal %d"
                " inside %d %s\n", who, path, sides,
                pm_lit(32, 31) | pm_lit(31, 32) | pm_lit(32, 32) | pm_lit(31, 31),
                pm_lit(20, 20) | pm_lit(44, 44), ok ? "PASS" : "FAIL");
        f += !ok;

        /* 5: (8.5, 8.5) (27.5, 8.5) (27.5, 27.5) (8.5, 27.5) is clockwise
         * as displayed; with FRONT_FACE CCW, a back face. */
        pm_begin(b, prog);
        M(0x03A0, 0x901);                      /* FRONT_FACE: CCW */
        M(0x038C, 0x1B02);                     /* front: fill */
        M(0x0390, 0x1B01);                     /* back: line */
        quad_uv(8.5f, 8.5f, 27.5f, 27.5f, w4, NULL);
        quad_uv(55.5f, 36.5f, 36.5f, 55.5f, w4, NULL);   /* x flipped: CCW */
        pm_end(b);
        ok = pm_lit(18, 8) && pm_lit(8, 18) && !pm_lit(22, 13) && pm_lit(46, 46)
          && pm_lit(40, 40);
        fprintf(stderr, "[backend-smoke] front fill / back line %s %s: back edge %d inside %d,"
                " front inside %d %s\n", who, path, pm_lit(18, 8), pm_lit(22, 13),
                pm_lit(46, 46), ok ? "PASS" : "FAIL");
        f += !ok;

        /* 7: both LINE, back faces culled: the counter-clockwise quad
         * outlined (no diagonal), the clockwise one gone. */
        pm_begin(b, prog);
        M(0x03A0, 0x901);                      /* FRONT_FACE: CCW */
        M(0x039C, 0x405);                      /* CULL_FACE: BACK */
        M(0x0308, 1);
        M(0x038C, 0x1B01);
        M(0x0390, 0x1B01);
        quad_uv(8.5f, 8.5f, 27.5f, 27.5f, w4, NULL);
        quad_uv(55.5f, 36.5f, 36.5f, 55.5f, w4, NULL);
        pm_end(b);
        for (lit = 0, y = 0; y < 32; y++)
            for (x = 0; x < 32; x++)
                lit += pm_lit(x, y);
        ok = !lit && pm_lit(46, 36) && pm_lit(36, 46) && !pm_lit(46, 46) && !pm_lit(42, 50);
        fprintf(stderr, "[backend-smoke] line, back culled %s %s: back quad %u pixels,"
                " front edge %d inside %d diagonal %d %s\n", who, path, lit, pm_lit(46, 36),
                pm_lit(46, 46), pm_lit(42, 50), ok ? "PASS" : "FAIL");
        f += !ok;

        /* 6 */
        pm_begin(b, prog);
        M(0x038C, 0x1B00);
        M(0x0390, 0x1B00);
        quad_uv(8.5f, 8.5f, 55.5f, 55.5f, w4, NULL);
        pm_end(b);
        for (lit = 0, y = 0; y < 64; y++)
            for (x = 0; x < 64; x++)
                if (pm_lit(x, y) && !((x == 8 || x == 55) && (y == 8 || y == 55)))
                    lit++;
        ok = pm_lit(8, 8) && pm_lit(55, 8) && pm_lit(55, 55) && pm_lit(8, 55) && !lit;
        fprintf(stderr, "[backend-smoke] polygon point %s %s: corners %d%d%d%d, %u others %s\n",
                who, path, pm_lit(8, 8), pm_lit(55, 8), pm_lit(55, 55), pm_lit(8, 55), lit,
                ok ? "PASS" : "FAIL");
        f += !ok;
    }
    pm_restore();
    return f;
}

/* Flat shading (SET_SHADE_MODE FLAT 0x1D00, SET_FLAT_SHADE_OP 0x09FC 1
 * first, 0 last; nv2a_prim_to_list_pv): each primitive kind, every vertex
 * its own colour, both conventions; a probe inside each triangle must read
 * the provoking vertex's colour as xemu's geometry shader picks it
 * (pgraph/glsl/geom.c): triangles first or last, strips i or i + 2, fans
 * i + 1 or i + 2, polygons vertex 0, quads and quad strips the quad's
 * fourth vertex either way (the Shade_model goldens: Fixed_Quad,
 * Fixed_QuadStrip and Fixed_Poly each one colour, First and Last alike);
 * lines the first or second end. The quad probes sit in all four triangles
 * of both diagonals. Each without combiners (fs_basic) and with one stage
 * passing v0 on (the combiners' shader, NV2A_RC_FLAT in its key).
 * Pre-transformed vertices; `must` 0 reports only, 2 fails on all but the
 * lines (the CPU rasteriser draws no line primitives; its flat shading is
 * branch polymode's). Returns the failures. */
struct flat_probe { uint8_t x, y, first, last; };
struct flat_prim {
    const char *name;
    uint32_t prim, nv;
    float xy[8][2];
    struct flat_probe pr[8];
    uint32_t npr;
};
static const struct flat_prim s_flat_prims[] = {
    { "triangles", 5, 6, {{4, 4}, {28, 4}, {4, 28}, {60, 60}, {36, 60}, {60, 36}},
      {{12, 12, 0, 2}, {52, 52, 3, 5}}, 2 },
    { "tri strip", 6, 6, {{4, 8}, {4, 40}, {20, 8}, {20, 40}, {36, 8}, {36, 40}},
      {{9, 18, 0, 2}, {15, 30, 1, 3}, {25, 18, 2, 4}, {31, 30, 3, 5}}, 4 },
    { "tri fan", 7, 5, {{32, 32}, {60, 32}, {48, 60}, {16, 60}, {4, 32}},
      {{46, 41, 1, 2}, {32, 50, 2, 3}, {17, 41, 3, 4}}, 3 },
    { "polygon", 10, 5, {{32, 32}, {60, 32}, {48, 60}, {16, 60}, {4, 32}},
      {{46, 41, 0, 0}, {32, 50, 0, 0}, {17, 41, 0, 0}}, 3 },
    { "quads", 8, 8, {{4, 4}, {28, 4}, {28, 28}, {4, 28}, {36, 36}, {60, 36}, {60, 60}, {36, 60}},
      {{20, 8, 3, 3}, {12, 24, 3, 3}, {24, 20, 3, 3}, {8, 12, 3, 3},
       {52, 40, 7, 7}, {44, 56, 7, 7}, {56, 52, 7, 7}, {40, 44, 7, 7}}, 8 },
    { "quad strip", 9, 6, {{4, 8}, {4, 40}, {28, 8}, {28, 40}, {56, 8}, {56, 40}},
      {{8, 14, 3, 3}, {24, 34, 3, 3}, {24, 14, 3, 3}, {8, 34, 3, 3},
       {32, 14, 5, 5}, {52, 34, 5, 5}, {52, 14, 5, 5}, {32, 34, 5, 5}}, 8 },
    { "lines", 2, 4, {{4, 10.5f}, {60, 10.5f}, {4, 50.5f}, {60, 50.5f}},
      {{32, 10, 0, 1}, {32, 50, 2, 3}}, 2 },
};

static int flat_case(const struct nv2a_pb_backend *b, const char *who, int must)
{
    static const uint32_t col[8] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFF00u,
                                    0xFF00FFFFu, 0xFFFF00FFu, 0xFFFFFFFFu, 0xFF808080u};
    uint32_t p, k;
    int f = 0, a, first, rc;
    for (rc = 0; rc < 2; rc++)
    for (p = 0; p < sizeof s_flat_prims / sizeof s_flat_prims[0]; p++)
        for (first = 0; first < 2; first++) {
            const struct flat_prim *fp = &s_flat_prims[p];
            uint32_t bad = 0, got = 0, want = 0;
            const int need = must == 1 || (must == 2 && fp->prim != 2);
            memset(guest(RTT1), 0x55, 64u * 64u * 4u);
            nv2a_pb_set_backend(b);
            identity_composite();
            M(0x0200, 64u << 16);
            M(0x0204, 64u << 16);
            M(0x0208, 0x00000128u);
            M(0x020C, 256u);
            M(0x0210, RTT1);
            M(0x0214, 0x02400000u);
            M(0x0304, 0);
            M(0x1B0C, 0);
            clear_rect(0, 0, 63, 63);
            M(0x1D90, 0xFF000000u);
            M(0x1D94, 0xF0);
            for (a = 0; a < 16; a++)
                M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
            if (rc) {
                M(0x1E60, 1);                  /* COMBINER_CONTROL: one stage */
                M(0x0AC0, 0x04200000u);        /* COLOR_ICW 0: A v0.rgb, B 1 */
                M(0x0260, 0x14200000u);        /* ALPHA_ICW 0: A v0.a, B 1 */
                M(0x1E40, 0x000000C0u);        /* COLOR_OCW 0: AB to spare0 */
                M(0x0AA0, 0x000000C0u);        /* ALPHA_OCW 0 */
                M(0x0288, 0x200C0000u);        /* final: A 1, B spare0, C 0, D 0 */
                M(0x028C, 0x00001C00u);        /* final: G spare0.a */
            }
            M(0x037C, 0x1D00u);                /* SET_SHADE_MODE: FLAT */
            M(0x09FC, (uint32_t)first);        /* SET_FLAT_SHADE_OP */
            M(0x17FC, fp->prim);
            for (k = 0; k < fp->nv; k++)
                vertex_uv(fp->xy[k][0], fp->xy[k][1], col[k], NULL);
            M(0x17FC, 0);
            M(0x037C, 0x1D01u);                /* SMOOTH */
            M(0x09FC, 0);
            M(0x1E60, 0);
            if (b->sync_guest)
                b->sync_guest(RTT1, 256, 64, 64);
            for (k = 0; k < fp->npr; k++) {
                const struct flat_probe *q = &fp->pr[k];
                uint32_t px = ((const uint32_t *)guest(RTT1))[q->y * 64u + q->x] & 0xFFFFFFu;
                uint32_t w = col[first ? q->first : q->last] & 0xFFFFFFu;
                if (px != w && !bad++) {
                    got = px;
                    want = w;
                }
            }
            fprintf(stderr, "[backend-smoke] flat %s%s %s %s: %u of %u probes off (first 0x%06X,"
                    " want 0x%06X) %s\n", who, rc ? " combiners" : "", fp->name,
                    first ? "first" : "last", bad, fp->npr,
                    got, want, !bad ? "PASS" : need ? "FAIL" : "(reported, not failed)");
            f += need && bad != 0;
        }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* Point size (xemu glsl/vsh.c, vsh-ff.c): a pre-transformed point list
 * under SET_POINT_SIZE 8 (64 eighths) covers 8 x 8 pixels; under point
 * smooth (a sprite) the same. The CPU path draws no points, so the backend
 * only. Returns the failures. */
static int point_case(const struct nv2a_pb_backend *b, const char *who)
{
    int f = 0, smooth;
    for (smooth = 0; smooth < 2; smooth++) {
        uint32_t i, lit = 0;
        int a;
        memset(guest(RTT1), 0x55, 64u * 64u * 4u);
        nv2a_pb_set_backend(b);
        identity_composite();
        M(0x0200, 64u << 16);
        M(0x0204, 64u << 16);
        M(0x0208, 0x00000128u);
        M(0x020C, 256u);
        M(0x0210, RTT1);
        M(0x0214, 0x02400000u);
        M(0x0304, 0);
        M(0x1B0C, 0);
        clear_rect(0, 0, 63, 63);
        M(0x1D90, 0xFF000000u);
        M(0x1D94, 0xF0);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        M(0x043C, 64u);                        /* SET_POINT_SIZE: 8 pixels */
        M(0x031C, (uint32_t)smooth);           /* SET_POINT_SMOOTH_ENABLE */
        M(0x17FC, 1);                          /* BEGIN_END: POINTS */
        vertex_uv(32.0f, 32.0f, 0xFFFFFFFFu, NULL);
        M(0x17FC, 0);
        M(0x031C, 0);
        M(0x043C, 8u);
        b->sync_guest(RTT1, 256, 64, 64);
        for (i = 0; i < 64u * 64u; i++)
            lit += (((const uint32_t *)guest(RTT1))[i] & 0xFFFFFFu) == 0xFFFFFFu;
        fprintf(stderr, "[backend-smoke] point %s%s: %u pixels lit (want 64; centre 0x%08X) %s\n", who,
                smooth ? " sprite" : "", lit, ((const uint32_t *)guest(RTT1))[32 * 64 + 32],
                lit == 64 ? "PASS" : "FAIL");
        f += lit != 64;
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* Each case on the CPU path, or with b on that backend (`who`), written
 * back. Returns the failures. */
static int clear_cases(const struct nv2a_pb_backend *b, const char *who)
{
    int f = 0;
    size_t n;
    for (n = 0; n < sizeof s_clear_cases / sizeof s_clear_cases[0]; n++) {
        const struct clear_case *c = &s_clear_cases[n];
        uint32_t bpp = c->colour <= 3 ? 2u : 4u, i, bad = 0, got = 0;
        memset(guest(RTT0), 0x55, 64u * 64u * 4u);
        nv2a_pb_set_backend(b ? b : nv2a_pb_cpu_backend());
        clear_case_stream(c);
        if (b)
            b->sync_guest(RTT0, 64u * bpp, 64, 64);
        for (i = 0; i < 64u * 64u; i++) {
            uint32_t v = bpp == 2 ? ((const uint16_t *)guest(RTT0))[i]
                                  : ((const uint32_t *)guest(RTT0))[i];
            if (v != c->want) {
                if (!bad)
                    got = v;
                bad++;
            }
        }
        fprintf(stderr, "[backend-smoke] clear %s: %-24s %u of 4096 off (first 0x%08X,"
                " want 0x%08X) %s\n", who, c->name, bad, got, c->want,
                bad ? "FAIL" : "PASS");
        f += bad != 0;
    }
    nv2a_pb_set_backend(NULL);
    surf_clip(BUF0, 0, 0, W, H);
    clear_rect(0, 0, W - 1, H - 1);
    return f;
}

/* 16-bit present surfaces through RECOMP_FB_DUMP (fmt16): for each 16-bit
 * colour code (X1R5G5B5 Z and O, R5G6B5) a 640x480 back buffer cleared
 * black with five quads (red, green, blue, white, grey), flipped, then (1)
 * the guest bytes at each quad's centre must be the colour in the surface's
 * own layout (nv2a_px16_pack), and (2) nv2a_pb_dump_frame, the
 * RECOMP_FB_DUMP writer, must give the colour back with only the low bits
 * lost. Double-S.T.E.A.L 2 draws into X1R5G5B5 back buffers; its dumps read
 * them as R5G6B5 and came out green and banded. Returns the failures. */
static int fmt16_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const struct { float x0, y0; uint32_t argb; } q[5] = {
        {40, 40, 0xFFFF0000u}, {200, 40, 0xFF00FF00u}, {360, 40, 0xFF0000FFu},
        {40, 240, 0xFFFFFFFFu}, {200, 240, 0xFF808080u},
    };
    static const uint32_t codes[3] = {0x1, 0x2, 0x3};
    /* A buffer each: the guest bytes are filled from the CPU first, and a
     * GPU backend takes a target the CPU rewrote as the title's (not
     * written back: alias_cases), so one buffer reused would test that. */
    static const uint32_t bufs[3] = {BUF0, BUF1, BUF3};
    const char *pre = getenv("RECOMP_SMOKE_DUMP");
    char path[512];
    int f = 0, ci, a;

    if (pre)
        snprintf(path, sizeof path, "%sfmt16_%s.bmp", pre, who);
    else
        snprintf(path, sizeof path, "/tmp/nv2a_smoke_fmt16_%d.bmp", (int)getpid());
    for (ci = 0; ci < 3; ci++) {
        const uint32_t code = codes[ci], buf = bufs[ci];
        const struct nv2a_pb_present *p;
        uint8_t *bmp = NULL;
        size_t n = 54u + (size_t)W * H * 3u;
        FILE *fp;
        int k, bad = 0;

        memset(guest(buf), 0x55, W * H * 2u);
        nv2a_pb_set_backend(b);
        identity_composite();
        M(0x0200, W << 16);
        M(0x0204, H << 16);
        M(0x0208, 0x00000120u | code);     /* linear, Z24S8 */
        M(0x020C, W * 2u);
        M(0x0210, buf);
        M(0x0214, 0x02400000u);
        M(0x0304, 0);
        M(0x1B0C, 0);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        M(0x1D90, 0);
        M(0x1D94, 0xF0);
        for (k = 0; k < 5; k++) {
            const uint32_t c[4] = {q[k].argb, q[k].argb, q[k].argb, q[k].argb};
            quad_uv(q[k].x0, q[k].y0, q[k].x0 + 120.0f, q[k].y0 + 120.0f, c, NULL);
        }
        M(0x0210, BUF2);
        M(0x0130, 0);                      /* FLIP_STALL */
        p = nv2a_pb_present_state();
        if (p->offset != buf || p->pitch != W * 2u) {
            fprintf(stderr, "[backend-smoke] fmt16 %s code %u: flip presented 0x%08X"
                    " pitch %u, drew 0x%08X pitch %u FAIL\n", who, code, p->offset,
                    p->pitch, buf, W * 2u);
            f++;
            continue;
        }
        if (b->sync_guest)
            b->sync_guest(p->offset, p->pitch, p->w, p->h);
        if (!nv2a_pb_dump_frame(path) || !(fp = fopen(path, "rb"))) {
            fprintf(stderr, "[backend-smoke] fmt16 %s code %u: no dump FAIL\n", who, code);
            f++;
            continue;
        }
        bmp = (uint8_t *)malloc(n);
        if (!bmp || fread(bmp, 1, n, fp) != n)
            bad = 100;
        fclose(fp);
        for (k = 0; k < 5 && !bad; k++) {
            uint32_t x = (uint32_t)q[k].x0 + 60u, y = (uint32_t)q[k].y0 + 60u, ch;
            uint16_t want = nv2a_px16_pack(code, q[k].argb);
            uint16_t got = ((const uint16_t *)guest(buf))[y * W + x];
            const uint8_t *d = bmp + 54u + ((size_t)(H - 1u - y) * W + x) * 3u;
            uint32_t dump = (uint32_t)d[2] << 16 | (uint32_t)d[1] << 8 | d[0];
            int ok = got == want;
            /* Each channel within its format's lost low bits (8 for a 5-bit
             * channel), not through the same decoder the dump uses. */
            for (ch = 0; ch < 3; ch++) {
                int wc = (int)((q[k].argb >> (8 * ch)) & 0xFF);
                int dc = (int)((dump >> (8 * ch)) & 0xFF);
                if (dc > wc || wc - dc > 7)
                    ok = 0;
            }
            if (!ok) {
                fprintf(stderr, "[backend-smoke] fmt16 %s code %u quad %d: guest 0x%04X"
                        " (want 0x%04X), dump %06X (want ~%06X)\n", who, code, k, got,
                        want, dump, q[k].argb & 0xFFFFFFu);
                bad++;
            }
        }
        free(bmp);
        fprintf(stderr, "[backend-smoke] fmt16 %s %-9s guest bytes and RECOMP_FB_DUMP: %s\n",
                who, code == 0x3 ? "R5G6B5" : code == 0x2 ? "X1R5G5B5o" : "X1R5G5B5z",
                bad ? "FAIL" : "PASS");
        f += bad != 0;
    }
    if (!pre)
        unlink(path);
    nv2a_pb_set_backend(NULL);
    return f;
}

static int poly_offset_case(const struct nv2a_pb_backend *b)
{
    static const uint32_t col[2] = {0xFFFF0000u, 0xFF0000FFu};
    uint32_t got;
    int a, k;

    nv2a_pb_set_backend(b);
    surf_clip(BUF0, 0, 0, W, H);
    M(0x1D8C, 0xFFFFFF00u);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    M(0x030C, 1);                          /* DEPTH_TEST_ENABLE */
    M(0x035C, 1);                          /* DEPTH_MASK */
    for (k = 0; k < 2; k++) {
        M(0x0354, k ? 0x201 : 0x203);      /* LESS, then LEQUAL first */
        M(0x0338, k ? 1u : 0u);            /* POLY_OFFSET_FILL_ENABLE */
        M(0x0384, f2u(0.0f));              /* factor */
        M(0x0388, f2u(k ? -64.0f : 0.0f)); /* bias, depth units */
        M(0x17FC, 8);
        z_vertex(100.0f, 100.0f, 8.0e6f, col[k]);
        z_vertex(300.0f, 100.0f, 8.0e6f, col[k]);
        z_vertex(300.0f, 300.0f, 8.0e6f, col[k]);
        z_vertex(100.0f, 300.0f, 8.0e6f, col[k]);
        M(0x17FC, 0);
    }
    M(0x0338, 0);
    M(0x0388, 0);
    M(0x030C, 0);
    M(0x0210, BUF1);
    M(0x0130, 0);
    if (b->sync_guest)
        b->sync_guest(BUF0, W * 4u, W, H);
    got = px_at(BUF0, W * 4u, 200, 200);
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] polygon offset: %s 0x%08X (want 0x%08X) %s\n",
            b == nv2a_pb_cpu_backend() ? "cpu" : "gpu", got, col[1],
            got == col[1] ? "PASS" : "FAIL");
    return got != col[1];
}

/* polygon offset through a vertex program (the cpu rasteriser's
 * transformed path, raster_tri_xf, where it had none: upstream #375): at
 * (100..300) a red quad at z 8e6 (LEQUAL, written), then a blue one at the
 * same z under LESS with BIAS -64: blue. At (400..600) the same with BIAS
 * +64: red stays. Returns the failures. */
static int poly_offset_prog_case(const struct nv2a_pb_backend *b, const char *path)
{
    static const float x0[2] = {100.0f, 400.0f}, bias[2] = {-64.0f, 64.0f};
    static const uint32_t want[2] = {0xFF0000FFu, 0xFFFF0000u};
    uint32_t got[2];
    int a, k, q, f = 0;

    nv2a_pb_set_backend(b);
    surf_clip(BUF0, 0, 0, W, H);
    M(0x1D8C, 0xFFFFFF00u);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    M(0x1E9C, 0);                          /* mov oPos, v0; mov oD0, v3 */
    for (k = 0; k < 2; k++) {
        uint32_t o = k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 1 ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);
    M(0x030C, 1);
    M(0x035C, 1);
    for (q = 0; q < 2; q++)
        for (k = 0; k < 2; k++) {
            uint32_t c = k ? 0xFF0000FFu : 0xFFFF0000u;
            M(0x0354, k ? 0x201 : 0x203);  /* LEQUAL, then LESS */
            M(0x0338, k ? 1u : 0u);
            M(0x0384, f2u(0.0f));
            M(0x0388, f2u(k ? bias[q] : 0.0f));
            M(0x17FC, 8);
            for (a = 0; a < 4; a++) {
                M(0x1818, f2u(x0[q] + (a == 1 || a == 2 ? 200.0f : 0.0f)));
                M(0x1818, f2u(a >= 2 ? 300.0f : 100.0f));
                M(0x1818, f2u(8.0e6f));
                M(0x1818, f2u(1.0f));
                M(0x1818, c);
            }
            M(0x17FC, 0);
        }
    M(0x0338, 0);
    M(0x0388, 0);
    M(0x030C, 0);
    M(0x1E94, 0);
    M(0x0210, BUF1);
    M(0x0130, 0);
    if (b->sync_guest)
        b->sync_guest(BUF0, W * 4u, W, H);
    got[0] = px_at(BUF0, W * 4u, 200, 200);
    got[1] = px_at(BUF0, W * 4u, 500, 200);
    nv2a_pb_set_backend(NULL);
    for (q = 0; q < 2; q++) {
        fprintf(stderr, "[backend-smoke] polygon offset (program) %s, bias %+g: 0x%08X"
                " (want 0x%08X) %s\n", path, bias[q], got[q], want[q],
                got[q] == want[q] ? "PASS" : "FAIL");
        f += got[q] != want[q];
    }
    return f;
}

/* ---- The renderer batch of the 2026-12-13 sweep ("rbatch") ------------
 * Executor cases each backend draws: run on the CPU path, the backend and
 * (Vulkan) the native renderer. The target is the 64x64 RTT1 (pitch 256),
 * written back with sync_guest before it is read -- except where the
 * case is the write-back itself. */
static void rb_vertex3(float x, float y, uint32_t argb)
{
    M(0x1818, f2u(x));
    M(0x1818, f2u(y));
    M(0x1818, f2u(0.0f));
    M(0x1818, f2u(1.0f));
    M(0x1818, argb);
}

/* RTT1 as a 64x64 A8R8G8B8 target (zeta at 0x02400000), cleared to argb
 * when `clear`, with one combiner stage passing the diffuse colour through
 * (the state a mode run on its own starts without). */
/* RTT1's bytes rewritten from the CPU before a case draws over them: a GPU
 * backend drops whatever target it still holds there (guest_write's
 * "after"), as when the 2D engine wrote it, so the next draw seeds from
 * the bytes. */
static void rb_guest_wrote(const struct nv2a_pb_backend *b)
{
    if (b->guest_write) {
        nv2a_pb_set_backend(b);
        b->guest_write(RTT1, 64u * 256u, 1);
        nv2a_pb_set_backend(NULL);
    }
}

static void rb_surf(int clear, uint32_t argb)
{
    surf(RTT1, 64, 64, 0, 0);
    M(0x020C, 256u | (256u << 16));
    M(0x1E60, 1);                          /* COMBINER_CONTROL: one stage */
    M(0x0AC0, 0x04200000u);                /* COLOR_ICW 0: A v0.rgb, B 1 */
    M(0x0260, 0x14200000u);                /* ALPHA_ICW 0: A v0.a, B 1 */
    M(0x1E40, 0x000000C0u);                /* COLOR_OCW 0: AB to spare0 */
    M(0x0AA0, 0x000000C0u);                /* ALPHA_OCW 0 */
    M(0x0288, 0x200C0000u);                /* final: A 1, B spare0, C 0, D 0 */
    M(0x028C, 0x00001C00u);                /* final: G spare0.a */
    if (clear) {
        clear_rect(0, 0, 63, 63);
        M(0x1D90, argb);
        M(0x1D94, 0xF0);
    }
}

static void rb_formats(void)
{
    int a;
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
}

static uint32_t rb_px(const struct nv2a_pb_backend *b, uint32_t x, uint32_t y, int sync)
{
    if (sync && b->sync_guest)
        b->sync_guest(RTT1, 256u, 64u, 64u);
    return px_at(RTT1, 256u, x, y);
}

/* L141: BACK_END_WRITE_SEMAPHORE_RELEASE writes a small target drawn since
 * its last write-back to guest memory first, with no sync_guest of the
 * test's own: what a title that waits on the semaphore then reads. On a GPU
 * backend only with RECOMP_GPU_CPU_READS=release (opt 1); without it (opt 0)
 * the release waits for nothing and guest memory is as it was, since D3D
 * releases at every fence (Maximum Chase: 2.45 GPU waits a frame). */
static int release_case(const struct nv2a_pb_backend *b, const char *who, int opt)
{
    uint32_t want = opt || !strcmp(who, "cpu") ? 0xFF00FF00u : 0xFF000000u;   /* px_at sets the alpha */
    static const uint32_t green[4] = {0xFF00FF00u, 0xFF00FF00u, 0xFF00FF00u, 0xFF00FF00u};
    uint32_t got;

    recomp_env_set(RENV_GPU_CPU_READS, opt ? "16x8,release" : "16x8");
    nv2a_pb_set_backend(b);
    rb_surf(1, 0xFFFF0000u);
    if (b->sync_guest)                     /* clean, then cleared by "the CPU" */
        b->sync_guest(RTT1, 256u, 64u, 64u);
    memset(guest(RTT1), 0, 256u * 64u);
    rb_formats();
    quad_uv(8.0f, 8.0f, 56.0f, 56.0f, green, NULL);
    *(uint32_t *)guest(0x00F01000u) = 0;
    M(0x1D6C, 0x00F01000u);                /* SET_SEMAPHORE_OFFSET */
    M(0x1D70, 0x12345678u);                /* BACK_END_WRITE_SEMAPHORE_RELEASE */
    got = rb_px(b, 32, 32, 0);
    nv2a_pb_set_backend(NULL);
    recomp_env_set(RENV_GPU_CPU_READS, NULL);
    fprintf(stderr, "[backend-smoke] semaphore release %s%s: 0x%08X at the target's centre,"
            " semaphore 0x%08X %s\n", who, opt ? "" : " (not asked for)", got,
            *(uint32_t *)guest(0x00F01000u),
            got == want && *(uint32_t *)guest(0x00F01000u) == 0x12345678u
            ? "PASS" : "FAIL");
    return got != want || *(uint32_t *)guest(0x00F01000u) != 0x12345678u;
}

/* L181: a SET_BEGIN_END(TRIANGLES) inside an open TRIANGLES batch goes on
 * with the vertices sent so far (Degenerate_begin_end BeginWithoutEnd). */
static int begin_case(const struct nv2a_pb_backend *b, const char *who)
{
    uint32_t p1, p2;

    nv2a_pb_set_backend(b);
    rb_surf(1, 0xFF000000u);
    rb_formats();
    M(0x17FC, 5);                          /* TRIANGLES */
    rb_vertex3(2.0f, 2.0f, 0xFFFF0000u);
    rb_vertex3(30.0f, 2.0f, 0xFFFF0000u);
    rb_vertex3(2.0f, 30.0f, 0xFFFF0000u);
    M(0x17FC, 5);                          /* again, no END between */
    rb_vertex3(34.0f, 34.0f, 0xFF0000FFu);
    rb_vertex3(62.0f, 34.0f, 0xFF0000FFu);
    rb_vertex3(34.0f, 62.0f, 0xFF0000FFu);
    M(0x17FC, 0);
    p1 = rb_px(b, 8, 8, 1);
    p2 = rb_px(b, 40, 40, 0);
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] BEGIN inside BEGIN %s: first 0x%08X, second 0x%08X %s\n",
            who, p1, p2, p1 == 0xFFFF0000u && p2 == 0xFF0000FFu ? "PASS" : "FAIL");
    return p1 != 0xFFFF0000u || p2 != 0xFF0000FFu;
}

/* L128: INLINE_ARRAY starts every attribute on a 4-byte boundary: float3
 * position, a UB x1 "spacer" in the weight slot padded to 4, D3DCOLOR at
 * byte 16, a 20-byte vertex (Inline_array_attribute_alignment Mid_Padded). */
static int inline_align_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const float xy[4][2] = {{8, 8}, {56, 8}, {56, 56}, {8, 56}};
    uint32_t got;
    int i, a;

    nv2a_pb_set_backend(b);
    rb_surf(1, 0xFF000000u);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x32u : a == 1 ? 0x14u : a == 3 ? 0x40u : 0x02u);
    M(0x17FC, 8);                          /* QUADS */
    for (i = 0; i < 4; i++) {
        M(0x1818, f2u(xy[i][0]));
        M(0x1818, f2u(xy[i][1]));
        M(0x1818, f2u(0.0f));
        M(0x1818, 0x10u);                  /* the spacer byte, three pad bytes */
        M(0x1818, 0xFF00FF00u);
    }
    M(0x17FC, 0);
    got = rb_px(b, 32, 32, 1);
    rb_formats();
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] inline array alignment %s: 0x%08X %s\n", who, got,
            got == 0xFF00FF00u ? "PASS" : "FAIL");
    return got != 0xFF00FF00u;
}

/* L106: a 2D SRCCOPY into a target the backend holds on the GPU (drawn,
 * not written back): the copied rectangle shows, the pixels drawn before
 * it outside the rectangle survive, and a draw after it lands on top
 * (Image_blit DirtyOverlappedDestSurf, xemu #950). */
#define RB_BLIT_SRC 0x01B00000u
static int blit_dest_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t red[4] = {0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u};
    static const uint32_t yel[4] = {0xFFFFFF00u, 0xFFFFFF00u, 0xFFFFFF00u, 0xFFFFFF00u};
    uint32_t i, blit, drawn, after, clear;

    for (i = 0; i < 16u * 16u; i++)
        ((uint32_t *)guest(RB_BLIT_SRC))[i] = 0xFF00FF00u;
    nv2a_pb_set_backend(b);
    rb_surf(1, 0xFF0000FFu);
    rb_formats();
    quad_uv(8.0f, 8.0f, 24.0f, 24.0f, red, NULL);
    nv2a_pb_exec_method(3, 0x0184, 0);                     /* surfaces-2D: DMA in, out */
    nv2a_pb_exec_method(3, 0x0188, 0);
    nv2a_pb_exec_method(3, 0x0300, 0x0A);                  /* A8R8G8B8 */
    nv2a_pb_exec_method(3, 0x0304, 64u | (256u << 16));    /* pitches: source, destination */
    nv2a_pb_exec_method(3, 0x0308, RB_BLIT_SRC);
    nv2a_pb_exec_method(3, 0x030C, RTT1);
    nv2a_pb_exec_method(2, 0x02FC, 3);                     /* image blit: SRCCOPY */
    nv2a_pb_exec_method(2, 0x0300, 0);
    nv2a_pb_exec_method(2, 0x0304, 32u | (32u << 16));
    nv2a_pb_exec_method(2, 0x0308, 16u | (16u << 16));     /* SIZE: the copy */
    quad_uv(48.0f, 8.0f, 56.0f, 16.0f, yel, NULL);
    blit = rb_px(b, 40, 40, 1);
    drawn = rb_px(b, 16, 16, 0);
    after = rb_px(b, 52, 12, 0);
    clear = rb_px(b, 4, 60, 0);
    nv2a_pb_set_backend(NULL);
    i = blit == 0xFF00FF00u && drawn == 0xFFFF0000u && after == 0xFFFFFF00u && clear == 0xFF0000FFu;
    fprintf(stderr, "[backend-smoke] 2D blit into a drawn target %s: copied 0x%08X, drawn before"
            " 0x%08X, drawn after 0x%08X, cleared 0x%08X %s\n", who, blit, drawn, after, clear,
            i ? "PASS" : "FAIL");
    return !i;
}

/* L131: colour written into the bytes of the bound Z24S8 zeta under a
 * stencil test that is on but ALWAYS / KEEP x3 survives: the draw does not
 * touch the zeta, so nothing writes its stencil back over the colour
 * (Color_zeta_overlap ColorWriteIntoKeepStencil, nxdk_pgraph_tests #412;
 * Ed, Edd n Eddy, xemu #1010). RTT1 is colour and zeta at once, every word
 * far depth with stencil 0x80; blue 0x40 alone is written, depth tested
 * LESS without writes. */
static int keep_stencil_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t blue[4] = {0xFF000040u, 0xFF000040u, 0xFF000040u, 0xFF000040u};
    uint32_t i, got;

    for (i = 0; i < 64u * 64u; i++)
        ((uint32_t *)guest(RTT1))[i] = 0xFFFFFF80u;
    rb_guest_wrote(b);
    nv2a_pb_set_backend(b);
    rb_surf(0, 0);
    M(0x0214, RTT1);                       /* zeta: the same bytes */
    rb_formats();
    M(0x0358, 0x00000001u);                /* COLOR_MASK: blue */
    M(0x030C, 1);                          /* depth test LESS, no writes */
    M(0x0354, 0x201);
    M(0x035C, 0);
    M(0x032C, 1);                          /* stencil ALWAYS, KEEP x3, masks 0xFF */
    M(0x0364, 0x207);
    M(0x0368, 0x80);
    M(0x036C, 0xFF);
    M(0x0360, 0xFF);
    M(0x0370, 0x1E00);
    M(0x0374, 0x1E00);
    M(0x0378, 0x1E00);
    quad_uv(0.0f, 0.0f, 64.0f, 64.0f, blue, NULL);
    got = *(const uint32_t *)(guest(RTT1) + 32u * 256u + 32u * 4u);
    if (b->sync_guest) {
        b->sync_guest(RTT1, 256u, 64u, 64u);
        got = *(const uint32_t *)(guest(RTT1) + 32u * 256u + 32u * 4u);
    }
    M(0x032C, 0);
    M(0x030C, 0);
    M(0x035C, 1);
    M(0x0358, 0x01010101u);
    M(0x0214, 0x02400000u);
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] colour into a KEEP stencil %s: 0x%08X %s\n", who, got,
            got == 0xFFFFFF40u ? "PASS" : "FAIL");
    return got != 0xFFFFFF40u;
}

/* L195: a texture rewritten between two draws of the frame that first
 * uploaded it shows its new bytes in the second (Xrecomp ba4917c4: Fable
 * refilled a texture between two batches). 64x64 linear A8R8G8B8 at
 * RB_TEX, red for the left quad, then green for the right. */
#define RB_TEX 0x01C00000u
static void rb_tex_fill(uint32_t argb)
{
    uint32_t i;
    for (i = 0; i < 64u * 64u; i++)
        ((uint32_t *)guest(RB_TEX))[i] = argb;
}

static int tex_rewrite_case(const struct nv2a_pb_backend *b, const char *who)
{
    static const uint32_t white[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    static const float uv[4][2] = {{0, 0}, {64, 0}, {64, 64}, {0, 64}};
    uint32_t l, r;
    int a;

    rb_tex_fill(0xFFFF0000u);
    nv2a_pb_set_backend(b);
    rb_surf(1, 0xFF000000u);
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : a == 9 ? 0x22u : 0x02u);
    M(0x1B00, RB_TEX);
    M(0x1B04, (0x12u << 8) | (1u << 4) | (2u << 0));   /* linear A8R8G8B8 */
    M(0x1B08, 0x00000303u);
    M(0x1B0C, 0x40000000u);
    M(0x1B10, 256u << 16);
    M(0x1B1C, (64u << 16) | 64u);
    M(0x0AC0, 0x08200000u);                /* spare0 = t0 */
    M(0x0260, 0x18200000u);
    M(0x1E70, 1u);                         /* SHADER_STAGE_PROGRAM: stage 0 2D */
    quad_uv(0.0f, 0.0f, 32.0f, 64.0f, white, uv);
    rb_tex_fill(0xFF00FF00u);                            /* the title refills it */
    quad_uv(32.0f, 0.0f, 64.0f, 64.0f, white, uv);
    M(0x1B0C, 0);
    M(0x1E70, 0);
    rb_formats();
    l = rb_px(b, 16, 32, 1);
    r = rb_px(b, 48, 32, 0);
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] texture rewritten in its first frame %s: before 0x%08X,"
            " after 0x%08X %s\n", who, l, r,
            l == 0xFFFF0000u && r == 0xFF00FF00u ? "PASS" : "FAIL");
    return l != 0xFFFF0000u || r != 0xFF00FF00u;
}

/* L366: ADD_SIGNED (0xF006) and REVERSE_SUBTRACT_SIGNED (0xF005) ignore
 * the factors and take the source byte as two's complement, saturating
 * (nxdk_pgraph_tests Blend_tests SignedAdd / SignedReverseSubtract
 * [verified: its golden]: 0xFFC08040 and sources 0x01, 0xFF, 0x7F, 0x80).
 * Drawn with factors ZERO / ZERO, which the equations ignore. The GPU
 * backends cannot blend a negative source (nv2a_blend_gl_for_draw), so
 * there only the strips of 0x01 and 0x7F are checked. */
static int signed_blend_case(const struct nv2a_pb_backend *b, const char *who, int gpu)
{
    static const uint32_t src[4] = {0x01u, 0xFFu, 0x7Fu, 0x80u};
    static const uint32_t want[2][4] = {
        {0xFFC18141u, 0xFEBF7F3Fu, 0xFFFFFFBFu, 0x7F400000u},   /* ADD_SIGNED */
        {0xFEBF7F3Fu, 0xFFC18141u, 0x80410100u, 0xFFFFFFC0u},   /* REVERSE_SUBTRACT_SIGNED */
    };
    int e, k, f = 0;

    for (e = 0; e < 2; e++) {
        uint32_t got[4], i;
        int bad = 0;
        for (i = 0; i < 64u * 64u; i++)
            ((uint32_t *)guest(RTT1))[i] = 0xFFC08040u;
        rb_guest_wrote(b);
        nv2a_pb_set_backend(b);
        rb_surf(0, 0);
        rb_formats();
        M(0x0304, 1);
        M(0x0344, 0);                          /* ZERO / ZERO: ignored */
        M(0x0348, 0);
        M(0x0350, e ? 0xF005u : 0xF006u);
        for (k = 0; k < 4; k++) {
            uint32_t c = src[k] * 0x01010101u, cc[4] = {c, c, c, c};
            quad_uv(16.0f * (float)k, 0.0f, 16.0f * (float)(k + 1), 64.0f, cc, NULL);
        }
        M(0x0304, 0);
        M(0x0350, 0x8006u);
        if (b->sync_guest)
            b->sync_guest(RTT1, 256u, 64u, 64u);
        nv2a_pb_set_backend(NULL);
        for (k = 0; k < 4; k++) {
            got[k] = *(const uint32_t *)(guest(RTT1) + 32u * 256u + (uint32_t)(16 * k + 8) * 4u);
            if ((!gpu || src[k] < 0x80u) && got[k] != want[e][k])
                bad = 1;
        }
        fprintf(stderr, "[backend-smoke] %s %s: 0x%08X 0x%08X 0x%08X 0x%08X%s %s\n",
                e ? "REVERSE_SUBTRACT_SIGNED" : "ADD_SIGNED", who, got[0], got[1], got[2], got[3],
                gpu ? " (0x01, 0x7F checked)" : "", bad ? "FAIL" : "PASS");
        f += bad;
    }
    return f;
}

static int rbatch_cases(const struct nv2a_pb_backend *b, const char *who)
{
    int f = 0;
    if (!b)
        return 0;
    f += release_case(b, who, 1);
    f += release_case(b, who, 0);
    f += begin_case(b, who);
    f += inline_align_case(b, who);
    f += blit_dest_case(b, who);
    f += keep_stencil_case(b, who);
    f += tex_rewrite_case(b, who);
    f += signed_blend_case(b, who, strcmp(who, "cpu") != 0);
    return f;
}

static int far_quad_case(const struct nv2a_pb_backend *b, const char *path)
{
    const uint32_t *px = (const uint32_t *)guest(BUF0);
    uint32_t x, y, holes = 0;
    int a, k;

    nv2a_pb_set_backend(b);
    surf_clip(BUF0, 0, 0, W, H);
    M(0x1D8C, 0xFFFFFF00u);                /* ZSTENCIL_CLEAR_VALUE: zmax, 0 */
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);                       /* CLEAR_SURFACE: colour, Z, S */
    M(0x030C, 1);                          /* DEPTH_TEST_ENABLE */
    M(0x0354, 0x203);                      /* DEPTH_FUNC: LEQUAL */
    M(0x035C, 0);                          /* DEPTH_MASK: no writes */
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    M(0x1E9C, 0);                          /* PROGRAM_LOAD: slot 0 */
    for (k = 0; k < 2; k++) {              /* mov oPos, v0; mov oD0, v3 */
        uint32_t o = k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (o << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (o << 3) | (k == 1 ? 1u : 0u));
    }
    M(0x1EA0, 0);                          /* PROGRAM_START */
    M(0x1E94, 2);                          /* EXECUTION_MODE: program */
    M(0x17FC, 8);                          /* BEGIN_END: QUADS */
    far_vertex(37.3f, 21.7f, 0xFF4080C0u);
    far_vertex(610.9f, 30.2f, 0xFF4080C0u);
    far_vertex(590.1f, 455.6f, 0xFF4080C0u);
    far_vertex(20.4f, 440.8f, 0xFF4080C0u);
    M(0x17FC, 0);
    M(0x1E94, 0);                          /* fixed function again */
    M(0x030C, 0);
#ifdef HAVE_GPU
    if (b != nv2a_pb_cpu_backend()) {
        uint32_t hw = 0, hh = 0;
        px = (const uint32_t *)nv2a_pb_metal_host_pixels(BUF0, &hw, &hh);
        if (!px || hw != W || hh != H) {
            fprintf(stderr, "[backend-smoke] far quad: no %ux%u %s target FAIL\n", W, H, path);
            nv2a_pb_set_backend(NULL);
            return 1;
        }
    }
#endif
    for (y = 60; y < 420; y++)
        for (x = 60; x < 580; x++)
            holes += (px[y * W + x] & 0x00FFFFFFu) == 0;
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] far quad: %s %u of %u pixels left at the clear colour %s\n",
            path, holes, 360u * 520u, holes ? "FAIL" : "PASS");
    return holes != 0;
}

/* many surfaces (BO-49): two back buffers flipped in turn, the display at
 * the first, each frame a 640x480 clear of its buffer, 18 off-screen 64x64
 * targets, then a draw under a 640x448 clip at y 16 (extent 640x464): 22
 * surface/extent pairs, Burnout 3's Crash mode has 19. The walker's pick
 * must stay at the largest extent, 640x480, on the buffer just drawn. With
 * a 16-entry table the LRU dropped the 640x480 entries and the size went
 * by whichever buffer's entries survived: in the game 640x480 and 640x464
 * on alternate flips, a jumping picture. Walker only, so the CPU path.
 * Returns the failures. */
static int many_surfaces_case(void)
{
    static const uint32_t grey[4] = {0xFF808080u, 0xFF808080u, 0xFF808080u, 0xFF808080u};
    uint32_t disp_pitch = 0, disp = xbox_GetDisplayFramebuffer(&disp_pitch);
    int k, a, bad = 0;

    nv2a_pb_set_backend(nv2a_pb_cpu_backend());
    xbox_SetDisplayFramebuffer(BUF0, W * 4u);
    for (k = 0; k < 6; k++) {
        uint32_t buf = (k & 1) ? BUF1 : BUF0, i;
        const struct nv2a_pb_present *p;
        surf_clip(buf, 0, 0, W, H);
        clear_to(0xFF000000u);
        for (i = 0; i < 18; i++) {
            surf(RTT2 + 0x4000u * (i + 1), 64, 64, 1, 0xFF000080u + i);
        }
        surf_clip(buf, 0, 16, W, 448);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        quad_uv(100.0f, 100.0f, 200.0f, 200.0f, grey, NULL);
        M(0x012C, 0);                          /* FLIP_INCREMENT_WRITE */
        M(0x0130, 0);                          /* FLIP_STALL */
        p = nv2a_pb_present_state();
        if (p->offset != buf || p->w != W || p->h != H) {
            fprintf(stderr, "[backend-smoke] many surfaces: frame %d presents 0x%08X"
                    " %ux%u (want 0x%08X %ux%u)\n", k, p->offset, p->w, p->h, buf, W, H);
            bad++;
        }
    }
    xbox_SetDisplayFramebuffer(disp, disp_pitch);
    surf_clip(BUF0, 0, 0, W, H);
    nv2a_pb_set_backend(NULL);
    fprintf(stderr, "[backend-smoke] many surfaces: %d of 6 flips off the 640x480 back"
            " buffer just drawn %s\n", bad, bad ? "FAIL" : "PASS");
    return bad != 0;
}

#ifdef HAVE_GPU
/* Each case's stream on the CPU path (guest memory) and on Metal (its host
 * pixels, box-filtered at scale 2; no flip, so nothing is written back),
 * compared whole. The grow cases' guest bytes are the pattern before each
 * run, so Metal's seed reads the pattern, not the CPU frame. Then the crop.
 * Returns the failures. */
static int clip_cases(const struct nv2a_pb_backend *b, uint32_t *cpu, uint32_t *gpu)
{
    uint32_t tw = 0, th = 0, sw = 0, sh = 0;
    int cc, f = 0, k;

    for (cc = CC_CLIP; cc <= CC_DRAW; cc++) {
        uint32_t buf = cc == CC_GROW ? BUF3 : cc == CC_GROW2 ? BUF4 : BUF0;
        const uint8_t *hp;
        uint32_t hw = 0, hh = 0;
        unsigned n = cc == CC_GROW2 ? 2u : 1u;
        int ok;

        fill(buf, PATTERN);
        nv2a_pb_set_backend(nv2a_pb_cpu_backend());
        clip_stream(cc);
        memcpy(cpu, guest(buf), W * H * 4);
        fill(buf, PATTERN);
        nv2a_pb_set_backend(b);
        if (n > 1) {
            struct nv2a_host_opts o;
            memset(&o, 0, sizeof o);
            o.render_scale = n;
            nv2a_host_opts_set(&o);
        }
        clip_stream(cc);
        if (n > 1) {
            struct nv2a_host_opts o;
            memset(&o, 0, sizeof o);
            nv2a_host_opts_set(&o);
        }
        hp = nv2a_pb_metal_host_pixels(buf, &hw, &hh);
        ok = hp && hw == W * n && hh == H * n;
        if (ok && n == 1)
            memcpy(gpu, hp, W * H * 4);
        else if (ok)
            nv2a_downscale_box32(hp, hw * 4u, W, H, n, (uint8_t *)gpu, W * 4u);
        if (!ok) {
            fprintf(stderr, "[backend-smoke] %s: Metal target %ux%u (want %ux%u) FAIL\n",
                    s_clip_name[cc], hw, hh, W * n, H * n);
            f++;
            continue;
        }
        ok = compare(s_clip_name[cc], cpu, gpu);
        ok &= clip_probes(cc, "cpu", cpu);
        ok &= clip_probes(cc, "gpu", gpu);
        if (!nv2a_pb_metal_shown(buf, &tw, &th, &sw, &sh) || tw != W || th != H) {
            fprintf(stderr, "[backend-smoke] %s: one target of %ux%u (want %ux%u) FAIL\n",
                    s_clip_name[cc], tw, th, W, H);
            ok = 0;
        }
        f += !ok;
    }

    /* The frame is 320x240 of BUF0's 640x480 target: the flip shows
     * 320x240. The walker presents the largest fresh surface, so the 640x480
     * entries must first go stale: more than PRESENT_STALE_FLIPS (120)
     * flips drawing only the 320x240 clip. The walker counts a flip at
     * FLIP_INCREMENT_WRITE, as the XDK's swap pushes it, not at FLIP_STALL
     * alone. Metal first (the CPU path's clears would rewrite BUF0 and make
     * Metal's target stale), then the CPU path, whose present state is the
     * cross-check. */
    for (k = 0; k < 2; k++) {
        const struct nv2a_pb_present *p;
        int i;
        nv2a_pb_set_backend(k ? nv2a_pb_cpu_backend() : b);
        surf_clip(BUF0, 0, 0, 320, 240);
        for (i = 0; i < 122; i++) {
            clear_to(0xFF000000u);
            M(0x012C, 0);                       /* FLIP_INCREMENT_WRITE */
            M(0x0130, 0);                       /* FLIP_STALL */
        }
        p = nv2a_pb_present_state();
        if (k) {
            int ok = p->offset == BUF0 && p->w == 320 && p->h == 240;
            fprintf(stderr, "[backend-smoke] crop: cpu present 0x%08X %ux%u (want 0x%08X"
                    " 320x240) %s\n", p->offset, p->w, p->h, BUF0, ok ? "PASS" : "FAIL");
            f += !ok;
        } else if (!nv2a_pb_metal_shown(BUF0, &tw, &th, &sw, &sh) || tw != W || th != H
                   || sw != 320 || sh != 240) {
            fprintf(stderr, "[backend-smoke] crop: target %ux%u, shown %ux%u (want 640x480,"
                    " 320x240) FAIL\n", tw, th, sw, sh);
            f++;
        } else {
            fprintf(stderr, "[backend-smoke] crop: target 640x480, shown 320x240 PASS\n");
        }
    }
    surf_clip(BUF0, 0, 0, W, H);
    nv2a_pb_set_backend(NULL);
    return f;
}

/* A visibility test spanning a partial clear: two 100x100 quads counted,
 * a 50x50 clip cleared between them. Metal sets a visibility offset once per
 * pass, so the clear ends the counting pass and the second quad counts in a
 * new one (metal_on_clear); the clear itself is not a sample. Metal must
 * count the 20000 pixels the quads cover. The CPU walker's count is printed,
 * not checked: it counts 101 rows a quad (20200), a fidelity gap of its own
 * (TASKS: occlusion count semantics). Returns the failures. */
static int occ_case(const struct nv2a_pb_backend *b)
{
    static const uint32_t white[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    volatile uint32_t *r = (volatile uint32_t *)guest(REPORT);
    uint32_t count[2] = {0, 0};
    int k, a, f = 0;

    for (k = 0; k < 2; k++) {
        const struct nv2a_pb_backend *cur = k ? b : nv2a_pb_cpu_backend();
        nv2a_pb_set_backend(cur);
        surf_clip(BUF0, 0, 0, W, H);
        clear_to(0xFF000000u);
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
        r[3] = 0xFFFFFFFFu;
        M(0x17C8, 1);                          /* CLEAR_REPORT_VALUE */
        M(0x17CC, 1);                          /* ZPASS_PIXEL_COUNT_ENABLE */
        quad_uv(100.0f, 100.0f, 200.0f, 200.0f, white, NULL);
        surf_clip(BUF0, 300, 300, 50, 50);
        clear_to(0xFF0000FFu);
        surf_clip(BUF0, 0, 0, W, H);
        quad_uv(400.0f, 100.0f, 500.0f, 200.0f, white, NULL);
        M(0x17CC, 0);
        M(0x17D0, (1u << 24) | REPORT);        /* GET_REPORT */
        M(0x0210, BUF1);
        M(0x0130, 0);                          /* FLIP_STALL: the GPU done */
        for (a = 0; a < 2000 && r[3]; a++) {   /* at most 2 s */
            if (cur->on_poll)
                cur->on_poll();
            if (r[3])
                usleep(1000);
        }
        count[k] = r[3] ? 0xFFFFFFFFu : r[2];
    }
    nv2a_pb_set_backend(NULL);
    f = count[1] != 20000u;
    fprintf(stderr, "[backend-smoke] occlusion across a partial clear: gpu %u (want 20000)"
            " %s; cpu %u\n", count[1], f ? "FAIL" : "PASS", count[0]);
    return f;
}

/* metal_fb_guard: the surface is PROT_NONE after a lazy flip; a read faults,
 * the next flip reports it and switches to always, and the flip after that
 * writes back. Returns the failures. */
static int guard_case(const struct nv2a_pb_backend *b, const uint32_t *ref)
{
    volatile uint32_t *g = (volatile uint32_t *)guest(BUF0);
    uint32_t i, v;
    int f = 0;

    nv2a_pb_set_backend(b);
    for (i = 0; i < W * H; i++)
        g[i] = 0xFFFF00FFu;
    scene(SC_CLEAR_QUAD, BUF0, BUF1);   /* armed after this flip */
    v = g[0];                           /* the title read: faults once */
    f += check(v == 0xFFFF00FFu, "fb_guard: the read proceeds (stale seed)");
    for (i = 0; i < W * H; i++)
        g[i] = 0xFFFF00FFu;
    scene(SC_CLEAR_QUAD, BUF0, BUF1);   /* reports the read, switches */
    for (i = 0; i < W * H; i++)
        g[i] = 0xFFFF00FFu;
    scene(SC_CLEAR_QUAD, BUF0, BUF1);   /* written back at the flip */
    f += check(!memcmp((const void *)g, ref, W * H * 4),
               "fb_guard: after a read, the CPU frame at the flip");
    nv2a_pb_set_backend(NULL);
    return f;
}
#endif

#ifdef HAVE_GPU
/* BO-207: a live HDR switch (hdr=1, hdr_ab=2: the targets change format
 * every 2 flips). The present surface is made 640x480 by a full clear; after
 * that only a 640x448+16 clip is drawn, as on Burnout 3's menus and loading
 * screens. Every switch must leave the shown target 640x480: one made again
 * at the next draw's clip (640x464) is never taken for the 640x480 frame,
 * and every flip went out as guest bytes. Returns the failures. */
/* BO-203: a texture with an HDR picture (nv2a_texrep_register_hdr_image)
 * follows the switch in both directions. The checker texture of the other
 * scenes is registered with a solid picture, and a scene using it is drawn
 * after each of 12 flips (the targets change format every 2). The backend
 * must upload the texture again at each change of state, whatever state it
 * was drawn in before (nv2a_texrep_apply matches it: stats), and replace its
 * texels only while HDR is on. (The presented pixels are not read: in HDR
 * the host target is half float; the HDR look is checked in the game.)
 * Returns the failures. */
static int hdr_texrep_loop(const struct nv2a_pb_backend *b)
{
    static uint32_t pic[64 * 64];
    static const struct nv2a_texrep_rect all = {0, 0, 64, 64};
    static const struct nv2a_texrep_variant var = {pic, &all, 1};
    static struct nv2a_texrep_tex tex;
    uint32_t i, on = 0, off = 0;
    int f = 0, prev = -1;

    (void)b;
    for (i = 0; i < 64 * 64; i++)
        pic[i] = 0xFF00FF00u;
    tex.name = "smoke checker";
    tex.hash = nv2a_texrep_hash(guest(TEX_GUEST), 0x06u, 64, 64, 0);
    tex.color = 0x06u; tex.width = 64; tex.height = 64;
    tex.variants = &var; tex.n_variants = 1;
    nv2a_texrep_register_hdr_image(&tex, 1);
    f += check(tex.hash != 0, "texrep: the checker has a hash");
    for (i = 0; i < 12; i++) {
        uint64_t m0, r0, m1, r1;
        int hdr = nv2a_texrep_hdr(), again = hdr != prev;
        nv2a_texrep_stats(NULL, &m0, &r0);
        scene(SC_CHECKER, BUF0, BUF1);
        nv2a_texrep_stats(NULL, &m1, &r1);
        f += check(m1 - m0 == (again ? 1u : 0u),
                   hdr ? "texrep, HDR on: the texture uploaded again after a switch, not otherwise"
                       : "texrep, HDR off: the texture uploaded again after a switch, not otherwise");
        f += check(r1 - r0 == (again && hdr ? 1u : 0u),
                   "texrep: the picture replaces the texels in HDR, and only then");
        if (hdr) on++; else off++;
        prev = hdr;
        M(0x012C, 0);                      /* FLIP_INCREMENT_WRITE: the next state */
    }
    f += check(on >= 4 && off >= 4, "texrep: both states were drawn");
    nv2a_texrep_register_hdr_image(NULL, 0);
    surf_clip(BUF0, 0, 0, W, H);
    return f;
}

static int hdr_switch_case(const struct nv2a_pb_backend *b)
{
    uint32_t tw = 0, th = 0, sw = 0, sh = 0, flip;
    int i, f = 0;

    nv2a_pb_set_backend(b);
    surf_clip(BUF0, 0, 0, W, H);
    clear_to(0xFF000000u);
    M(0x012C, 0);                       /* FLIP_INCREMENT_WRITE */
    M(0x0130, 0);                       /* FLIP_STALL */
    for (i = 0; i < 10; i++) {
        surf_clip(BUF0, 0, 16, W, 448);
        clear_to(0xFF203040u + (uint32_t)i);
        M(0x012C, 0);
        M(0x0130, 0);
        flip = nv2a_pb_gpu_state()->flips;
        tw = th = 0;
        if (!nv2a_pb_metal_shown(BUF0, &tw, &th, &sw, &sh) || tw != W || th != H) {
            fprintf(stderr, "[backend-smoke] hdr switch: flip %u: target %ux%u (want %ux%u)"
                    " FAIL\n", flip, tw, th, W, H);
            f++;
        }
    }
    fprintf(stderr, "[backend-smoke] hdr switch: 10 flips, a switch every 2: %s\n",
            f ? "FAIL" : "PASS");
    surf_clip(BUF0, 0, 0, W, H);
    f += hdr_texrep_loop(b);
    nv2a_pb_set_backend(NULL);
    return f;
}
#endif

#ifdef SMOKE_WINSLOT
void winslot_on(void);
int winslot_case(const struct nv2a_pb_backend *b, const char *name, int hdr,
                 void (*frame)(uint32_t argb));
static void winslot_frame(uint32_t argb)
{
    surf_clip(BUF0, 0, 0, W, H);
    clear_to(argb);
    M(0x012C, 0);                       /* FLIP_INCREMENT_WRITE */
    M(0x0130, 0);                       /* FLIP_STALL */
}
#endif

static void build_xbe(uint8_t *xbe, size_t n)
{
    uint32_t v;
    memset(xbe, 0, n);
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);   /* base address */
    v = (uint32_t)n; memcpy(xbe + 0x108, &v, 4);    /* header size */
    v = 0;           memcpy(xbe + 0x11C, &v, 4);    /* no sections */
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);    /* section headers */
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4); /* empty thunks */
}

/* The index limit, on the CPU path: every index is vertex 0, so the
 * 0x80000-index batches are degenerate triangles and rasterise nothing.
 * Returns the failures. */
static int overflow_case(void)
{
    uint32_t max0, ov0, ff0, max, ov, ff, i, n;
    int f = 0;

    nv2a_pb_set_backend(nv2a_pb_cpu_backend());
    vb_vertex(0, 10.0f, 10.0f, 0xFFFFFFFFu);
    vb_arrays();
    nv2a_pb_exec_idx_stats(&max0, &ov0, &ff0);

    /* One word past the cap: NV_MAX_INDICES / 2 + 1 ARRAY_ELEMENT16 words. */
    M(0x17FC, 5);                          /* TRIANGLES */
    for (i = 0; i < NV_MAX_INDICES / 2u + 1u; i++)
        M(0x1800, 0);
    n = nv2a_pb_gpu_state()->idx_count;
    M(0x17FC, 0);
    nv2a_pb_exec_idx_stats(&max, &ov, &ff);
    fprintf(stderr, "[backend-smoke] overflow: batch past the cap keeps %u, max %u,"
            " %u overflowed (want %u, %u, %u) %s\n", n, max, ov - ov0,
            (unsigned)NV_MAX_INDICES, (unsigned)NV_MAX_INDICES, 1u,
            n == NV_MAX_INDICES && max == NV_MAX_INDICES && ov - ov0 == 1u ? "PASS" : "FAIL");
    f += !(n == NV_MAX_INDICES && max == NV_MAX_INDICES && ov - ov0 == 1u);

    /* One slot left: an odd count from ARRAY_ELEMENT32, then 16-bit pairs. */
    M(0x17FC, 5);
    M(0x1808, 0);
    for (i = 0; i < NV_MAX_INDICES / 2u; i++)
        M(0x1800, 0);
    n = nv2a_pb_gpu_state()->idx_count;
    M(0x17FC, 0);
    nv2a_pb_exec_idx_stats(NULL, &ov, NULL);
    fprintf(stderr, "[backend-smoke] overflow: one slot left keeps the first half: %u"
            " indices, %u overflowed (want %u, %u) %s\n", n, ov - ov0,
            (unsigned)NV_MAX_INDICES, 2u,
            n == NV_MAX_INDICES && ov - ov0 == 2u ? "PASS" : "FAIL");
    f += !(n == NV_MAX_INDICES && ov - ov0 == 2u);

    /* A 32-bit index past 0xFFFF: counted, the batch not overflowed. */
    M(0x17FC, 5);
    M(0x1800, 0);
    M(0x1808, 0x00010000u);
    M(0x17FC, 0);
    nv2a_pb_exec_idx_stats(NULL, &ov, &ff);
    fprintf(stderr, "[backend-smoke] overflow: ARRAY_ELEMENT32 0x10000 counts %u over"
            " 0xFFFF, %u overflowed (want 1, 2) %s\n", ff - ff0, ov - ov0,
            ff - ff0 == 1u && ov - ov0 == 2u ? "PASS" : "FAIL");
    f += !(ff - ff0 == 1u && ov - ov0 == 2u);

    {
        int a;
        for (a = 0; a < 16; a++)
            M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : 0x02u);
    }
    return f;
}

/* The absolute checks of bigidx and elem32, on one path's frame. */
static int probes_ok(int sc, const char *path, const uint32_t *px)
{
    const struct probe *p = sc == SC_BIGIDX ? s_probe_bigidx : s_probe_elem32;
    uint32_t n = sc == SC_BIGIDX ? sizeof s_probe_bigidx / sizeof *p
                                 : sizeof s_probe_elem32 / sizeof *p, i;
    int ok = 1;

    if (sc != SC_BIGIDX && sc != SC_ELEM32)
        return 1;
    for (i = 0; i < n; i++) {
        uint32_t got = px[p[i].y * W + p[i].x] & 0x00FFFFFFu;
        int hit = got == (p[i].argb & 0x00FFFFFFu);
        fprintf(stderr, "[backend-smoke] %-10s %s pixel (%u,%u) %06X want %06X %s\n",
                s_scene_name[sc], path, p[i].x, p[i].y, got, p[i].argb & 0x00FFFFFFu,
                hit ? "PASS" : "FAIL");
        ok &= hit;
    }
    return ok;
}

#ifdef XBOXRECOMP_HAVE_VULKAN
#include "surfmem.h"
#endif

int main(int argc, char **argv)
{
    static uint8_t xbe[0x1000];
    const char *which = getenv("RECOMP_SMOKE_BACKEND");
    const char *dump = getenv("RECOMP_SMOKE_DUMP");
    const struct nv2a_pb_backend *gpu = NULL;
    uint32_t *cpu_px, *gpu_px;
    int sc, k = 0, failures = 0;
    int guard = argc > 1 && !strcmp(argv[1], "guard");
    int noalias = argc > 1 && !strcmp(argv[1], "noalias");
    int hdrsw = argc > 1 && !strcmp(argv[1], "hdrswitch");
    int dxt = argc > 1 && !strcmp(argv[1], "dxt");
    int vol = argc > 1 && !strcmp(argv[1], "volume");
    int cube2d = argc > 1 && !strcmp(argv[1], "cube2d");
    int vstate = argc > 1 && !strcmp(argv[1], "vstate");
    int polymode = argc > 1 && !strcmp(argv[1], "polymode");
    int raster = argc > 1 && !strcmp(argv[1], "raster");
    int texshader = argc > 1 && !strcmp(argv[1], "texshader");
    int signedf = argc > 1 && !strcmp(argv[1], "signed");
    int border = argc > 1 && !strcmp(argv[1], "border");
    int immattr = argc > 1 && !strcmp(argv[1], "immattr");

    int flat = argc > 1 && !strcmp(argv[1], "flat");
    int zseed = argc > 1 && !strcmp(argv[1], "zseed");
    int wborder = argc > 1 && !strcmp(argv[1], "wborder");
    int wbuf = argc > 1 && !strcmp(argv[1], "wbuf");
    int vklayout = argc > 1 && !strcmp(argv[1], "vklayout");
    int fmt16 = argc > 1 && !strcmp(argv[1], "fmt16");
    int rbatch = argc > 1 && !strcmp(argv[1], "rbatch");
#ifdef SMOKE_WINSLOT
    int winslot = argc > 1 && !strcmp(argv[1], "winslot");
    int winslot_hdr = winslot && argc > 2 && !strcmp(argv[2], "hdr");
#endif
    int surfmem = argc > 1 && !strcmp(argv[1], "surfmem");
    int surfhdr = argc > 1 && !strcmp(argv[1], "surfhdr");

    setvbuf(stderr, NULL, _IONBF, 0);
    {
        /* No pipeline cache on disk: the Metal backend reads it once, at
         * its first frame. */
        struct nv2a_host_opts o;
        memset(&o, 0, sizeof o);
        o.shader_cache = "none";
        nv2a_host_opts_set(&o);
    }
#ifdef XBOXRECOMP_HAVE_VULKAN
    if (argc > 1 && !strcmp(argv[1], "vshhw")) {
        /* The hardware records through the backends' GLSL (vsh_hw_gpu.c). */
        int f = vsh_hw_gpu(argc > 2 && !strcmp(argv[2], "-v"));
        return f < 0 ? 77 : f ? 1 : 0;
    }
    if (argc > 1 && !strcmp(argv[1], "vshcost")) {
        /* Not a test: typical programs' shaders, for RADV_DEBUG=shaders. */
        int f = vsh_hw_cost();
        return f < 0 ? 77 : f;
    }
#endif
    if (!which)
#ifdef __APPLE__
        which = "metal";
#else
        which = "vulkan";
#endif
    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe)) {
        fprintf(stderr, "[backend-smoke] FAIL: guest memory init\n");
        return 1;
    }
    /* The index limit is the walker's alone (CPU path), so it runs before
     * the backend check: a host without a GPU backend still checks it. */
    if (hdrsw || surfhdr) {
        /* Read once, when the backend starts. */
        recomp_env_set(RENV_HDR, "1");
        recomp_env_set(RENV_HDR_AB, "2");
        guard = noalias = 1;            /* none of the walker's own cases */
    }
#ifdef SMOKE_WINSLOT
    if (winslot) {
        guard = noalias = 1;
        winslot_on();
    }
    if (winslot_hdr)
        recomp_env_set(RENV_HDR, "1");
#endif
    if (!guard && !noalias && overflow_case()) {
        fprintf(stderr, "[backend-smoke] FAIL: index limit\n");
        failures++;
    }
    /* So is the CPU clear box. */
    if (!guard && !noalias && clip_cpu_cases()) {
        fprintf(stderr, "[backend-smoke] FAIL: CPU clip clear or clear rect\n");
        failures++;
    }
    /* And clears: the value in the surface's format, a channel mask. */
    if (!guard && !noalias)
        failures += clear_cases(NULL, "cpu");
    /* And the depth of a quad at the far plane. */
    if (!guard && !noalias)
        failures += far_quad_case(nv2a_pb_cpu_backend(), "cpu");
    /* And polygon offset (the cpu path, upstream #375). */
    if (!guard && !noalias)
        failures += poly_offset_case(nv2a_pb_cpu_backend());
    if (!guard && !noalias)
        failures += poly_offset_prog_case(nv2a_pb_cpu_backend(), "cpu");
    /* And the walker's present pick under many surfaces. */
    if (!guard && !noalias)
        failures += many_surfaces_case();
#ifdef __APPLE__
    if (!strcasecmp(which, "metal")) {
        gpu = nv2a_pb_metal_backend();
        G.writebacks = nv2a_pb_metal_writebacks;
        G.host_pixels = nv2a_pb_metal_host_pixels;
        G.shown = nv2a_pb_metal_shown;
        G.wb_key = RENV_METAL_WRITEBACK;
        G.metal = 1;
    }
#endif
#ifdef XBOXRECOMP_HAVE_VULKAN
    if (!strcasecmp(which, "vulkan")) {
        gpu = nv2a_pb_vulkan_backend();
        G.writebacks = nv2a_pb_vulkan_writebacks;
        G.host_pixels = nv2a_pb_vulkan_host_pixels;
        G.shown = nv2a_pb_vulkan_shown;
        G.wb_key = RENV_VK_WRITEBACK;
    }
#endif
    if (fmt16) {
        /* 16-bit back buffers through RECOMP_FB_DUMP (fmt16_case): the CPU
         * path, then the backend and the native renderer when there is one. */
        failures += fmt16_case(nv2a_pb_cpu_backend(), "cpu");
#ifdef HAVE_GPU
        if (gpu)
            failures += fmt16_case(gpu, which);
#endif
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (gpu && nvr_backend())
            failures += fmt16_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (!gpu) {
        fprintf(stderr, "[backend-smoke] no backend '%s' on this host: GPU scenes"
                " skipped\n", which);
        return failures ? 1 : 77;
    }
    cpu_px = (uint32_t *)malloc(W * H * 4);
    gpu_px = (uint32_t *)malloc(W * H * 4);
    if (!cpu_px || !gpu_px)
        return 1;
    make_textures();
#ifdef HAVE_GPU
    if (hdrsw) {
        failures = hdr_switch_case(gpu);
        return failures ? 1 : 0;
    }
#ifdef SMOKE_WINSLOT
    if (winslot) {
        /* The window's back slot, taken and given back (winslot.c). */
        failures = winslot_case(gpu, which, winslot_hdr, winslot_frame);
        if (!winslot_hdr && nvr_backend())
            failures += winslot_case(nvr_backend(), "nvr", 0, winslot_frame);
        if (winslot_hdr) {
            nv2a_host_hdr_display(10.0f, 10.0f);
            failures += check(nv2a_host_hdr_active() && nv2a_host_hdr_potential() > 1.0f,
                              "HDR offered with the standard renderer");
            nv2a_host_hdr_unavailable();
            failures += check(!nv2a_host_hdr_active() && nv2a_host_hdr_potential() <= 1.0f,
                              "HDR neither on nor offered with the native one");
        }
        return failures ? 1 : 0;
    }
#endif
    if (surfhdr) {
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (!strcasecmp(which, "vulkan"))
            failures = surfhdr_cases(gpu, which);
#endif
        return failures ? 1 : 0;
    }
    if (surfmem) {
        /* Surfaces and the guest memory under them: the Vulkan renderers. */
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (!strcasecmp(which, "vulkan"))
            failures = surfmem_cases(gpu, which, 1);
        if (nvr_backend())
            failures += surfmem_cases(nvr_backend(), "nvr", 0);
#endif
        return failures ? 1 : 0;
    }
    if (vol) {
        failures = vol_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += vol_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (vstate) {
        /* State carried between draws: oFog (fog_carry_case); float
         * depth (float_z_case) and its read as a texture
         * (float_zread_case); polygon stipple (stipple_case); the clip
         * range's cull and clamp (zminmax_case). */
        failures = fog_carry_case(nv2a_pb_cpu_backend(), "cpu");
        failures += fog_carry_case(gpu, which);
        failures += float_z_case(nv2a_pb_cpu_backend(), "cpu");
        failures += float_z_case(gpu, which);
        failures += float_zread_case(nv2a_pb_cpu_backend(), "cpu", 1);
        failures += float_zread_case(gpu, which, 1);
        failures += zread_y16_case(nv2a_pb_cpu_backend(), "cpu");
        failures += zread_y16_case(gpu, which);
        failures += stipple_case(nv2a_pb_cpu_backend(), "cpu", 1, 1);
        failures += stipple_case(gpu, which, 1, 1);
        failures += zminmax_case(nv2a_pb_cpu_backend(), "cpu");
        failures += zminmax_case(gpu, which);
        failures += stipple_case(gpu, which, 1, 2);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend()) {
            failures += fog_carry_case(nvr_backend(), "nvr");
            failures += float_z_case(nvr_backend(), "nvr");
            failures += float_zread_case(nvr_backend(), "nvr", 1);
            failures += zread_y16_case(nvr_backend(), "nvr");
            failures += stipple_case(nvr_backend(), "nvr", 1, 1);
            failures += stipple_case(nvr_backend(), "nvr", 1, 2);
            failures += zminmax_case(nvr_backend(), "nvr");
        }
#endif
        return failures ? 1 : 0;
    }
    if (vklayout) {
        /* Render-to-texture layouts: the GPU renderers only (vklayout_case). */
        failures = vklayout_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += vklayout_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (immattr) {
        failures = immattr_case(nv2a_pb_cpu_backend(), "cpu");
        failures += immattr_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += immattr_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (polymode) {
        /* Polygon line and point modes, the edge flag (polymode_case);
         * flat shading's provoking vertex (flat_case: the GPU renderers
         * reported, not failed). */
        failures = polymode_case(nv2a_pb_cpu_backend(), "cpu");
        failures += pm_flat_case(nv2a_pb_cpu_backend(), "cpu", 1);
        failures += polymode_case(gpu, which);
        failures += pm_flat_case(gpu, which, 1);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend()) {
            failures += polymode_case(nvr_backend(), "nvr");
            failures += pm_flat_case(nvr_backend(), "nvr", 1);
        }
#endif
        return failures ? 1 : 0;
    }
    if (raster) {
        /* Lines, points, the sub-pixel snap and the fill rule (raster_case). */
        failures = raster_case(nv2a_pb_cpu_backend(), "cpu");
        failures += raster_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += raster_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (cube2d) {
        failures = cube2d_case(nv2a_pb_cpu_backend(), "cpu");
        failures += cube2d_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += cube2d_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (wbuf) {
        /* RECOMP_DEBUG=wbuf_earlyz off against on (wbuf_case). */
        failures = wbuf_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += wbuf_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (zseed) {
        /* Depth from the zeta surface's guest bytes (zseed_case). */
        failures = zseed_case(nv2a_pb_cpu_backend(), "cpu");
        failures += zseed_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += zseed_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (wborder) {
        /* The order of write-backs over shared bytes (wborder_case). Metal
         * writes no depth back. */
        failures = strcmp(which, "metal") ? wborder_case(gpu, which) + rewrite_case(gpu, which)
                                          : 0;
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += wborder_case(nvr_backend(), "nvr") + rewrite_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (rbatch) {
        failures = rbatch_cases(nv2a_pb_cpu_backend(), "cpu");
        failures += rbatch_cases(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        failures += rbatch_cases(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (flat) {
        /* The CPU rasteriser's flat shading too (raster_tri_xf, the
         * fixed-function path's provoking vertex: branch polymode). */
        failures = flat_case(nv2a_pb_cpu_backend(), "cpu", 2);
        failures += flat_case(gpu, which, 1);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += flat_case(nvr_backend(), "nvr", 1);
#endif
        return failures ? 1 : 0;
    }
    if (border) {
        failures = border_case(nv2a_pb_cpu_backend(), "cpu");
        failures += border_ext_case(nv2a_pb_cpu_backend(), "cpu");
        failures += border_case(gpu, which);
        failures += border_ext_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend()) {
            failures += border_case(nvr_backend(), "nvr");
            failures += border_ext_case(nvr_backend(), "nvr");
        }
#endif
        return failures ? 1 : 0;
    }
    if (signedf) {
        failures = signed_filter_case(nv2a_pb_cpu_backend(), "cpu");
        failures += signed_filter_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend())
            failures += signed_filter_case(nvr_backend(), "nvr");
#endif
        return failures ? 1 : 0;
    }
    if (texshader) {
        failures = dot_case(nv2a_pb_cpu_backend(), "cpu");
        failures += dotzw_case(nv2a_pb_cpu_backend(), "cpu");
        failures += dot_case(gpu, which);
        failures += dotzw_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend()) {
            failures += dot_case(nvr_backend(), "nvr");
            failures += dotzw_case(nvr_backend(), "nvr");
        }
#endif
        return failures ? 1 : 0;
    }
    if (dxt) {
        /* Tolerance: BC1-3 decode per D3D10 (Vulkan's BC formats): the
         * endpoints exact, the 1/3 and 2/3 colours and DXT5's alpha steps
         * within 3% of the range, ~8 of 255. */
        uint32_t maxd = 0;
        failures = dxt_case(gpu, dump, &maxd);
        fprintf(stderr, "[backend-smoke] %s: %s DXT as BC, largest difference %u (tolerance 8)\n",
                failures || maxd > 8 ? "FAIL" : "done", which, maxd);
        failures += maxd > 8;
#ifdef XBOXRECOMP_HAVE_VULKAN
        if (nvr_backend()) {
            int f = dxt_case(nvr_backend(), NULL, &maxd);
            fprintf(stderr, "[backend-smoke] %s: nvr DXT as BC, largest difference %u (tolerance 8)\n",
                    f || maxd > 8 ? "FAIL" : "done", maxd);
            failures += f + (maxd > 8);
        }
#endif
        return failures ? 1 : 0;
    }
    if (guard && !G.metal) {
        fprintf(stderr, "[backend-smoke] fb_guard is Metal's: skipped\n");
        return 77;
    }
    if (guard) {
        recomp_env_set(RENV_METAL_FB_GUARD, "1");
        if (!run(nv2a_pb_cpu_backend(), SC_CLEAR_QUAD, cpu_px, 0))
            return 1;
        failures = guard_case(gpu, cpu_px);
        fprintf(stderr, "[backend-smoke] %s: fb_guard\n", failures ? "FAIL" : "done");
        return failures ? 1 : 0;
    }
    if (noalias) {
        /* The cases without the check: the rewritten target must fail. */
        recomp_env_set(RENV_RT_ALIAS_CHECK, "0");
        failures = alias_cases(gpu);
        fprintf(stderr, "[backend-smoke] rt_alias_check=0: %d case(s) fail, as expected"
                " when at least 1\n", failures);
        return failures ? 0 : 1;
    }
#else
    (void)guard;
    (void)noalias;
#endif

    for (sc = 0; sc < SC_COUNT; sc++) {
        char path[512];
        if (!run(nv2a_pb_cpu_backend(), sc, cpu_px, k++)
                || !run(gpu, sc, gpu_px, k++)) {
            failures++;
            continue;
        }
        if (dump) {
            snprintf(path, sizeof path, "%s%s_cpu.bmp", dump, s_scene_name[sc]);
            write_bmp(path, cpu_px);
            snprintf(path, sizeof path, "%s%s_gpu.bmp", dump, s_scene_name[sc]);
            write_bmp(path, gpu_px);
        }
        {
            int same = compare(s_scene_name[sc], cpu_px, gpu_px);
            int pc = probes_ok(sc, "cpu", cpu_px), pg = probes_ok(sc, "gpu", gpu_px);
            /* Two blank frames match: a scene whose draws were all dropped
             * (a zero composite did that, BO-198) must not pass. */
            int cd = 0, gd = 0, drawn;
            uint32_t i;
            for (i = 0; i < W * H; i++) {
                cd |= (cpu_px[i] & 0xFFFFFFu) != 0x603010u;
                gd |= (gpu_px[i] & 0xFFFFFFu) != 0x603010u;
            }
            drawn = cd && gd;
            if (!drawn)
                fprintf(stderr, "[backend-smoke] %-10s FAIL: nothing drawn over the clear colour\n",
                        s_scene_name[sc]);
            if (!same || !pc || !pg || !drawn)
                failures++;
        }
    }
    nv2a_pb_set_backend(NULL);
#ifdef HAVE_GPU
    if (gpu) {
        int f = clip_cases(gpu, cpu_px, gpu_px);
        if (f)
            fprintf(stderr, "[backend-smoke] FAIL: %d clip-extent cases\n", f);
        failures += f;
        failures += occ_case(gpu);
    }
    if (gpu && run(nv2a_pb_cpu_backend(), SC_CLEAR_QUAD, cpu_px, 0)) {
        int f = writeback_cases(gpu, cpu_px, gpu_px);
        if (f)
            fprintf(stderr, "[backend-smoke] FAIL: %d write-back checks\n", f);
        failures += f;
        f = alias_cases(gpu);
        if (f)
            fprintf(stderr, "[backend-smoke] FAIL: %d render-target ownership checks\n", f);
        failures += f;
    }
    if (gpu)
        failures += far_quad_case(gpu, "gpu");
    if (gpu)
        failures += inflight_case(gpu);
    if (gpu)
        failures += poly_offset_case(gpu);
    if (gpu)
        failures += poly_offset_prog_case(gpu, which);
    if (gpu)
        failures += swizzled_case(gpu);
    if (gpu)
        failures += clear_cases(gpu, which);
    if (gpu)
        failures += point_case(gpu, which);
    if (gpu)
        failures += vp_arith_case(gpu, which);
#ifdef XBOXRECOMP_HAVE_VULKAN
    {   /* The native renderer draws clears its own way (nvr_on_clear). */
        const struct nv2a_pb_backend *nvr = nvr_backend();
        if (nvr) {
            failures += clear_cases(nvr, "nvr");
            failures += point_case(nvr, "nvr");
            failures += vp_arith_case(nvr, "nvr");
        }
        else
            fprintf(stderr, "[backend-smoke] no native renderer: its clears skipped\n");
    }
#endif
#endif
    if (failures) {
        fprintf(stderr, "[backend-smoke] FAIL: %d of %d scenes\n", failures, SC_COUNT);
        return 1;
    }
    fprintf(stderr, "[backend-smoke] done: %d scenes identical on both paths\n", SC_COUNT);
    return 0;
}

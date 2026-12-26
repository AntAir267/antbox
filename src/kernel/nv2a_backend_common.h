/**
 * NV2A state logic shared by the pushbuffer backends.
 *
 * Everything here is API-independent: it turns NV2A register values and
 * guest memory into plain numbers and texels, and leaves the graphics API to
 * the backend. The D3D11 backend (src/d3d/nv2a_pb_d3d11.c) and the CPU
 * rasteriser (nv2a_pb_exec.c) both use it, so a fix to a texel format, a
 * blend factor or a stage decode lands in both at once, and a new backend
 * (Metal) starts from the same tables.
 *
 * Builds on every platform: no OS or graphics headers. The per-texel and
 * per-vertex helpers are static inline because the CPU path calls them per
 * pixel.
 */
#ifndef NV2A_BACKEND_COMMON_H
#define NV2A_BACKEND_COMMON_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../d3d/d3d8_swizzle.h"
#include "../d3d/d3d8_vsh_parse.h"
#include "nv2a_pb_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------ */
/* Textures                                                                  */
/* ------------------------------------------------------------------------ */

#define NV2A_TEX_P8 0x0Bu               /* SZ_I8_A8R8G8B8, through a palette */
#define NV2A_TEX_MAGENTA 0xFFFF00FFu    /* what an undecodable texel reads as */

/* The linear format with the same texel encoding as a swizzled one.
 *
 * Swizzling changes where a texel lives, not what it says: A8R8G8B8 (0x06)
 * and LIN_A8R8G8B8 (0x12) are the same four bytes in the same order, so the
 * whole difference is the address calculation, and one decoder serves both.
 * Pairs read off the table in d3d8_xbox.h. */
static inline uint32_t nv2a_tex_linear_twin(uint32_t fmt)
{
    switch (fmt) {
    case 0x00: return 0x13;             /* L8        -> LIN_L8        */
    case 0x02: return 0x10;             /* A1R5G5B5  -> LIN_A1R5G5B5  */
    case 0x03: return 0x1C;             /* X1R5G5B5  -> LIN_X1R5G5B5  */
    case 0x04: return 0x1D;             /* A4R4G4B4  -> LIN_A4R4G4B4  */
    case 0x05: return 0x11;             /* R5G6B5    -> LIN_R5G6B5    */
    case 0x06: return 0x12;             /* A8R8G8B8  -> LIN_A8R8G8B8  */
    case 0x07: return 0x1E;             /* X8R8G8B8  -> LIN_X8R8G8B8  */
    case 0x19: return 0x1F;             /* A8        -> LIN_A8        */
    case 0x01: return 0x1B;             /* AY8       -> LIN_AY8       */
    case 0x1A: return 0x20;             /* A8Y8      -> LIN_A8Y8      */
    case 0x27: return 0x37;             /* R6G5B5    -> LIN_R6G5B5    */
    case 0x28: return 0x17;             /* G8B8      -> LIN_G8B8      */
    case 0x32: return 0x35;             /* Y16       -> LIN_Y16       */
    case 0x38: return 0x3D;             /* R5G5B5A1  -> LIN_R5G5B5A1  */
    case 0x39: return 0x3E;             /* R4G4B4A4  -> LIN_R4G4B4A4  */
    case 0x3A: return 0x3F;             /* A8B8G8R8  -> LIN_A8B8G8R8  */
    case 0x3B: return 0x40;             /* B8G8R8A8  -> LIN_B8G8R8A8  */
    case 0x3C: return 0x41;             /* R8G8B8A8  -> LIN_R8G8B8A8  */
    case 0x2A: return 0x2E;             /* D24S8     -> LIN_D24S8     */
    case 0x2B: return 0x2F;             /* F24S8     -> LIN_F24S8     */
    case 0x2C: return 0x30;             /* D16       -> LIN_D16       */
    case 0x2D: return 0x31;             /* F16       -> LIN_F16       */
    default:   return fmt;              /* already linear, P8, or unhandled */
    }
}

/* Bytes per texel of a linear format nv2a_tex_decode_texel reads (P8
 * included), 0 if it has no decoder. */
static inline uint32_t nv2a_tex_texel_bytes(uint32_t lin)
{
    switch (lin) {
    case 0x12: case 0x1E: case 0x3F: case 0x40: case 0x41: return 4;
    case 0x2E: case 0x2F: return 4;     /* depth: nv2a_tex_depth_kind */
    case 0x10: case 0x1C: case 0x11: case 0x1D: case 0x24: case 0x25:
    case 0x20: case 0x37: case 0x35: case 0x3D: case 0x3E: case 0x17: return 2;
    case 0x30: case 0x31: return 2;
    case 0x13: case 0x1F: case 0x1B: case 0x0B: return 1;
    default: return 0;
    }
}

/* The 32-bit formats that name the bytes of A8R8G8B8 in another order, for a
 * texture over a drawn target: 1 LIN_A8B8G8R8, 2 LIN_B8G8R8A8, 3
 * LIN_R8G8B8A8, 0 any other. from[order - 1] is where the texture's r, g, b, a
 * are in the target's (0 r .. 3 a), as nv2a_tex_decode_texel reads them. */
static inline int nv2a_tex_order(uint32_t lin, const uint8_t **from)
{
    static const uint8_t f[3][4] = { {2, 1, 0, 3}, {1, 0, 3, 2}, {3, 0, 1, 2} };
    if (lin < 0x3F || lin > 0x41)
        return 0;
    *from = f[lin - 0x3F];
    return (int)(lin - 0x3F) + 1;
}

/* A depth format sampled as a texture: the NV2A's shadow buffer. Sampling
 * one compares the texel's depth with the texture coordinate's (r / q, in
 * the depth buffer's units) under SET_SHADOW_COMPARE_FUNC and returns 0 or 1
 * (xemu psh.c psh_append_shadowmap). nv2a_tex_decode_texel packs the depth
 * into the colour bytes without loss (24-bit: R high, G, B low; 16-bit: R
 * high, G low; the stencil is dropped) and a backend's shader unpacks and
 * compares. 0: not depth; 1: 16-bit (max 0xFFFF); 2: 24-bit (max 0xFFFFFF).
 * The float variants (F24S8, F16) are packed as their bits, as the fixed
 * ones: none has been seen. */
static inline int nv2a_tex_depth_kind(uint32_t fmt)
{
    switch (fmt) {
    case 0x2A: case 0x2B: case 0x2E: case 0x2F: return 2;
    case 0x2C: case 0x2D: case 0x30: case 0x31: return 1;
    default: return 0;
    }
}

/* A float depth format (DEPTH_X8_Y24_FLOAT 0x2B, DEPTH_Y16_FLOAT 0x2D and
 * their linear forms 0x2F, 0x31 [verified: xemu nv2a_regs.h]): a texel's
 * depth word is read as e8m16 / e4m12 (nv2a_f24_to_float), not as an
 * integer. */
static inline int nv2a_tex_depth_float(uint32_t fmt)
{
    return nv2a_tex_depth_kind(fmt) && (fmt & 1u);
}

/* A linear colour texture over a Z24S8 depth buffer `zw` texels wide that
 * the GPU backends drew (their dt_for_zcolor): how the stage reads the
 * dwords. 1: LIN_A8R8G8B8 / LIN_X8R8G8B8, one texel a dword (Double-S.T.E.A.L
 * 2's depth of field). 2: LIN_Y16 (0x35) twice as wide, two texels a dword,
 * the even one its low half (stencil, depth bits 0-7), the odd one its high
 * half (depth bits 8-23): Midtown Madness 3 reads its 640x480 D24S8 buffer
 * as a 1280x480 Y16 texture (xemu issue #1771). 0: neither. A width or pitch
 * of 0 is not checked. */
static inline int nv2a_zcolor_kind(uint32_t color, uint32_t width, uint32_t pitch, uint32_t zw)
{
    if (pitch && pitch != zw * 4u)
        return 0;
    if (color == 0x12 || color == 0x1E)
        return 1;
    if (color == 0x35 && (!width || width == zw * 2u))
        return 2;
    return 0;
}

/* SET_TEXTURE_ADDRESS's cylinder-wrap bits (nxdk nv_regs.h
 * NV097_SET_TEXTURE_ADDRESS_CYLWRAP_U/V/P/Q: 0xF0, 0xF000, 0xF00000,
 * 0xF000000) as a mask, bit k for coordinate component k (u, v, p, q). A
 * cylinder-wrapped coordinate is interpolated the short way round: each
 * triangle's vertices take the values within half a unit of the first's
 * (nv2a_cylwrap_near). [verified: hardware golden TextureWrapMode
 * CylinderWrapping (nxdk_pgraph_tests texture_wrap_mode_tests.cpp): u and v
 * 0.5 .. 1.5 across a quad, U REPEAT, V MIRROR, CYLWRAP on both: u comes
 * out constant (the quad has no horizontal variation), v unchanged (the
 * same mirrored ramp as without); u and v 0.9 .. 1.1 the same either way.]
 * So an axis wraps only when its address mode is WRAP (1); q (no mode)
 * when its bit is set. [guess: that it is the mode and not the axis that
 * kept v; the rule for three vertices that do not fit in one unit, D3D's
 * reference rasteriser's.] */
static inline uint32_t nv2a_cylwrap_mask(uint32_t address)
{
    return ((address & 0x000000F0u) && (address & 0xFu) == 1u ? 1u : 0u)
         | ((address & 0x0000F000u) && ((address >> 8) & 0xFu) == 1u ? 2u : 0u)
         | ((address & 0x00F00000u) && ((address >> 16) & 0xFu) == 1u ? 4u : 0u)
         | ((address & 0x0F000000u) ? 8u : 0u);
}

/* t moved by whole units to within half a unit of `ref` (cylinder wrap). */
static inline float nv2a_cylwrap_near(float t, float ref)
{
    float d = t - ref;
    if (d > 0.5f || d < -0.5f)
        t -= floorf(d + 0.5f);
    return t;
}

/* Whether the size comes from the format register (swizzled and DXT, power
 * of two, mipmapped) rather than from the image-rect register (linear). */
static inline int nv2a_tex_size_from_format(uint32_t fmt)
{
    return d3d8_format_is_swizzled(fmt) || d3d8_format_dxt_block_bytes(fmt);
}

/* Level l's size: halved per level, never below 1. */
static inline uint32_t nv2a_tex_level_dim(uint32_t d, uint32_t l)
{
    d >>= l;
    return d ? d : 1u;
}

/* Bytes of guest memory a w x h texture of `levels` levels occupies, 0 if it
 * cannot be decoded. Swizzled and DXT levels are packed one after another;
 * a linear texture is one level at `pitch` bytes per row. The caller checks
 * validity and its own size limit first. */
/* SET_TEXTURE_FILTER, as every path reads it: MIN in bits 16-21, MAG in
 * 24-27, the LOD bias in 0-12. MIN: 1 nearest and 2 linear on level 0, 3/4
 * nearest/linear within the nearest level, 5/6 nearest/linear blended
 * between two levels, 7 convolution on level 0 (taken as linear). MAG: 1
 * nearest, 2 linear, 4 convolution (linear). */
static inline int nv2a_tex_filter_linear(uint32_t f, int mag)
{
    uint32_t m = mag ? (f >> 24) & 0xF : (f >> 16) & 0x3F;
    if (mag)
        return m == 2 || m == 4;
    return m == 2 || m == 4 || m == 6 || m == 7;
}

/* 0: level 0 only, 1: nearest level, 2: blend two levels. */
static inline int nv2a_tex_filter_mip(uint32_t f)
{
    uint32_t m = (f >> 16) & 0x3F;
    return m == 3 || m == 4 ? 1 : m == 5 || m == 6 ? 2 : 0;
}

/* The mip LOD bias, signed 5.8 fixed point. */
static inline float nv2a_tex_lod_bias(uint32_t f)
{
    int b = (int)(f & 0x1FFFu);
    if (b & 0x1000)
        b -= 0x2000;
    return (float)b / 256.0f;
}

/* SET_TEXTURE_FILTER's signed channels (NV_PGRAPH_TEXFILTER0_ASIGNED bit
 * 28, RSIGNED 29, GSIGNED 30, BSIGNED 31, xemu nv2a_regs.h) as the combiner
 * state's mask: bit 3 A, 2 R, 1 G, 0 B. */
static inline uint8_t nv2a_tex_signed_mask(uint32_t filter)
{
    return (uint8_t)(((filter >> 28) & 1u) << 3 | ((filter >> 29) & 1u) << 2
                   | ((filter >> 30) & 1u) << 1 | ((filter >> 31) & 1u));
}

/* The XOR that offsets those channels of a decoded A8R8G8B8 texel by 128:
 * a signed byte s becomes s + 128, unsigned and in the same order, so a
 * linear filter over the stored bytes is the filter over the signed values
 * (the shader takes 128 off again). */
static inline uint32_t nv2a_tex_signed_xor(uint8_t mask)
{
    return ((mask & 8u) ? 0x80000000u : 0u) | ((mask & 4u) ? 0x00800000u : 0u)
         | ((mask & 2u) ? 0x00008000u : 0u) | ((mask & 1u) ? 0x00000080u : 0u);
}

/* Cube-map face and its 2D coordinates for direction `c` (xemu, and the
 * D3D face order +X -X +Y -Y +Z -Z); s, t in [0,1] on the face. */
static inline uint32_t nv2a_cube_face(const float c[3], float *s, float *t)
{
    float x = c[0], y = c[1], z = c[2];
    float ax = fabsf(x), ay = fabsf(y), az = fabsf(z), ma, sc, tc;
    uint32_t face;
    if (ax >= ay && ax >= az) {
        face = x > 0 ? 0 : 1; ma = ax; sc = x > 0 ? -z : z; tc = -y;
    } else if (ay >= az) {
        face = y > 0 ? 2 : 3; ma = ay; sc = x; tc = y > 0 ? z : -z;
    } else {
        face = z > 0 ? 4 : 5; ma = az; sc = z > 0 ? x : -x; tc = -y;
    }
    if (ma == 0.0f) {
        /* A zero direction reads the +X face's texel (0, 0) [measured:
         * nxdk_pgraph_tests_golden_results Texture_cubemap/CubemapZeroVector
         * and Dot*ZeroVector, magenta]. */
        *s = *t = 0.0f;
        return 0;
    }
    *s = (sc / ma + 1.0f) * 0.5f;
    *t = (tc / ma + 1.0f) * 0.5f;
    return face;
}

/* A CUBEMAP stage given a 2D texture samples it at the direction's face
 * coordinates, in [-1, 1] and not biased [verified: xemu #1622, PR #2472,
 * glsl/psh.c remapCubeTo2D]: the face's s, and its t negated (xemu's turn
 * of the faces), the z face where no axis is strictly the largest, as
 * there. A zero direction gives (0, 0) (NV2A_TEXMODE_CUBE_2D; the GPU
 * paths' rc_cube_2d is the same). */
static inline void nv2a_cube_2d(const float c[3], float *s, float *t)
{
    float x = c[0], y = c[1], z = c[2];
    float ax = fabsf(x), ay = fabsf(y), az = fabsf(z), ma, sc, tc;
    if (ax > ay && ax > az) {
        ma = ax; sc = x > 0 ? -z : z; tc = y;
    } else if (ay > ax && ay > az) {
        ma = ay; sc = x; tc = y > 0 ? -z : z;
    } else {
        ma = az; sc = z > 0 ? x : -x; tc = y;
    }
    *s = ma > 0.0f ? sc / ma : 0.0f;
    *t = ma > 0.0f ? tc / ma : 0.0f;
}

/* Bytes from one cube-map face to the next: a face with all `levels` of
 * its levels, rounded up to the NV2A's 128-byte face alignment (xemu
 * texture.c). A linear face is `pitch` * h. */
uint32_t nv2a_tex_face_stride(uint32_t fmt, uint32_t w, uint32_t h,
                              uint32_t pitch, uint32_t levels);

uint32_t nv2a_tex_extent(uint32_t fmt, uint32_t w, uint32_t h,
                         uint32_t pitch, uint32_t levels);

/* Level l's byte offset from level 0 in a swizzled or DXT mip chain (the
 * levels before it, packed). */
static inline uint32_t nv2a_tex_level_offset(uint32_t fmt, uint32_t w,
                                             uint32_t h, uint32_t l)
{
    return l ? nv2a_tex_extent(fmt, w, h, 0, l) : 0u;
}

/* A sampler's level of detail, for a sampler that computes its own (the
 * GPU paths get it from their sampler state: MipLODBias, MinLOD, MaxLOD):
 * log2 of rho, the larger of the pixel's x and y footprints in level-0
 * texels (rho2x, rho2y are their squares), plus the filter's LOD bias,
 * clamped to CONTROL0's [lod_min, lod_max]. No footprint (0 or NaN) gives
 * lod_min. */
static inline float nv2a_tex_lod(float rho2x, float rho2y, float bias,
                                 float lod_min, float lod_max)
{
    float r2 = rho2x > rho2y ? rho2x : rho2y, l;
    if (!(r2 > 0.0f))
        return lod_min;
    l = 0.5f * log2f(r2) + bias;
    if (!(l > lod_min)) return lod_min;     /* NaN too */
    return l < lod_max ? l : lod_max;
}

/* The level(s) MIN mip mode `mip` (nv2a_tex_filter_mip) reads at a clamped
 * LOD (>= 0) of a chain of `levels`: mode 1 the nearest level (*l0), mode 2
 * the two around it, *l1 weighted *f. Level l1 == l0 with *f 0 when one
 * level is all there is. */
static inline void nv2a_tex_mip_levels(int mip, float lod, uint32_t levels,
                                       uint32_t *l0, uint32_t *l1, float *f)
{
    uint32_t top = levels ? levels - 1u : 0u, l;
    if (mip == 2) {
        l = (uint32_t)lod;                  /* lod >= 0: floor */
        if (l >= top) { *l0 = *l1 = top; *f = 0.0f; return; }
        *l0 = l; *l1 = l + 1u; *f = lod - (float)l;
        return;
    }
    l = mip == 1 ? (uint32_t)(lod + 0.5f) : 0u;
    *l0 = *l1 = l < top ? l : top;
    *f = 0.0f;
}

/* FNV-style over n bytes, four independent lanes so it runs at memory
 * speed. h is the seed (NV2A_TEX_HASH_SEED for a fresh hash). */
#define NV2A_TEX_HASH_SEED 0xCBF29CE484222325ull
uint64_t nv2a_tex_hash(const uint8_t *p, uint32_t n, uint64_t h);

/* Render-target ownership. A GPU backend keeps a target per surface the
 * title draws into, but the title owns that memory: it can free it and load
 * a stage's textures, vertices or tables there, and the old image must then
 * neither be sampled nor written back over them. Recompiled stores go
 * straight to guest memory, so there is no write tracking to ask; a target
 * keeps instead the hash of its guest bytes (pitch x h at its resolved
 * address, the bytes the seed reads and a write-back writes, clamped to the
 * window it lies in) as of the last time the backend knew them: its
 * creation and each write-back. A target not drawn in the current flip whose
 * bytes no longer hash the same was overwritten by the title and is stale.
 * One check per target per flip at most (checked_flip caches a good
 * result), plus one after each reset. */
#define NV2A_RT_WINDOW 0x08000000u   /* address compares use the low 27 bits */
/* The windows a resolved address lies in, as kernel.h's XBOX_CONTIG_BASE and
 * XBOX_CONTIG_SIZE and the 128 MB low mapping (this header takes no kernel
 * headers). */
#define NV2A_RT_CONTIG_BASE 0x80000000u
#define NV2A_RT_CONTIG_SIZE 0x04000000u
struct nv2a_rt_own {
    uint64_t mem_hash;
    uint64_t mem_sample;     /* of the same bytes, at the same instant */
    uint32_t draw_flip;      /* the flip of the last draw or clear into it */
    uint32_t checked_flip;   /* the flip of the last hash */
};

/* Hash now: the bytes are the target's (creation, write-back). */
void nv2a_rt_own_reset(struct nv2a_rt_own *o, const uint8_t *mem, uint32_t addr,
                       uint32_t pitch, uint32_t h, uint32_t flip);

static inline void nv2a_rt_own_drawn(struct nv2a_rt_own *o, uint32_t flip)
{
    o->draw_flip = flip;
}

/* 1 when the title has rewritten the target's bytes: never for a target
 * drawn this flip, nor rehashed twice in one flip. */
int nv2a_rt_own_stale(struct nv2a_rt_own *o, const uint8_t *mem, uint32_t addr,
                      uint32_t pitch, uint32_t h, uint32_t flip);

/* All of the target was cleared: what its bytes held until now is nobody's, so
 * a rewrite from before is not to be taken for one after it. The hash is taken
 * again only if a sample of the bytes (128 words spread over them) says they
 * changed since the last one: a whole depth buffer is cleared every frame, and
 * its hash is not free. A rewrite between the samples is missed, and is then
 * taken for a later one, as every one was before. */
void nv2a_rt_own_cleared(struct nv2a_rt_own *o, const uint8_t *mem, uint32_t addr,
                         uint32_t pitch, uint32_t h, uint32_t flip);

/* What a backend is about to write back over one range: `at` numbers the
 * clear or draw that last wrote it, `kind` and `i` are the backend's own.
 * Sorted oldest first, so where two lie over the same bytes the later one's
 * stay, as on the console; those of one draw keep the order given. */
struct nv2a_owed {
    uint64_t at;
    int      kind, i;
};
void nv2a_owed_sort(struct nv2a_owed *o, int n);

/* sync_guest writes back one colour target. Said once a run, when another that
 * is owed to guest memory lies in the bytes read: the first title to need both. */
#define NV2A_SYNC_TWO "the CPU reads %ux%u at 0x%08X; a second drawn target there," \
                      " %ux%u at 0x%08X, is not written back\n"

/* Hashes taken so far by the two above (tests and the profile). */
uint64_t nv2a_rt_own_hashes(void);

/* Whether [a, a + an) and [b, b + bn) share a byte, through the low 27 bits
 * (the backends' rule for "the same memory through either window"). */
static inline int nv2a_rt_overlap(uint32_t a, uint32_t an, uint32_t b, uint32_t bn)
{
    a &= NV2A_RT_WINDOW - 1u;
    b &= NV2A_RT_WINDOW - 1u;
    return an && bn && a < b + bn && b < a + an;
}

/* RECOMP_DEBUG=mem_alias (xbox_memory_layout.c): one byte per 64 KB of the
 * contiguous window, non-zero where the window (and the tiled aperture) show
 * RAM's own bytes at the same offset. NULL when the window is separate
 * storage throughout (the default). Set by the memory layout. */
extern const uint8_t *nv2a_mem_alias_map;

/* Whether guest address addr in the window or the tiled aperture is the same
 * memory as RAM at its low 26 bits. */
static inline int nv2a_mem_aliased(uint32_t addr)
{
    return nv2a_mem_alias_map && addr >= 0x80000000u
        && nv2a_mem_alias_map[(addr & (NV2A_RT_CONTIG_SIZE - 1u)) >> 16] != 0;
}

/* surfsync: whether a colour target at guest address addr writes back into
 * the bytes a depth buffer is seeded from. A zeta's bytes are read at its
 * address's low 27 bits, in RAM (dt_seed_upload, both GPU backends); RAM and
 * its mirrors sit below the contiguous window, which this runtime keeps as
 * separate storage by default (xbox_memory_layout.c: not a view of RAM, as it
 * is on the console). So a target in that window, or in the tiled aperture (a
 * view of it), writes elsewhere: syncing it before a seed waits on the GPU
 * and leaves the seed's bytes as they were (Wreckless's mission: a 256x256
 * target at 0x809B8000 drawn and then bound as zeta 0x009B8000 every
 * flip, ~8 ms on the Steam Deck). With mem_alias the window shows RAM in
 * most places, and there the write-back is the seed's bytes again. */
static inline int nv2a_rt_seeds_zeta(uint32_t addr, uint32_t zeta_base)
{
    return (addr < 0x80000000u) == (zeta_base < 0x80000000u)
        || nv2a_mem_aliased(addr < 0x80000000u ? zeta_base : addr);
}

/* Where a zeta's bytes are, from its resolved offset (nv2a_pb_dma_resolve):
 * in the contiguous window when the offset resolves there, as a colour target
 * drawn at the same offset is. Before (RECOMP_DEBUG=zeta_window=0) the GPU
 * renderers took its low 27 bits, in RAM, so a zeta the arena handed out was
 * read from RAM bytes nothing drew: Wreckless's mission. Now the window's
 * bytes are the zeta's, as the colour's are: the NV2A reads one physical
 * page through one DMA offset [verified: xemu nv_dma_map]. 0 when the bytes
 * are in neither RAM's 128 MB nor the window (no seed, no write-back). */
int nv2a_zeta_window_on(void);
static inline uint32_t nv2a_zeta_base(uint32_t resolved)
{
    if (nv2a_zeta_window_on() && resolved >= NV2A_RT_CONTIG_BASE
            && resolved - NV2A_RT_CONTIG_BASE < NV2A_RT_CONTIG_SIZE)
        return resolved;
    return resolved & (NV2A_RT_WINDOW - 1u);
}
/* Whether [base, base + bytes) lies in RAM's 128 MB or in the window. */
static inline int nv2a_zeta_span_ok(uint32_t base, uint32_t bytes)
{
    if (base >= NV2A_RT_CONTIG_BASE)
        return (uint64_t)base + bytes <= (uint64_t)NV2A_RT_CONTIG_BASE + NV2A_RT_CONTIG_SIZE;
    return (uint64_t)base + bytes <= NV2A_RT_WINDOW;
}

/* SET_SURFACE_FORMAT's anti-aliasing mode (bits 15:12) as the factors the
 * surface is stored at: CENTER_1 1x1, CENTER_CORNER_2 2x1, SQUARE_OFFSET_4
 * 2x2 [as xemu's pgraph_apply_anti_aliasing_factor, from memory]. The
 * title's clips, clear rects and positions are in 1x pixels; the hardware
 * scales them to the stored size. Test Drive: Eve of Destruction renders
 * its races into a CENTER_CORNER_2 surface (format 0x1123, 640 wide drawn,
 * pitch 2560) and samples it back as a 1280-wide texture. */
static inline void nv2a_aa_factor(uint32_t surface_format, uint32_t *fx, uint32_t *fy)
{
    uint32_t aa = (surface_format >> 12) & 0xFu;
    *fx = aa == 1u || aa == 2u ? 2u : 1u;
    *fy = aa == 2u ? 2u : 1u;
}

/* The window clip as a draw applies it, in guest pixels at the surface's
 * stored size (scaled by the anti-aliasing factor: the title sends 1x
 * pixels). Eight windows, each min to max + 1; SET_WINDOW_CLIP_TYPE 0 keeps
 * a fragment inside any window, 1 drops a fragment inside any [verified:
 * xemu pgraph/glsl/psh.c window clip, pgraph.c SET_WINDOW_CLIP_*; the
 * Window_clip hardware goldens, tests/hw_goldens]. A window with max < min
 * holds nothing. Windows outside the surface clip are left out.
 *
 * bound is what the scissor can take of it (x1/y1 exclusive): in the
 * inclusive mode the box around the windows, in the exclusive mode no
 * limit. mode says what the scissor leaves to a per-fragment test: 0 none
 * (no window set, an inclusive set whose box is one of its windows, as when
 * a title sets window 0 alone, or an exclusive set with nothing on the
 * surface), 1 inclusive, 2 exclusive; r[0..n) are then the windows tested
 * (nv2a_win_clip_pass, and the Vulkan fragment shaders' D3D8_GLSL_WINCLIP). */
struct nv2a_win_clip {
    uint32_t mode, n;
    uint32_t r[8][4];
    uint32_t bound[4];
};

static inline void nv2a_win_clip(const struct nv2a_pb_gpu *g, struct nv2a_win_clip *w)
{
    uint32_t cx0 = g->clip_x, cy0 = g->clip_y;
    uint32_t cx1 = g->clip_x + g->clip_w, cy1 = g->clip_y + g->clip_h;
    uint32_t fx, fy, i, k;
    int incl = !(g->win_clip_type & 1u), exact = 0;

    w->mode = 0;
    w->n = 0;
    w->bound[0] = w->bound[1] = 0;
    w->bound[2] = w->bound[3] = 0xFFFFFFFFu;
    if (!g->win_clip_set)
        return;
    nv2a_aa_factor(g->format, &fx, &fy);
    for (i = 0; i < 8; i++) {
        uint32_t x0 = (g->win_clip_h[i] & 0xFFFu) * fx;
        uint32_t x1 = (((g->win_clip_h[i] >> 16) & 0xFFFu) + 1u) * fx;
        uint32_t y0 = (g->win_clip_v[i] & 0xFFFu) * fy;
        uint32_t y1 = (((g->win_clip_v[i] >> 16) & 0xFFFu) + 1u) * fy;
        if (x1 <= x0 || y1 <= y0 || x1 <= cx0 || x0 >= cx1 || y1 <= cy0 || y0 >= cy1)
            continue;                       /* nothing of it on the surface */
        for (k = 0; k < w->n; k++)          /* the same window twice: once */
            if (w->r[k][0] == x0 && w->r[k][1] == y0 && w->r[k][2] == x1 && w->r[k][3] == y1)
                break;
        if (k < w->n)
            continue;
        if (!incl && x0 <= cx0 && y0 <= cy0 && x1 >= cx1 && y1 >= cy1) {
            w->bound[2] = w->bound[3] = 0;  /* exclusive over the whole clip */
            w->n = 0;
            return;
        }
        w->r[w->n][0] = x0; w->r[w->n][1] = y0; w->r[w->n][2] = x1; w->r[w->n][3] = y1;
        w->n++;
    }
    if (!incl) {
        w->mode = w->n ? 2u : 0u;
        return;
    }
    if (!w->n) {                            /* inclusive, no window on the surface */
        w->bound[2] = w->bound[3] = 0;
        return;
    }
    w->bound[0] = w->bound[1] = 0xFFFFFFFFu;
    w->bound[2] = w->bound[3] = 0;
    for (k = 0; k < w->n; k++) {
        if (w->r[k][0] < w->bound[0]) w->bound[0] = w->r[k][0];
        if (w->r[k][1] < w->bound[1]) w->bound[1] = w->r[k][1];
        if (w->r[k][2] > w->bound[2]) w->bound[2] = w->r[k][2];
        if (w->r[k][3] > w->bound[3]) w->bound[3] = w->r[k][3];
    }
    for (k = 0; k < w->n; k++)
        if (!memcmp(w->r[k], w->bound, sizeof w->bound))
            exact = 1;                      /* one window holds the others */
    w->mode = exact ? 0u : 1u;
}

/* Whether pixel (x, y), stored pixels, survives a window clip with mode 1
 * or 2 (nv2a_win_clip). */
static inline int nv2a_win_clip_pass(const struct nv2a_win_clip *w, uint32_t x, uint32_t y)
{
    uint32_t k;
    for (k = 0; k < w->n; k++)
        if (x >= w->r[k][0] && x < w->r[k][2] && y >= w->r[k][1] && y < w->r[k][3])
            return w->mode == 1u;
    return w->mode != 1u;
}

/* The colour surface's size in guest pixels, what a backend makes its
 * target at: a pitch surface's clip extent (clip_x + clip_w by clip_y +
 * clip_h); a swizzled one's SET_SURFACE_FORMAT log2 width and height (bits
 * 16-19, 24-27), whatever clip is left from before -- pbkit and the XDK set
 * no clip for a swizzled surface, so a 640x480 one left from the frame
 * buffer would make a 64x64 target ten times its size and its write-back
 * would swizzle at the wrong size over the bytes after it (xemu's
 * surface shape, Xermu 2557332c: the same rule; nxdk_pgraph_tests
 * Surface_as_vertex_array SwizzledDiffuseArray). Draws are still scissored
 * to the clip. A swizzled format with both logs 0 keeps the clip [guess:
 * no title draws a 1x1 swizzled target]. */
static inline void nv2a_surface_size(const struct nv2a_pb_gpu *g, uint32_t *w, uint32_t *h)
{
    uint32_t lw = (g->format >> 16) & 0xFu, lh = (g->format >> 24) & 0xFu;
    if (((g->format >> 8) & 0xFu) == 2u && (lw || lh)) {
        *w = 1u << lw;
        *h = 1u << lh;
        return;
    }
    *w = g->clip_x + g->clip_w;
    *h = g->clip_y + g->clip_h;
}

/* What a draw may touch, in guest pixels at the surface's stored size,
 * r = {x0, y0, x1, y1} with x1/y1 exclusive: the surface clip, bounded by
 * what a scissor can take of the window clip (nv2a_win_clip's bound). 0
 * when nothing is left. *wc, when given, is the window clip, whose mode
 * says whether a per-fragment test is still owed. */
static inline int nv2a_draw_rect_wc(const struct nv2a_pb_gpu *g, uint32_t r[4],
                                    struct nv2a_win_clip *wc)
{
    struct nv2a_win_clip local, *w = wc ? wc : &local;
    uint32_t x0 = g->clip_x, y0 = g->clip_y;
    uint32_t x1 = g->clip_x + g->clip_w, y1 = g->clip_y + g->clip_h;

    nv2a_win_clip(g, w);
    if (w->bound[0] > x0) x0 = w->bound[0];
    if (w->bound[1] > y0) y0 = w->bound[1];
    if (w->bound[2] < x1) x1 = w->bound[2];
    if (w->bound[3] < y1) y1 = w->bound[3];
    if (x0 >= x1 || y0 >= y1)
        return 0;
    r[0] = x0; r[1] = y0; r[2] = x1; r[3] = y1;
    return 1;
}

static inline int nv2a_draw_rect(const struct nv2a_pb_gpu *g, uint32_t r[4])
{
    return nv2a_draw_rect_wc(g, r, (struct nv2a_win_clip *)0);
}

/* The window clip for the Vulkan fragment shaders (D3D8_GLSL_WINCLIP): the
 * windows of *w scaled from guest pixels (gw x gh) to the host target
 * (hw x hh) as the scissor is, win[k] = {x0, y0, x1, y1}, and ctl = {mode,
 * n, 0, 0}; mode 0 leaves the shader's test off. */
static inline void nv2a_win_clip_host(const struct nv2a_win_clip *w, uint32_t gw, uint32_t gh,
                                      uint32_t hw, uint32_t hh, float win[8][4], uint32_t ctl[4])
{
    uint32_t k;
    ctl[0] = gw && gh ? w->mode : 0u;
    ctl[1] = w->n;
    ctl[2] = ctl[3] = 0;
    for (k = 0; k < 8; k++) {
        if (k < w->n && ctl[0]) {
            win[k][0] = (float)((uint64_t)w->r[k][0] * hw / gw);
            win[k][1] = (float)((uint64_t)w->r[k][1] * hh / gh);
            win[k][2] = (float)((uint64_t)w->r[k][2] * hw / gw);
            win[k][3] = (float)((uint64_t)w->r[k][3] * hh / gh);
        } else {
            win[k][0] = win[k][1] = win[k][2] = win[k][3] = 0.0f;
        }
    }
}

/* The polygon stipple for the Vulkan fragment shaders (D3D8_GLSL_STIPPLE):
 * the 32 pattern words as they are, and ctl = {1 when the pattern applies
 * (SET_STIPPLE_ENABLE and a triangle draw), gw / hw, gh / hh, 0}, the
 * guest (stored) pixels a host pixel is, as the CPU rasteriser's x and y
 * for nv2a_stipple_pass. */
static inline void nv2a_stipple_host(const struct nv2a_pb_vsh *v, int triangles,
                                     uint32_t gw, uint32_t gh, uint32_t hw, uint32_t hh,
                                     uint32_t pat[32], float ctl[4])
{
    uint32_t k;
    int on = v->stipple_en && triangles && gw && gh && hw && hh;
    ctl[0] = on ? 1.0f : 0.0f;
    /* the scale whether the pattern applies or not: the point rule reads
     * it too (D3D8_GLSL_POINT_RULE) */
    ctl[1] = gw && hw ? (float)gw / (float)hw : 0.0f;
    ctl[2] = gh && hh ? (float)gh / (float)hh : 0.0f;
    ctl[3] = 0.0f;
    for (k = 0; k < 32; k++)
        pat[k] = on ? v->stipple[k] : 0u;
}

/* What a colour clear covers, in guest pixels, box = {x0, y0, x1, y1} with
 * x1/y1 exclusive: the surface clip, bounded by the clear rect once the title
 * has set one (inclusive max, as xemu reads it), clamped to a w x h target.
 * 0 when nothing is left. One box for every path: since a GPU target serves
 * every clip of its surface (Burnout 3 clears 159x344 regions of its 640x480
 * back buffer), a whole-target clear would wipe what another clip drew. */
static inline int nv2a_clear_box(const struct nv2a_pb_gpu *g, uint32_t w, uint32_t h,
                                 uint32_t box[4])
{
    uint32_t ax = g->clip_x, ay = g->clip_y;
    uint32_t bx = g->clip_x + g->clip_w, by = g->clip_y + g->clip_h;
    if (g->clear_rect_set) {
        uint32_t fx, fy;
        uint32_t rx0 = g->clear_rect_h & 0xFFFFu, rx1 = (g->clear_rect_h >> 16) + 1u;
        uint32_t ry0 = g->clear_rect_v & 0xFFFFu, ry1 = (g->clear_rect_v >> 16) + 1u;
        nv2a_aa_factor(g->format, &fx, &fy);     /* the rect is in 1x pixels */
        rx0 *= fx; rx1 *= fx; ry0 *= fy; ry1 *= fy;
        if (rx0 > ax) ax = rx0;
        if (ry0 > ay) ay = ry0;
        if (rx1 < bx) bx = rx1;
        if (ry1 < by) by = ry1;
    }
    if (bx > w) bx = w;
    if (by > h) by = h;
    if (ax >= bx || ay >= by)
        return 0;
    box[0] = ax;
    box[1] = ay;
    box[2] = bx;
    box[3] = by;
    return 1;
}

/* SET_COLOR_CLEAR_VALUE as RGBA in 0..1 for a surface of SET_SURFACE_FORMAT
 * `surface_format`. The value is already in the surface's own format: a
 * 16-bit surface takes its low half as 1:5:5:5 or 5:6:5, not A8R8G8B8
 * reduced (reducing it again turned white 0xFFFF cyan). Alpha as xemu: 0 for
 * the Z (zero-filled) X formats, the 7 bits under a forced top bit for
 * X1A7R8G8B8, 1 where the surface has none [verified: xemu
 * pgraph/pgraph.c pgraph_get_clear_color; the 16-bit read as found by
 * danillogical/xboxrecomp e7c2efb, MIT, after jsrf-recomp e2e739c].
 * B8, G8B8 and codes xemu does not clear keep the A8R8G8B8 reading AntBox
 * had [guess: xemu asserts on them]. */
static inline void nv2a_clear_rgba(uint32_t surface_format, uint32_t v, float rgba[4])
{
    switch (surface_format & 0xFu) {
    case 0x1: case 0x2:                         /* X1R5G5B5 (Z, O) */
        rgba[0] = (float)((v >> 10) & 0x1Fu) / 31.0f;
        rgba[1] = (float)((v >> 5) & 0x1Fu) / 31.0f;
        rgba[2] = (float)(v & 0x1Fu) / 31.0f;
        break;
    case 0x3:                                   /* R5G6B5 */
        rgba[0] = (float)((v >> 11) & 0x1Fu) / 31.0f;
        rgba[1] = (float)((v >> 5) & 0x3Fu) / 63.0f;
        rgba[2] = (float)(v & 0x1Fu) / 31.0f;
        break;
    default:
        rgba[0] = (float)((v >> 16) & 0xFFu) / 255.0f;
        rgba[1] = (float)((v >> 8) & 0xFFu) / 255.0f;
        rgba[2] = (float)(v & 0xFFu) / 255.0f;
        break;
    }
    switch (surface_format & 0xFu) {
    case 0x1: case 0x4:                         /* X1R5G5B5_Z1R5G5B5, X8R8G8B8_Z8R8G8B8 */
        rgba[3] = 0.0f;
        break;
    case 0x6:                                   /* X1A7R8G8B8_Z1A7R8G8B8 */
        rgba[3] = (float)((v >> 24) & 0x7Fu) / 255.0f;
        break;
    case 0x7:                                   /* X1A7R8G8B8_O1A7R8G8B8 */
        rgba[3] = (float)(0x80u | ((v >> 24) & 0x7Fu)) / 255.0f;
        break;
    case 0x8:                                   /* A8R8G8B8 */
        rgba[3] = (float)(v >> 24) / 255.0f;
        break;
    case 0x2: case 0x3: case 0x5:               /* no alpha in the surface */
        rgba[3] = 1.0f;
        break;
    default:                                    /* as before (see above) */
        rgba[3] = (float)(v >> 24) / 255.0f;
        break;
    }
}

/* CLEAR_SURFACE's colour bits (R 0x10, G 0x20, B 0x40, A 0x80): each clears
 * its own channel only, the others keep what they hold [verified: xemu
 * pgraph/gl/draw.c glColorMask per bit, vk/draw.c a colour write mask per
 * bit]. As the bits of a pixel of the surface's colour format, for a clear
 * written into memory: pixel = (old & ~mask) | (value & mask). The X bit of
 * X1R5G5B5 goes with A [guess: it is where a 1:5:5:5 alpha would be]. */
static inline uint32_t nv2a_clear_pixel_mask(uint32_t surface_format, uint32_t param)
{
    uint32_t r, g, b, a;
    switch (surface_format & 0xFu) {
    case 0x1: case 0x2:  r = 0x7C00u; g = 0x03E0u; b = 0x001Fu; a = 0x8000u; break;
    case 0x3:            r = 0xF800u; g = 0x07E0u; b = 0x001Fu; a = 0;       break;
    case 0x9:            r = 0;       g = 0;       b = 0xFFu;   a = 0;       break;
    case 0xA: case 0xB:  r = 0;       g = 0xFF00u; b = 0x00FFu; a = 0;       break;
    default:             r = 0x00FF0000u; g = 0x0000FF00u; b = 0x000000FFu;
                         a = 0xFF000000u; break;
    }
    return ((param & 0x10u) ? r : 0) | ((param & 0x20u) ? g : 0)
         | ((param & 0x40u) ? b : 0) | ((param & 0x80u) ? a : 0);
}

/* A 32-bit colour surface's alpha byte in memory, SET_SURFACE_FORMAT
 * colour format cfmt (nxdk_pgraph_tests Blend_surface DstAlpha_* /
 * 1-DstAlpha_*, #395 [verified: the goldens' swatches fit these to the
 * pixel: e.g. O1A7 under a written alpha 0x22 shows 0x91 = 0x80 | 0x22 >> 1]):
 * X8R8G8B8_Z8 stores 0 and _O8 0xFF; X1A7R8G8B8 stores the alpha's top 7
 * bits under a top bit of 0 (Z1) or 1 (O1); A8R8G8B8 the alpha. Read back
 * (the blender's destination), the X8 forms are opaque and X1A7 gives its 7
 * bits widened to 8 (0x40 reads 0x81). Other formats pass unchanged. */
static inline uint32_t nv2a_px32_store(uint32_t cfmt, uint32_t argb)
{
    switch (cfmt & 0xFu) {
    case 0x4: return argb & 0x00FFFFFFu;
    case 0x5: return argb | 0xFF000000u;
    case 0x6: return (argb & 0x00FFFFFFu) | ((argb >> 25) << 24);
    case 0x7: return (argb & 0x00FFFFFFu) | ((argb >> 25) << 24) | 0x80000000u;
    default:  return argb;
    }
}

/* The GPU backends' colour keep mask (SET_COLOR_MASK as kept bits) on a
 * surface of colour format cfmt: an X8R8G8B8 target (Z 4, O 5) keeps its
 * alpha as cleared or seeded (0 or 0xFF, nv2a_clear_rgba / nv2a_px32_store),
 * so a texture read of it sees the stored byte (Blend_surface DstAlpha_X_*
 * [verified: the goldens' composites show alpha 0 for Z, 0xFF for O]).
 * X1A7 is not done there: its image would need the stored 7 bits for a
 * texture read and the widened alpha for blending [known failures]. */
static inline uint32_t nv2a_color_keep_for_surface(uint32_t keep, uint32_t cfmt)
{
    return (cfmt & 0xFu) == 0x4 || (cfmt & 0xFu) == 0x5 ? keep | 0xFF000000u : keep;
}

static inline uint32_t nv2a_px32_load(uint32_t cfmt, uint32_t v)
{
    uint32_t a7;
    switch (cfmt & 0xFu) {
    case 0x4: case 0x5:
        return v | 0xFF000000u;
    case 0x6: case 0x7:
        a7 = (v >> 24) & 0x7Fu;
        return (v & 0x00FFFFFFu) | (((a7 << 1) | (a7 >> 6)) << 24);
    default:
        return v;
    }
}

/* A host pixel (A8R8G8B8) as a 16-bit surface of colour code `cfmt` keeps it,
 * and back: G8B8 (0xA) its green and blue bytes, G high; X1R5G5B5 (1, 2)
 * 1:5:5:5, the X bit 0 for the Z1 code and 1 for the O1 one [guess: by their
 * names; xemu clears the Z1 alpha to 0 and the O1 one to 1]; anything else
 * R5G6B5. Unpacked with the top bits copied down (x * 527 + 23 >> 6 is
 * x * 255 / 31 rounded), alpha 1 but G8B8's. */
static inline uint16_t nv2a_px16_pack(uint32_t cfmt, uint32_t c)
{
    switch (cfmt & 0xFu) {
    case 0xA:
        return (uint16_t)(c & 0xFFFFu);
    case 0x1: case 0x2:
        return (uint16_t)(((cfmt & 0xFu) == 0x2 ? 0x8000u : 0) | ((c >> 9) & 0x7C00u)
                          | ((c >> 6) & 0x03E0u) | ((c >> 3) & 0x001Fu));
    default:
        return (uint16_t)(((c >> 8) & 0xF800u) | ((c >> 5) & 0x07E0u) | ((c >> 3) & 0x001Fu));
    }
}

static inline uint32_t nv2a_px16_unpack(uint32_t cfmt, uint16_t v)
{
    uint32_t r, g, b;
    switch (cfmt & 0xFu) {
    case 0xA:
        return 0xFF000000u | v;
    case 0x1: case 0x2:
        r = (((v >> 10) & 0x1Fu) * 527u + 23u) >> 6;
        g = (((v >> 5) & 0x1Fu) * 527u + 23u) >> 6;
        break;
    default:
        r = (((v >> 11) & 0x1Fu) * 527u + 23u) >> 6;
        g = (((v >> 5) & 0x3Fu) * 259u + 33u) >> 6;
        break;
    }
    b = ((v & 0x1Fu) * 527u + 23u) >> 6;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

/* A 16-bit surface pixel as 0x00RRGGBB with each channel's bits shifted to
 * the top of its byte and the low bits zero: the CPU rasteriser's blend
 * reads and the frame dumps (RECOMP_FB_DUMP), which have always read R5G6B5
 * this way. X1R5G5B5 (1, 2) as 1:5:5:5 and G8B8 (0xA) as its two bytes, as
 * nv2a_px16_pack writes them; before, every 16-bit surface was read as
 * R5G6B5, so Double-S.T.E.A.L 2's X1R5G5B5 back buffers dumped green and
 * banded (red's low bit landed in green's top bit) [verified: DS2 film dump
 * flip 180 re-read as 1:5:5:5 matches its window shot]. R5G6B5 and unknown
 * codes are bit for bit what they were. */
static inline uint32_t nv2a_px16_rgb(uint32_t cfmt, uint16_t v)
{
    switch (cfmt & 0xFu) {
    case 0xA:
        return ((uint32_t)(v >> 8) << 8) | (v & 0xFFu);
    case 0x1: case 0x2:
        return (((uint32_t)(v >> 10) & 0x1Fu) << 19) | (((uint32_t)(v >> 5) & 0x1Fu) << 11)
             | ((uint32_t)(v & 0x1Fu) << 3);
    default:
        return (((uint32_t)(v >> 11) & 0x1Fu) << 19) | (((uint32_t)(v >> 5) & 0x3Fu) << 10)
             | ((uint32_t)(v & 0x1Fu) << 3);
    }
}

/* A CLEAR_SURFACE that clears every colour channel: one plain clear does.
 * Some but not all: a draw with a colour write mask has to (as xemu). */
static inline int nv2a_clear_all_channels(uint32_t param)
{
    return (param & 0xF0u) == 0xF0u;
}

static inline uint8_t nv2a_clamp255(int x)
{
    return (uint8_t)(x < 0 ? 0 : x > 255 ? 255 : x);
}

/* One texel as A8R8G8B8 into *argb, from texel index u of the row at p
 * (linear formats; for a swizzled one p is the image base and u the Morton
 * index). P8 reads pal[0..pal_len), magenta for a missing palette or an
 * index past it. Returns 0, *argb untouched, for a format with no decoder. */
static inline int nv2a_tex_decode_texel(uint32_t fmt, const uint8_t *p,
                                        uint32_t u, const uint32_t *pal,
                                        uint32_t pal_len, uint32_t *argb)
{
    uint32_t t;
    switch (fmt) {

    /* 32-bit, alpha-red-green-blue in the dword. */
    case 0x12:                                      /* LIN_A8R8G8B8 */
        *argb = ((const uint32_t *)p)[u];
        return 1;
    case 0x1E:                                      /* LIN_X8R8G8B8 */
        *argb = ((const uint32_t *)p)[u] | 0xFF000000u;
        return 1;

    /* 32-bit, other channel orders. The name gives the byte order from the
     * top of the dword down, so each is a permutation of the same four. */
    case 0x3F:                                      /* LIN_A8B8G8R8 */
        t = ((const uint32_t *)p)[u];
        *argb = (t & 0xFF00FF00u) | ((t & 0xFF) << 16) | ((t >> 16) & 0xFF);
        return 1;
    case 0x40:                                      /* LIN_B8G8R8A8 */
        t = ((const uint32_t *)p)[u];
        *argb = ((t & 0xFFu) << 24) | (((t >> 8) & 0xFFu) << 16)
              | (((t >> 16) & 0xFFu) << 8) | ((t >> 24) & 0xFFu);
        return 1;
    case 0x41:                                      /* LIN_R8G8B8A8 */
        t = ((const uint32_t *)p)[u];
        *argb = ((t & 0xFFu) << 24) | (t >> 8);
        return 1;

    /* Depth, packed for the shadow compare (nv2a_tex_depth_kind). */
    case 0x2E: case 0x2F:                           /* LIN_D24S8, LIN_F24S8 */
        *argb = 0xFF000000u | (((const uint32_t *)p)[u] >> 8);
        return 1;
    case 0x30: case 0x31:                           /* LIN_D16, LIN_F16 */
        *argb = 0xFF000000u | ((uint32_t)((const uint16_t *)p)[u] << 8);
        return 1;

    /* 16-bit. */
    case 0x10:                                      /* LIN_A1R5G5B5 */
        t = ((const uint16_t *)p)[u];
        *argb = ((t & 0x8000u) ? 0xFF000000u : 0u)
              | (d3d8_expand_channel((t >> 10) & 0x1F, 5) << 16)
              | (d3d8_expand_channel((t >> 5) & 0x1F, 5) << 8)
              |  d3d8_expand_channel(t & 0x1F, 5);
        return 1;
    case 0x1C:                                      /* LIN_X1R5G5B5 */
        t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (d3d8_expand_channel((t >> 10) & 0x1F, 5) << 16)
              | (d3d8_expand_channel((t >> 5) & 0x1F, 5) << 8)
              |  d3d8_expand_channel(t & 0x1F, 5);
        return 1;
    case 0x11:                                      /* LIN_R5G6B5 */
        t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (d3d8_expand_channel((t >> 11) & 0x1F, 5) << 16)
              | (d3d8_expand_channel((t >> 5) & 0x3F, 6) << 8)
              |  d3d8_expand_channel(t & 0x1F, 5);
        return 1;
    case 0x1D:                                      /* LIN_A4R4G4B4 */
        t = ((const uint16_t *)p)[u];
        *argb = (d3d8_expand_channel((t >> 12) & 0xF, 4) << 24)
              | (d3d8_expand_channel((t >> 8) & 0xF, 4) << 16)
              | (d3d8_expand_channel((t >> 4) & 0xF, 4) << 8)
              |  d3d8_expand_channel(t & 0xF, 4);
        return 1;

    /* 8-bit. */
    case 0x13:                                      /* LIN_L8 */
        t = p[u];
        *argb = 0xFF000000u | (t << 16) | (t << 8) | t;
        return 1;
    case 0x1F:                                      /* LIN_A8 */
        *argb = ((uint32_t)p[u] << 24) | 0x00FFFFFFu;
        return 1;
    case 0x1B:                                      /* LIN_AY8: Y in all four */
        *argb = (uint32_t)p[u] * 0x01010101u;
        return 1;
    case 0x0B:                                      /* P8, through the palette */
        t = p[u];
        *argb = (pal && t < pal_len) ? pal[t] : NV2A_TEX_MAGENTA;
        return 1;

    /* 16-bit, the rest of the D3D8 set. */
    case 0x20:                                      /* LIN_A8Y8: Y low, A high */
        t = ((const uint16_t *)p)[u];
        *argb = ((t >> 8) << 24) | (t & 0xFFu) * 0x010101u;
        return 1;
    case 0x17:                                      /* LIN_G8B8 (and V8U8) */
        /* xemu's table loads it as GL_RG8 (low byte red, high byte green)
         * and swizzles to (R, G, R, G): so B and R are the low byte, G and
         * A the high one. A bump-map stage reads it back from b and g. */
        t = ((const uint16_t *)p)[u];
        *argb = ((t >> 8) << 24) | ((t & 0xFFu) << 16) | ((t >> 8) << 8)
              | (t & 0xFFu);
        return 1;
    case 0x35:                                      /* LIN_Y16 */
        /* Red and alpha 1, green the high byte, blue the low one [verified:
         * hardware golden Texture_format TexFmt_Y16(_L) is red to white,
         * red 255 throughout and green = blue; which byte is green is
         * xemu's (RG8 swizzled ONE, G, R, ONE), the golden's texels have
         * both bytes equal]. Was grey from the high byte. */
        t = ((const uint16_t *)p)[u];
        *argb = 0xFFFF0000u | (t & 0xFF00u) | (t & 0xFFu);
        return 1;
    case 0x37:                                      /* LIN_R6G5B5 */
        t = ((const uint16_t *)p)[u];
        *argb = 0xFF000000u
              | (d3d8_expand_channel((t >> 10) & 0x3F, 6) << 16)
              | (d3d8_expand_channel((t >> 5) & 0x1F, 5) << 8)
              |  d3d8_expand_channel(t & 0x1F, 5);
        return 1;
    case 0x3D:                                      /* LIN_R5G5B5A1 */
        t = ((const uint16_t *)p)[u];
        *argb = ((t & 1u) ? 0xFF000000u : 0u)
              | (d3d8_expand_channel((t >> 11) & 0x1F, 5) << 16)
              | (d3d8_expand_channel((t >> 6) & 0x1F, 5) << 8)
              |  d3d8_expand_channel((t >> 1) & 0x1F, 5);
        return 1;
    case 0x3E:                                      /* LIN_R4G4B4A4 */
        t = ((const uint16_t *)p)[u];
        *argb = (d3d8_expand_channel(t & 0xF, 4) << 24)
              | (d3d8_expand_channel((t >> 12) & 0xF, 4) << 16)
              | (d3d8_expand_channel((t >> 8) & 0xF, 4) << 8)
              |  d3d8_expand_channel((t >> 4) & 0xF, 4);
        return 1;

    /* 4:2:2 packed YUV, two texels per four bytes: how a title hands over a
     * decoded video frame. The chroma pair is shared between an even texel
     * and the one after it, so the group is found by masking the bottom bit
     * of the index. Decoded raw, as the hardware samples it: red Y, green
     * Cb, blue Cr, alpha 1 [verified: nxdk_pgraph_tests d1206d2
     * color_space_convert_tests.cpp YUY2_OffVsOn / UYVY_OffVsOn, "R=Y, G=Cb,
     * B=Cr ... not converted on fetch"; xemu ea019931cc texture.c]. The
     * conversion to RGB is SET_CONTROL0's, after the final combiner
     * (nv2a_csc_apply8); filtering and the combiners see YCbCr. */
    case 0x24:                                      /* YUY2: Y0 Cb Y1 Cr */
    case 0x25: {                                    /* UYVY: Cb Y0 Cr Y1 */
        uint32_t yoff = (fmt == 0x24) ? 0u : 1u;
        const uint8_t *g = p + (size_t)(u & ~1u) * 2;
        uint32_t y  = g[(u & 1u) ? 2 + yoff : yoff];
        uint32_t cb = g[1 - yoff];
        uint32_t cr = g[3 - yoff];
        *argb = 0xFF000000u | (y << 16) | (cb << 8) | cr;
        return 1;
    }

    default:
        return 0;
    }
}

/* Texels in levels 0..levels-1 of a w x h texture. */
size_t nv2a_tex_texels(uint32_t w, uint32_t h, uint32_t levels);

/* One swizzled or DXT level of w x h at mem into out (A8R8G8B8, row-major,
 * 0 for a texel with no decoder); returns the guest bytes it took, which is
 * where the next level starts. */
uint32_t nv2a_tex_decode_level(const uint8_t *mem, uint32_t fmt, uint32_t w,
                               uint32_t h, const uint32_t *pal,
                               uint32_t pal_len, uint32_t *out);

/* A whole texture into out (nv2a_tex_texels() entries, A8R8G8B8): level 0
 * (w x h), then each further level packed after it. Swizzled and DXT
 * formats read `levels` levels from mem; a linear one reads one level at
 * `pitch` bytes per row. */
void nv2a_tex_decode(const uint8_t *mem, uint32_t fmt, uint32_t w, uint32_t h,
                     uint32_t pitch, uint32_t levels, const uint32_t *pal,
                     uint32_t pal_len, uint32_t *out);

/* ------------------------------------------------------------------------ */
/* Volume textures (FORMAT DIMENSIONALITY 3)                                  */
/* ------------------------------------------------------------------------ */

/* A volume's levels follow one another, each w x h x d halved per level
 * (none below 1) [verified: xemu pgraph/vk/texture.c, the dimensionality 3
 * upload]. A swizzled level is one box in Z order, x, y and z taking an
 * address bit each in turn (xbox_swizzle_masks_3d). A DXT level is the
 * blocks of every slice, in groups of four slices: within a group block row,
 * then block column, then slice [verified: xemu pgraph/s3tc.c
 * s3tc_decompress_3d], so bw * bh * d blocks. Decoded, a level is d slices
 * of h rows of w texels (A8R8G8B8), slice 0 first. Linear formats have no
 * volume form (xemu asserts so): 0 bytes, nothing decoded. */
uint32_t nv2a_tex_volume_level_bytes(uint32_t fmt, uint32_t w, uint32_t h, uint32_t d);
uint32_t nv2a_tex_volume_extent(uint32_t fmt, uint32_t w, uint32_t h, uint32_t d,
                                uint32_t levels);
size_t   nv2a_tex_volume_texels(uint32_t w, uint32_t h, uint32_t d, uint32_t levels);
/* One level into out; returns its bytes in guest memory (0: not a format a
 * volume can have, out untouched). */
uint32_t nv2a_tex_decode_volume_level(const uint8_t *mem, uint32_t fmt, uint32_t w,
                                      uint32_t h, uint32_t d, const uint32_t *pal,
                                      uint32_t pal_len, uint32_t *out);
/* Every level, each packed after the one before (nv2a_tex_volume_texels). */
void nv2a_tex_decode_volume(const uint8_t *mem, uint32_t fmt, uint32_t w, uint32_t h,
                            uint32_t d, uint32_t levels, const uint32_t *pal,
                            uint32_t pal_len, uint32_t *out);

/* ------------------------------------------------------------------------ */
/* Texture stages                                                            */
/* ------------------------------------------------------------------------ */

/* One texture stage as the registers program it. */
struct nv2a_stage {
    uint32_t offset, color, width, height, pitch, addr_u, addr_v;
    uint32_t palette, pal_len;  /* P8: resolved palette address, entries */
    uint32_t filter;            /* SET_TEXTURE_FILTER as written */
    uint32_t levels;            /* mip levels (1 for linear, or without
                                 * NV2A_STAGE_MIPS) */
    uint32_t lod_min, lod_max;  /* CONTROL0 LOD clamps, within levels    */
    uint32_t fmt_levels;        /* FORMAT's MIPMAP_LEVELS as stored (>= 1):
                                 * the memory layout, whatever is sampled */
    int      cube;              /* FORMAT CUBEMAP_ENABLE: six faces      */
    uint32_t dims;              /* FORMAT DIMENSIONALITY: 1, 2 or 3      */
    uint32_t depth;             /* a volume's (dims 3, size from format):
                                 * 1 << BASE_SIZE_P; else 1             */
    uint32_t addr_p;            /* SET_TEXTURE_ADDRESS P (r) wrap mode   */
    int      valid;
    int      on;        /* CONTROL0 enable as used (never-set stage 0 counts on) */
    int      mode;      /* 0 none, 1 2D, 4 pass-through, other: sampled as 2D */
    int      raw_mode;  /* the shader program's mode before the gating */
    int      alpha_kill; /* CONTROL0 bit 2 ALPHA_KILL_ENABLE: a texel of alpha 0 kills the pixel (BO-226) */
    int      border_src; /* FORMAT BORDER_SOURCE (bit 3): 1 the border colour, 0 the texture's own */
    uint32_t border;    /* SET_TEXTURE_BORDER_COLOR (0x1B24), raw A8R8G8B8 */
    /* BORDER_SOURCE texture on a swizzled or DXT texture (nv2a_stage_inset):
     * the format's size, the logical one the coordinates are relative to;
     * width, height and depth are then the image in memory, the logical
     * texture at texel (4, 4, 4) of it. 0: no such border. */
    uint32_t inset_w, inset_h, inset_d;
    uint32_t aniso;     /* CONTROL0 MAX_ANISOTROPY: 1, 2, 4 or 8 (nv2a_stage_aniso) */
};

/* A texture with its own border (FORMAT BORDER_SOURCE 0, swizzled or DXT)
 * is stored as an image of at least twice its size, 16 the least, per axis,
 * the texture at texel 4 of it and four texels of border around it; the
 * coordinates stay relative to the format's size, so (0, 0) is texel
 * (4, 4) [measured: nxdk_pgraph_tests_golden_results Texture_border
 * 2D_BorderTex_SZ (1x1 .. 32x32, 16x1, 8x2, 4x8: B1x1 shows one texel
 * inside four of border each side) and 3D_BorderTex_SZ (r 1.0 reads the
 * border slices after the four of the texture); a cube map's faces likewise,
 * each face's texture its centre (Cube_BorderTex_SZ: the faces show their
 * own w x w checker, no border). xemu's texture.c / psh.c
 * apply_border_adjustment take the same layout]. A linear texture's is not
 * known (xemu: unimplemented): none. */
static inline uint32_t nv2a_inset_dim(uint32_t logical)
{
    return logical * 2u < 16u ? 16u : logical * 2u;
}

/* Which of stage t's axes read the border colour (nv2a_stage_border_bits):
 * address mode 4 (BORDER, xemu nv2a_regs.h NV_PGRAPH_TEXADDRESS0_ADDRU_BORDER)
 * with FORMAT's BORDER_SOURCE the colour. A texel outside the texture on
 * such an axis is SET_TEXTURE_BORDER_COLOR as written, raw A8R8G8B8 whatever
 * the texture's format or component order [measured:
 * nxdk_pgraph_tests_golden_results Texture_border_color/TextureBorderColor,
 * 0x33FF22CC around every format, ARGB, XRGB, ABGR, BGRA, RGBA, A8 and
 * YB16YA16 alike], and in the filter's own domain: on a signed channel the
 * byte is taken as the offset form, 0x00 reading -1 and 0xFF +1 [measured:
 * Texture_signed_component_tests/BorderSigned]. Bit 0 u, 1 v, 2 the filter
 * is linear (tent: the border blends over half a texel at the edge, as the
 * same goldens' TENT bars); 0 when no axis borders. Bit 3: a volume's p (r)
 * axis. The same on every stage that samples a texture, at whatever
 * coordinate the stage computes: a dependent lookup's, a volume's, a cube
 * face's (where only a linear filter's half texel at the face's edges can
 * reach it) [guess: no golden draws a border colour but on 2D; the 2D rule
 * carried over]. A mipmapped texture borders at the sampled level's size
 * [guess: the filter's half texel is the level's]. BORDER_SOURCE 0, the
 * texture's own border texels: nv2a_inset_dim. */
static inline uint32_t nv2a_stage_border_bits(const struct nv2a_stage *t)
{
    uint32_t b = 0;
    if (!t->border_src)
        return 0;
    if (t->addr_u == 4)
        b |= 1u;
    if (t->addr_v == 4)
        b |= 2u;
    if (t->dims == 3 && t->addr_p == 4)
        b |= 8u;
    if (b && (nv2a_tex_filter_linear(t->filter, 1) || nv2a_tex_filter_linear(t->filter, 0)))
        b |= 4u;
    return b;
}

/* The combiner shader's mode (NV2ATextureMode, d3d8_combiners_parse.h) for
 * stage n in BRDF (8) or one of the dot-product modes the texture shader
 * allows there (DOT_ZW 10 in stages 2-3, DOT_RFLCT_DIFF 11 in stage 2,
 * DOT_RFLCT_SPEC 12, DOT_STR_3D 13, DOT_STR_CUBE 14, DOT_RFLCT_SPEC_CONST 18
 * in stage 3: xemu psh_regs.h); -1 for any other mode or stage. A cube
 * mode's stage with a cube map keeps its mode, one with a 2D texture (or
 * none: the dots still feed the stages after it) takes the _2D form
 * (20-23); DOT_STR_3D takes 24 unless `vol`, the backend binding the
 * texture as a volume. DOTPRODUCT (17) and DOT_ST (9) are the backends'
 * own, as before. */
static inline int nv2a_stage_dot_mode(const struct nv2a_stage *t, int n, int vol)
{
    int cube = t->mode && t->cube;
    switch (t->raw_mode) {
    case 8:  return n >= 2 ? 8 : -1;
    case 10: return n >= 2 ? 10 : -1;
    case 11: return n == 2 ? (cube ? 11 : 20) : -1;
    case 12: return n == 3 ? (cube ? 12 : 21) : -1;
    case 13: return n == 3 ? (t->mode && vol ? 13 : 24) : -1;
    case 14: return n == 3 ? (cube ? 14 : 22) : -1;
    case 18: return n == 3 ? (cube ? 18 : 23) : -1;
    default: return -1;
    }
}

/* Stage n is bound as a cube map (samplerCube): CUBEMAP, or a cube-map dot
 * mode, with a cube texture (nv2a_stage_dot_mode). */
static inline int nv2a_stage_cube_bound(const struct nv2a_stage *t, int n)
{
    int m = nv2a_stage_dot_mode(t, n, 0);
    return t->mode && t->cube
        && (t->mode == 3 || m == 11 || m == 12 || m == 14 || m == 18);
}

/* The stages whose ALPHA_KILL_ENABLE applies (a sampled texture: not NONE,
 * PASSTHRU or CLIPPLANE), bit n for stage n; RECOMP_DEBUG=alpha_kill=0 none
 * (BO-226). */
uint32_t nv2a_alpha_kill_mask(const struct nv2a_stage *s, uint32_t flips);

#define NV2A_STAGE_MIPS        1u   /* count mip levels as xemu does */
#define NV2A_STAGE_P8_PALETTE  2u   /* P8 is valid only with a palette */
#define NV2A_STAGE_PITCH_LINEAR 4u  /* pitch 0 for a swizzled or DXT texture */

typedef uint32_t (*nv2a_dma_resolve_fn)(uint32_t offset);

/* SET_TEXTURE_PALETTE (0x1B20 + 0x40 * stage): DMA offset in bits 6-31,
 * length 256 >> bits 2-3 entries of A8R8G8B8. *pal is the resolved guest
 * address, 0 for none. */
static inline void nv2a_tex_palette_decode(uint32_t reg,
                                           nv2a_dma_resolve_fn resolve,
                                           uint32_t *pal, uint32_t *len)
{
    *pal = (reg & ~0x3Fu) ? resolve(reg & ~0x3Fu) : 0;
    *len = 256u >> ((reg >> 2) & 3u);
}

/* Stage n from its 16 registers r (SET_TEXTURE_OFFSET 0x1B00 + 0x40 * n
 * onwards) and their written flags, with the shader-stage program
 * (shader_set false: stage 0 2D, the rest off). mode is the program's mode,
 * 0 where it asks for a texture the stage cannot give (disabled or
 * invalid; pass-through, 4, needs none). */
void nv2a_stage_decode(int n, const uint32_t *r, const uint8_t *set,
                       int shader_set, uint32_t shader_prog,
                       nv2a_dma_resolve_fn resolve, unsigned flags,
                       struct nv2a_stage *t);

/* ------------------------------------------------------------------------ */
/* Vertex attributes                                                         */
/* ------------------------------------------------------------------------ */

/* SET_VERTEX_DATA_ARRAY_FORMAT type codes: NV2A_VTX_* (d3d8_vsh_parse.h). */

/* A normalised unsigned byte as a float, b / 255.0f: the quotient of every
 * byte, worked out by the compiler (a division per colour channel was most of
 * a D3DCOLOR's decode; BO-282). tests/nv2a_vtx_gather checks all 256 against
 * the division. */
#define NV2A_U8F(i)   ((float)(i) / 255.0f)
#define NV2A_U8F4(i)  NV2A_U8F(i), NV2A_U8F((i) + 1), NV2A_U8F((i) + 2), NV2A_U8F((i) + 3)
#define NV2A_U8F16(i) NV2A_U8F4(i), NV2A_U8F4((i) + 4), NV2A_U8F4((i) + 8), NV2A_U8F4((i) + 12)
#define NV2A_U8F64(i) NV2A_U8F16(i), NV2A_U8F16((i) + 16), NV2A_U8F16((i) + 32), NV2A_U8F16((i) + 48)
static const float nv2a_vtx_unorm8[256] = {
    NV2A_U8F64(0), NV2A_U8F64(64), NV2A_U8F64(128), NV2A_U8F64(192)
};
#undef NV2A_U8F64
#undef NV2A_U8F16
#undef NV2A_U8F4
#undef NV2A_U8F

/* A normalised signed short as a float, s / 32767.0f clamped to -1. The
 * product in double rounds to the same float as the quotient for every s:
 * the quotient is never within 2^-40 of a float's rounding boundary (its
 * denominator is 32767), and the product is within 2^-52 of it. Exact, and
 * no division (tests/nv2a_vtx_gather checks all 65536). */
static inline float nv2a_vtx_snorm16(int16_t s)
{
    float f = (float)((double)s * (1.0 / 32767.0));
    return f < -1.0f ? -1.0f : f;
}

/* CMP's fields as floats (nv2a_backend_common.c): x and y (11 bits each,
 * signed) over 1023, z (the top 10, signed) over 511, by the field's bits. */
extern const float nv2a_vtx_cmp11[2048];
extern const float nv2a_vtx_cmp10[1024];

/* One attribute of `size` components of `type` at p as float4, missing
 * components (0,0,0,1). Returns 0 for a type with no decoder (out is then
 * (0,0,0,1)). Decoded the way xemu hands them to GL. */
static inline int nv2a_vtx_decode(uint32_t type, uint32_t size,
                                  const uint8_t *p, float out[4])
{
    uint32_t i;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    switch (type) {
    case NV2A_VTX_D3DCOLOR:
        /* A DWORD 0xAARRGGBB, so little-endian bytes are B,G,R,A -- not the
         * component order of every other format here. Returned as R,G,B,A. */
        out[0] = nv2a_vtx_unorm8[p[2]];
        out[1] = nv2a_vtx_unorm8[p[1]];
        out[2] = nv2a_vtx_unorm8[p[0]];
        out[3] = nv2a_vtx_unorm8[p[3]];
        return 1;
    case NV2A_VTX_FLOAT:
        for (i = 0; i < size && i < 4; i++)
            memcpy(&out[i], p + 4 * i, 4);
        return 1;
    case NV2A_VTX_UBYTE:
        for (i = 0; i < size && i < 4; i++)
            out[i] = nv2a_vtx_unorm8[p[i]];
        return 1;
    case NV2A_VTX_S1:
        for (i = 0; i < size && i < 4; i++) {
            int16_t s;
            memcpy(&s, p + 2 * i, 2);
            out[i] = nv2a_vtx_snorm16(s);
        }
        return 1;
    case NV2A_VTX_S32K:
        for (i = 0; i < size && i < 4; i++) {
            int16_t s;
            memcpy(&s, p + 2 * i, 2);
            out[i] = (float)s;
        }
        return 1;
    case NV2A_VTX_CMP: {
        uint32_t w;
        memcpy(&w, p, 4);
        out[0] = nv2a_vtx_cmp11[w & 0x7FFu];
        out[1] = nv2a_vtx_cmp11[(w >> 11) & 0x7FFu];
        out[2] = nv2a_vtx_cmp10[w >> 22];
        return 1;
    }
    default:
        return 0;
    }
}

/* The slot (0 .. mask) of a small memo for a key of n 32-bit words: a word-
 * wise FNV-1a, folded. The backends keep the last few dozen shader and
 * pipeline choices this way, since a race frame switches between that many
 * combiner and blend setups and a single remembered one sent most draws to
 * the full lookup (a byte-wise hash under a lock). The memo still compares
 * the whole key; the slot only picks where to look. */
static inline unsigned nv2a_memo_slot(const uint32_t *w, size_t n, unsigned mask)
{
    uint32_t h = 2166136261u;
    size_t i;
    for (i = 0; i < n; i++)
        h = (h ^ w[i]) * 16777619u;
    return (unsigned)(h ^ (h >> 15)) & mask;
}

/* The lowest and highest of n 16-bit indices into *lo and *hi, which hold
 * the starting values (0xFFFF and 0 for a fresh range): the scan each backend
 * did for itself, once. The running values are 32-bit, as they were: with
 * 16-bit ones clang 11 (the Linux release compiler) made it three times
 * slower. */
static inline void nv2a_idx_range(const uint16_t *v, uint32_t n,
                                  uint32_t *lo, uint32_t *hi)
{
    uint32_t a = *lo, b = *hi, i;
    for (i = 0; i < n; i++) {
        uint32_t x = v[i];
        if (x < a) a = x;
        if (x > b) b = x;
    }
    *lo = a;
    *hi = b;
}

/* The vertices lo .. lo + count - 1 of a draw as float4s, vertex by vertex:
 * vertex i's input k at out[(i * nf4 + k) * 4], input k being the stream
 * d->attr[slot[k]]. Each element is what nv2a_vtx_decode makes of it; an
 * input that is off (no size or stride, no array offset, an inline payload
 * too short, a type with no decoder) is its SET_VERTEX_DATA value inl[slot[k]].
 * mem is the guest memory base (xbox_GetMemoryOffset()). The stores go out
 * in address order, which write-combined upload memory needs; the per-element
 * work (the stream's base, its kind, how many of an inline payload's
 * vertices it reaches) is worked out once per draw. */
void nv2a_vtx_gather(const struct nv2a_pb_draw *d, const int *slot, int nf4,
                     uint32_t lo, uint32_t count, const float (*inl)[4],
                     const uint8_t *mem, float *out);

/* The guest bytes nv2a_vtx_gather reads for vertices lo .. lo + count - 1:
 * the array inputs' ranges, those that meet as one (start in rlo[], length
 * in rn[], at most nf4),
 * physical (& 0x07FFFFFF); inline payloads and inputs that are off read no
 * guest memory. A backend writes back what it holds over these first: a
 * title may render into memory and draw from it as a vertex array
 * (Splashdown's water grid; nxdk_pgraph_tests Surface_as_vertex_array).
 * Returns the number of ranges. */
int nv2a_vtx_ranges(const struct nv2a_pb_draw *d, const int *slot, int nf4,
                    uint32_t lo, uint32_t count, uint32_t *rlo, uint32_t *rn);

/* ------------------------------------------------------------------------ */
/* Primitives and programs                                                   */
/* ------------------------------------------------------------------------ */

enum nv2a_topology {
    NV2A_TOPO_NONE = 0,
    NV2A_TOPO_POINTS,
    NV2A_TOPO_LINES,
    NV2A_TOPO_TRIANGLES
};

/* Point, line and triangle lists from any NV097 primitive (NV_PRIM_*):
 * the n indices at v, each rebased by -base, into out (room for 3 * n).
 * Returns the index count and sets *topo; 0 and NV2A_TOPO_NONE for an
 * unknown primitive. Strips keep their winding, loops close. */
uint32_t nv2a_prim_to_list(uint32_t prim, const uint16_t *v, uint32_t n,
                           uint32_t base, uint32_t *out,
                           enum nv2a_topology *topo);

/* Polygon modes (SET_FRONT/BACK_POLYGON_MODE 0x038C/0x0390, nv2a_pb_vsh
 * poly_mode_front/back): 0x1B00 point, 0x1B01 line, 0x1B02 fill
 * [verified: xemu nv2a_regs.h NV097_SET_FRONT_POLYGON_MODE_V_*]; anything
 * else, 0 before a title sends one included, is fill. */
enum nv2a_poly_mode { NV2A_POLY_FILL = 0, NV2A_POLY_LINE, NV2A_POLY_POINT };
static inline enum nv2a_poly_mode nv2a_poly_mode(uint32_t m)
{
    return m == 0x1B01u ? NV2A_POLY_LINE : m == 0x1B00u ? NV2A_POLY_POINT : NV2A_POLY_FILL;
}

/* Whether NV_PRIM_* is drawn as polygons (a polygon mode applies to it). */
static inline int nv2a_prim_is_poly(uint32_t prim)
{
    return prim >= NV_PRIM_TRIANGLES && prim <= NV_PRIM_POLYGON;
}

/* Whether SET_EDGE_FLAG counts for a primitive: independent triangles,
 * quads and polygons. Strips and fans draw every edge [verified:
 * nxdk_pgraph_tests Edge_flag/Disabled golden: with the flag off Tri, Quad
 * and Poly drawn as lines vanish, QStrip and TFan are whole; GL's rule]. */
static inline int nv2a_prim_edge_flags(uint32_t prim)
{
    return prim == NV_PRIM_TRIANGLES || prim == NV_PRIM_QUADS || prim == NV_PRIM_POLYGON;
}

/* The edge flag a vertex takes when none was sent with it: SET_EDGE_FLAG's
 * last value, on (GL's default) until a title sends one. */
static inline int nv2a_edge_flag(const struct nv2a_pb_vsh *v)
{
    return !v->edge_flag_sent || v->edge_flag != 0;
}

/* ---- Kelvin's rasterisation rules (branch rasterfix) ---------------------
 *
 * Sub-pixel snap: the screen x and y a vertex leaves the transform with are
 * truncated to 1/16 pixel before set-up [verified: Vertex_shader_rounding
 * AdjacentGeometry goldens -- a quad edge at +0.5624 rasterises as one at
 * +0.5, one at +0.5625 does not; xemu roundScreenCoords does the same].
 * Truncated toward zero, as xemu's trunc() [guess for negative x, y].
 * Fill: the top-left rule on the snapped edges [verified: the same goldens at
 * +0.5000 take the left column and the top row of a quad, not the right
 * column or the bottom row]. */
static inline float nv2a_snap16(float v)
{
    return (v > -8388608.0f && v < 8388608.0f) ? truncf(v * 16.0f) / 16.0f : v;
}

/* SET_LINE_WIDTH in pixels (nv2a_pb_vsh.line_width). */
static inline float nv2a_line_width(const struct nv2a_pb_vsh *v)
{
    return v->line_width_set ? (float)v->line_width / 8.0f : 1.0f;
}

/* A line's pixels [verified: fitted to the Edge_flag, Stipple_tests and
 * nxdk_pgraph_tests Line_width goldens, widths 1/8 to 32, exact at width 1
 * (3609 of 3609 pixels) and within 0-6 tie pixels at the others]:
 *
 *   with M the major axis (|dM| >= |dN|), N the minor, a pixel centre c is
 *   on the line from a to b of width W when
 *     0 <= (c - a).(b - a) / |b - a|^2 < 1      (caps square to the line)
 *     -h < e <= h,  h = W * (1/2 + |dN / dM| / 4)
 *   where e is c's minor-axis distance from the line, negated when dN < 0.
 *
 * So the minor-axis extent grows with the slope (a 45-degree line of width 1
 * covers 1.5 pixels across its minor axis, not Bresenham's one), the ends are
 * cut square to the line, and a line on an exact pixel edge takes the pixel
 * on the side it runs towards in N (a vertical line at x = 160 lights column
 * 160, not 159). The start is in, the end out [guess: fits within 1-3 tie
 * pixels; the screen-order rule fits as well].
 *
 * nv2a_line_quad: that region as a quadrilateral a0 b0 b1 a1 (cx, cy), for a
 * rasteriser with the top-left rule: each side is moved by eps where the
 * rule above and top-left disagree on its ties (eps 0: not at all), then
 * every side moved out by margin. Returns 0 for a line of no length. */
static inline int nv2a_line_quad(float ax, float ay, float bx, float by, float width,
                                 float eps, float margin, float cx[4], float cy[4])
{
    float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy, len;
    int xmaj = fabsf(dx) >= fabsf(dy);
    float dM = xmaj ? dx : dy, dN = xmaj ? dy : dx;
    float h, ox, oy, ux, uy, hp, hm, ts, te, f, k;

    if (!(l2 > 0.0f) || !(width > 0.0f))
        return 0;
    len = sqrtf(l2);
    h = width * (0.5f + 0.25f * fabsf(dN / dM));
    /* o: square to the line, minor-axis distance h from it, pointing to +N. */
    f = h * fabsf(dM) / l2;
    ox = -dy * f; oy = dx * f;
    if ((xmaj ? oy : ox) < 0.0f) { ox = -ox; oy = -oy; }
    ux = dx / len; uy = dy / len;
    hp = h; hm = h; ts = 0.0f; te = 0.0f;
    k = len / fabsf(dM);                    /* minor-axis distance a unit square to the line */
    if (eps > 0.0f) {
        /* Top-left takes an edge whose inward normal n has n.x > 0, or
         * n.x == 0 and n.y > 0. */
#define NV2A_TL_(nx, ny) ((nx) > 0.0f || ((nx) == 0.0f && (ny) > 0.0f))
        int want_p = dN >= 0.0f;            /* e = +h is in on the +N side when dN >= 0 */
        int have_p = NV2A_TL_(-ox, -oy), have_m = NV2A_TL_(ox, oy);
        int have_s = NV2A_TL_(ux, uy), have_e = NV2A_TL_(-ux, -uy);
        if (want_p != have_p)  hp += want_p ? eps * k : -eps * k;
        if (!want_p != have_m) hm += !want_p ? eps * k : -eps * k;
        ts = have_s ? 0.0f : eps;           /* the start in */
        te = have_e ? -eps : 0.0f;          /* the end out */
#undef NV2A_TL_
    }
    {
        float sp = (hp + margin * k) / h, sm = (hm + margin * k) / h;
        float t0 = -(ts + margin), t1 = len + te + margin;
        float a0x = ax + ux * t0, a0y = ay + uy * t0, b0x = ax + ux * t1, b0y = ay + uy * t1;
        cx[0] = a0x - ox * sm; cy[0] = a0y - oy * sm;
        cx[1] = b0x - ox * sm; cy[1] = b0y - oy * sm;
        cx[2] = b0x + ox * sp; cy[2] = b0y + oy * sp;
        cx[3] = a0x + ox * sp; cy[3] = a0y + oy * sp;
    }
    return 1;
}

/* The same rule as a test, exact for 1/16-snapped ends (nv2a_snap16) and
 * widths in 1/8 pixels: the CPU rasteriser's. Positions in 1/16 pixels,
 * lw in 1/8 pixels, c the pixel centre (16 x + 8, 16 y + 8). */
static inline int nv2a_line_covers(int64_t ax, int64_t ay, int64_t bx, int64_t by,
                                   int64_t lw, int64_t cx, int64_t cy)
{
    int64_t dx = bx - ax, dy = by - ay, dot = (cx - ax) * dx + (cy - ay) * dy;
    int64_t l2 = dx * dx + dy * dy, dM, dN, D, H;
    int xmaj = (dx < 0 ? -dx : dx) >= (dy < 0 ? -dy : dy);

    if (!l2 || dot < 0 || dot >= l2)
        return 0;
    dM = xmaj ? dx : dy;
    dN = xmaj ? dy : dx;
    /* D = d * |dM| in 1/256 px^2 against h * |dM| = lw * (|dM| + |dN| / 2)
     * in the same units (lw in 1/8 px, d and dM in 1/16), both doubled. */
    D = xmaj ? (cy - ay) * dM - (cx - ax) * dN : (cx - ax) * dM - (cy - ay) * dN;
    if (dM < 0) D = -D;
    if (dN < 0) D = -D;
    D *= 2;
    H = lw * (2 * (dM < 0 ? -dM : dM) + (dN < 0 ? -dN : dN));
    return -H < D && D <= H;
}

/* The provoking vertex of a flat-shaded primitive (SET_SHADE_MODE FLAT
 * 0x1D00), as a position in the batch. `i` numbers the triangle or quad as
 * the CPU rasteriser's loops do: TRIANGLES and QUADS the first vertex of
 * the primitive, TRIANGLE_STRIP the triangle (vertices i .. i + 2),
 * TRIANGLE_FAN the triangle (0, i, i + 1), QUAD_STRIP the quad's first
 * vertex (i, i + 1, i + 3, i + 2), lines the segment's first end. `first`
 * is SET_FLAT_SHADE_OP 1. The one rule for the CPU rasteriser and the GPU
 * lists (nv2a_prim_to_list_pv) [verified: nxdk_pgraph_tests Shade_model goldens Fixed_*_Flat_First/Last,
 * every primitive: triangles i / i + 2, strips i / i + 2, fans i / i + 1
 * (never the hub), quads and quad strips the fourth vertex either way,
 * polygons vertex 0 either way; xemu glsl/geom.c agrees]. */
static inline uint32_t nv2a_provoking(uint32_t prim, uint32_t i, int first)
{
    switch (prim) {
    case NV_PRIM_LINES:                       /* the segment i, i + 1 */
    case NV_PRIM_LINE_STRIP:
    case NV_PRIM_LINE_LOOP:      return first ? i : i + 1;
    case NV_PRIM_TRIANGLES:
    case NV_PRIM_TRIANGLE_STRIP: return first ? i : i + 2;
    case NV_PRIM_TRIANGLE_FAN:   return first ? i : i + 1;
    case NV_PRIM_QUADS:
    case NV_PRIM_QUAD_STRIP:     return i + 3;
    case NV_PRIM_POLYGON:        return 0;
    default:                     return i;
    }
}

/* A polygon primitive's outline (polygon mode LINE, NV2A_TOPO_LINES) or
 * vertices (POINT, NV2A_TOPO_POINTS) as a list: what the console draws when
 * front and back take the same mode. Unlike nv2a_prim_to_list's triangles,
 * a quad or polygon has no diagonals, and for TRIANGLES / QUADS / POLYGON
 * an edge is drawn when the flag of the vertex it starts at is on (a point
 * when its vertex's is): edge[i] for the batch's i-th vertex, or, with
 * edge NULL, edge_all for every vertex. f, when not NULL and f->cull is
 * set, drops the primitives culling removes: xy holds each vertex's screen
 * position (x, y; index v[i] - base), ok whether it has one, cull 1 keeps
 * front faces (BACK culled), 2 back faces, cw_front FRONT_FACE CW. Without
 * culling a strip's, fan's or quad strip's shared edges are listed once.
 * Indices rebased by -base; room in out for 6 * n. Returns the index count
 * (0 for a primitive that is not a polygon). */
struct nv2a_outline_face {
    const float *xy;
    const uint8_t *ok;
    int cull, cw_front;
};
uint32_t nv2a_prim_to_outline(uint32_t prim, const uint16_t *v, uint32_t n,
                              uint32_t base, const uint8_t *edge, int edge_all,
                              int points, const struct nv2a_outline_face *f, uint32_t *out);

/* RECOMP_GPU_CPU_READS, a comma list: the WxH sizes in it (at most max; the
 * renderers write such targets back at every flip), and whether "release" is
 * in it (the executor writes a small target back before a semaphore release). */
int nv2a_cpu_read_sizes(uint32_t (*size)[2], int max);
int nv2a_cpu_reads_release(void);

/* How a GPU renderer draws a batch under the polygon modes. cull is the
 * draw's culling (0 none, 1 back faces, 2 front faces), non_solid whether
 * the device draws polygons as lines and points (Vulkan fillModeNonSolid).
 * Returns 0: filled, as with both modes FILL. 1: as nv2a_poly_outline
 * (p->points: its POINT list), when both faces take one mode: the console's
 * outline, edge flags and all, culled by p->cull. 2: as triangles in
 * polygon mode p->mode (NV2A_POLY_*) with culling p->cull, and, when
 * p->second >= 0, again in mode p->second with the front faces culled (front
 * and back modes differ, nothing culled): a quad's or polygon's diagonals
 * are drawn and the edge flag is not read in this case [the console draws
 * neither; no geometry stage here to drop them]. */
struct nv2a_poly_plan {
    int points, mode, cull, second;
};
int nv2a_poly_plan(const struct nv2a_pb_vsh *v, uint32_t prim, int cull, int non_solid,
                   struct nv2a_poly_plan *p);

/* The list nv2a_poly_plan's case 1 draws: nv2a_prim_to_outline of the batch
 * (vertices lo .. lo + count - 1, edge flags d->edge or nv2a_edge_flag),
 * with p->cull worked out from the vertices' screen positions: the program
 * run on the CPU (nv2a_vsh_run, as nv2a_lines_expand) or, without one, the
 * positions as given. Room in out for 6 * d->idx_count. */
uint32_t nv2a_poly_outline(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                           const struct nv2a_poly_plan *p, uint32_t lo, uint32_t count,
                           const uint8_t *mem, uint32_t *out);
/* Flat shading (SET_SHADE_MODE FLAT, 0x1D00; anything else is smooth): each
 * primitive takes its colours from one vertex, the provoking one, which
 * SET_FLAT_SHADE_OP (0x09FC, xemu SET_PROVOKING_VERTEX) picks: 1 first,
 * 0 last [verified: xemu nv2a_regs.h NV_PGRAPH_CONTROL_3_PROVOKING_VERTEX,
 * pgraph/glsl/geom.c]. nv2a_flat_pv: 0 smooth, else NV2A_PV_FIRST or
 * NV2A_PV_LAST, for nv2a_prim_to_list_pv. */
#define NV2A_PV_FIRST 1
#define NV2A_PV_LAST  2
static inline int nv2a_flat_pv(const struct nv2a_pb_vsh *v)
{
    if (v->shade_mode != 0x1D00u)
        return 0;
    return v->flat_first ? NV2A_PV_FIRST : NV2A_PV_LAST;
}

/* nv2a_prim_to_list with each list primitive's provoking vertex
 * (nv2a_provoking) first, for a renderer that keeps Vulkan's default
 * (first-vertex) convention and reads the colours `flat`. pv 0 is
 * nv2a_prim_to_list. Which vertex of the NV2A primitive provokes, as xemu's
 * geometry shader (pgraph/glsl/geom.c) takes it, the Shade_model hardware
 * goldens agreeing:
 *   lines, line strips and loops: the segment's first or last end;
 *   triangles: the first or last;
 *   triangle strips: triangle i's vertex i (first) or i + 2 (last);
 *   triangle fans: triangle i's (vertices 0, i + 1, i + 2) i + 1 (first) or
 *     i + 2 (last), never the hub;
 *   polygons: vertex 0 either way (all one colour);
 *   quads and quad strips: the quad's fourth vertex either way (each quad
 *     one colour).
 * Each triangle is rotated, which keeps its winding. A quad's fourth
 * vertex is in only one of the two triangles of the smooth split (quads
 * 0-2, the Fixed_Quad_Smooth golden's centre; quad strips v1-v2, the
 * QuadStrip_Smooth goldens), so a flat quad is split on the other diagonal,
 * the one through its fourth vertex: the same colour, but the other
 * attributes of a quad that is not a parallelogram interpolate along that
 * diagonal [guess: the hardware keeps one split; the CPU rasteriser does]. */
uint32_t nv2a_prim_to_list_pv(uint32_t prim, const uint16_t *v, uint32_t n,
                              uint32_t base, uint32_t *out,
                              enum nv2a_topology *topo, int pv);

/* BO-385, lines at a render scale above 1. The NV2A draws a line one pixel
 * wide and has no width to set; xemu draws it surface_scale_factor pixels
 * wide (glLineWidth in pgraph/gl/draw.c, a dynamic vkCmdSetLineWidth in
 * pgraph/vk/draw.c where the device has wideLines), so a line looks as at
 * 1x at any scale. Metal has no line width at all and Vulkan's wideLines is
 * optional (Adreno), so here a line list of a scaled target becomes two
 * triangles a segment, one guest pixel wide, drawn by the backend's
 * pass-through vertex stage (vs_pass and its twins): the batch's vertices
 * are run through the vertex program on the CPU (nv2a_vsh_run, as the
 * software rasteriser does) or, without a program, taken as the
 * pre-transformed vertices they are.
 *
 * nv2a_wide_lines: whether a draw of this topology into a target w guest
 * pixels wide drawn hw host pixels wide is expanded (at 1x too since branch
 * rasterfix: the quad is the hardware's line, nv2a_line_quad, which no host
 * line mode draws; not with RECOMP_DEBUG=wide_lines=0, not with fog on,
 * which Metal's pass-through stage does not carry). nv2a_wide_lines_fog:
 * the same with fog on too (branch gpufeat, Vulkan and native): with fog on
 * a program's fog distance rides in the position's w, which their vs_pass
 * sends on as o_fog for the per-pixel fog function.
 *
 * nv2a_lines_expand: the n indices at lidx (line list pairs, rebased by
 * -lo, of `count` vertices from lo) into out, NV2A_WL_F4 float4s a vertex
 * (the pass-through layout: position in surface pixels with 1/w, oD0, oD1,
 * oT0..oT3), and oidx, a triangle list. Room: 2 * n vertices and 3 * n
 * indices. A segment with an end the program could not place (behind the
 * eye, not finite) is left out. Returns the index count (6 a segment); the
 * vertex count is two thirds of it. */
#define NV2A_WL_F4 7
int nv2a_wide_lines(const struct nv2a_pb_vsh *v, enum nv2a_topology topo,
                    uint32_t w, uint32_t hw);
int nv2a_wide_lines_fog(const struct nv2a_pb_vsh *v, enum nv2a_topology topo,
                        uint32_t w, uint32_t hw);
uint32_t nv2a_lines_expand(const struct nv2a_pb_draw *d, const struct nv2a_pb_vsh *v,
                           const uint32_t *lidx, uint32_t n, uint32_t lo, uint32_t count,
                           const uint8_t *mem, float *out, uint32_t *oidx);

/* FNV-1a over the vertex program's slots, from v->start through the slot
 * with the FINAL bit (or the end). *len, if given, gets the slot count. */
uint32_t nv2a_vsh_program_hash(const struct nv2a_pb_vsh *v, uint32_t *len);

/* ------------------------------------------------------------------------ */
/* Depth, stencil, alpha test and blending                                   */
/* ------------------------------------------------------------------------ */

/* Compare functions in GL's order (SET_DEPTH_FUNC / SET_ALPHA_FUNC take GL's
 * 0x200 NEVER .. 0x207 ALWAYS, SET_STENCIL_FUNC its low bits), which is also
 * D3D11_COMPARISON_* - 1 and MTLCompareFunction's order. */
enum nv2a_cmp {
    NV2A_CMP_NEVER = 0, NV2A_CMP_LESS, NV2A_CMP_EQUAL, NV2A_CMP_LEQUAL,
    NV2A_CMP_GREATER, NV2A_CMP_NOTEQUAL, NV2A_CMP_GEQUAL, NV2A_CMP_ALWAYS
};

/* A GL compare code as nv2a_cmp; anything else tests as ALWAYS. */
static inline uint32_t nv2a_cmp_from_gl(uint32_t gl)
{
    return (gl >= 0x200 && gl <= 0x207) ? gl - 0x200 : NV2A_CMP_ALWAYS;
}

/* Whether `a cmp b` passes (a the incoming value, b the stored or ref). */
static inline int nv2a_cmp_test_u(uint32_t cmp, uint32_t a, uint32_t b)
{
    switch (cmp) {
    case NV2A_CMP_NEVER:    return 0;
    case NV2A_CMP_LESS:     return a <  b;
    case NV2A_CMP_EQUAL:    return a == b;
    case NV2A_CMP_LEQUAL:   return a <= b;
    case NV2A_CMP_GREATER:  return a >  b;
    case NV2A_CMP_NOTEQUAL: return a != b;
    case NV2A_CMP_GEQUAL:   return a >= b;
    default:                return 1;
    }
}

static inline int nv2a_cmp_test_f(uint32_t cmp, float a, float b)
{
    switch (cmp) {
    case NV2A_CMP_NEVER:    return 0;
    case NV2A_CMP_LESS:     return a <  b;
    case NV2A_CMP_EQUAL:    return a == b;
    case NV2A_CMP_LEQUAL:   return a <= b;
    case NV2A_CMP_GREATER:  return a >  b;
    case NV2A_CMP_NOTEQUAL: return a != b;
    case NV2A_CMP_GEQUAL:   return a >= b;
    default:                return 1;
    }
}

/* Stencil ops, in D3D11_STENCIL_OP_* - 1 (and MTLStencilOperation) order. */
enum nv2a_stencil_op {
    NV2A_SOP_KEEP = 0, NV2A_SOP_ZERO, NV2A_SOP_REPLACE, NV2A_SOP_INCR_SAT,
    NV2A_SOP_DECR_SAT, NV2A_SOP_INVERT, NV2A_SOP_INCR, NV2A_SOP_DECR
};

/* GL's stencil op codes; anything else keeps. */
static inline uint32_t nv2a_stencil_op_from_gl(uint32_t gl)
{
    switch (gl) {
    case 0x0000: return NV2A_SOP_ZERO;
    case 0x1E01: return NV2A_SOP_REPLACE;
    case 0x1E02: return NV2A_SOP_INCR_SAT;
    case 0x1E03: return NV2A_SOP_DECR_SAT;
    case 0x150A: return NV2A_SOP_INVERT;
    case 0x8507: return NV2A_SOP_INCR;
    case 0x8508: return NV2A_SOP_DECR;
    default:     return NV2A_SOP_KEEP;
    }
}

/* Whether a draw's stencil test can do anything: the test enabled with a
 * function other than ALWAYS, or an op other than KEEP under a nonzero
 * write mask. A test that is on but ALWAYS / KEEP, KEEP, KEEP neither
 * rejects a fragment nor writes the buffer, so the draw does not touch the
 * zeta at all: colour written into its bytes (Ed, Edd n Eddy's shadow-volume
 * count, xemu #1010) survives (nxdk_pgraph_tests #412, Color_zeta_overlap
 * ColorWriteIntoStencil). The backends bind the depth buffer for a draw
 * only when this or the depth test says so. */
static inline int nv2a_stencil_used(int enable, uint32_t func, uint32_t wmask,
                                    const uint32_t op[3])
{
    if (!enable)
        return 0;
    if ((func & 7u) != NV2A_CMP_ALWAYS)
        return 1;
    return (wmask & 0xFFu)
        && (nv2a_stencil_op_from_gl(op[0]) != NV2A_SOP_KEEP
            || nv2a_stencil_op_from_gl(op[1]) != NV2A_SOP_KEEP
            || nv2a_stencil_op_from_gl(op[2]) != NV2A_SOP_KEEP);
}

/* Whether a draw with that test can change the buffer. One that is used and
 * keeps everything only reads it: the buffer is no newer than it was. */
static inline int nv2a_stencil_writes(int used, uint32_t wmask, const uint32_t op[3])
{
    return used && (wmask & 0xFFu)
        && (nv2a_stencil_op_from_gl(op[0]) != NV2A_SOP_KEEP
            || nv2a_stencil_op_from_gl(op[1]) != NV2A_SOP_KEEP
            || nv2a_stencil_op_from_gl(op[2]) != NV2A_SOP_KEEP);
}

/* The stencil value op makes of v (before the write mask). */
static inline uint32_t nv2a_stencil_op_apply(uint32_t op, uint32_t v,
                                             uint32_t ref)
{
    switch (op) {
    case NV2A_SOP_ZERO:     return 0;
    case NV2A_SOP_REPLACE:  return ref;
    case NV2A_SOP_INCR_SAT: return v < 255u ? v + 1u : 255u;
    case NV2A_SOP_DECR_SAT: return v ? v - 1u : 0u;
    case NV2A_SOP_INVERT:   return ~v;
    case NV2A_SOP_INCR:     return v + 1u;
    case NV2A_SOP_DECR:     return v - 1u;
    default:                return v;
    }
}

/* SET_SURFACE_FORMAT's zeta field: 1 = Z16, else Z24S8. The largest depth
 * value, and a CLEAR_SURFACE value as depth in [0,1]. */
static inline float nv2a_zmax(uint32_t surface_format)
{
    return ((surface_format >> 4) & 0xF) == 1 ? 65535.0f : 16777215.0f;
}

static inline float nv2a_zclear_depth(uint32_t surface_format, uint32_t zclear)
{
    return ((surface_format >> 4) & 0xF) == 1
         ? (float)(zclear & 0xFFFFu) / 65535.0f
         : (float)(zclear >> 8) / 16777215.0f;
}

/* Float depth: SET_CONTROL0 bit 12 (Z_FORMAT) stores the zeta surface's
 * depth as a float with no sign bit, Z24S8 as e8m16 (a float32 shifted
 * right by 7), Z16 as e4m12 [verified: xemu pgraph/util.h
 * convert_f24_to_float, convert_f16_to_float; nv2a_regs.h
 * NV097_SET_CONTROL0_Z_FORMAT (1 << 12)]. Window z then runs to the
 * format's float maximum instead of 0xFFFF / 0xFFFFFF: XDK D3D8Types.h
 * D3DZ_MAX_F16 511.9375 and D3DZ_MAX_F24S8 1.0e30 ("back off a bit from
 * the max"), as xemu's f16_max / f24_max. The renderers keep depth as
 * z / zmax (the CPU path's floats, Vulkan's D32_SFLOAT where the device has
 * it), so the float formats are a different zmax and clear value; z is not
 * rounded to e8m16 / e4m12 [guess: a tie the rounding would make is rare]. */
#define NV2A_CONTROL0_Z_FLOAT (1u << 12)
#define NV2A_CONTROL0_TEX_PERSPECTIVE (1u << 20)

/* SET_CONTROL0 bit 20, TEXTURE_PERSPECTIVE_ENABLE (nxdk nv_regs.h): clear,
 * the attributes are interpolated linearly in screen space, colours as well
 * as texture coordinates [verified: hardware goldens
 * Texture_perspective_enable TexPerspective_Textured / _Untextured: with it
 * clear a quad of w INF, 1, 0.98, 0 draws a plain checker and a plain
 * Gouraud blend, with it set the perspective-correct smear]. D3D sets it
 * (Wreckless writes CONTROL0 0x100001 / 0x110001 only). The fog distance
 * goes with them [guess]. */
static inline int nv2a_tex_perspective(uint32_t control0)
{
    return (control0 & NV2A_CONTROL0_TEX_PERSPECTIVE) != 0;
}
/* SET_CONTROL0 bits 31:28, COLOR_SPACE_CONVERT: 0 none, 1 CrYCb to RGB
 * (BT.601 studio swing), 2 the full-range form [verified: xemu ea019931cc
 * nv2a_regs.h NV097_SET_CONTROL0_COLOR_SPACE_CONVERT 0xF0000000, values 0..2,
 * which it asserts; a title sets it through
 * the D3DRS_YUVENABLE render state when it draws
 * a film from a YUV surface]. It converts the pixel the final combiner
 * (fog included) made, red Y, green Cb, blue Cr, into RGB, before the alpha
 * test and blending, alpha untouched, textured or not [verified:
 * nxdk_pgraph_tests d1206d2 Diffuse_OffVsOn, PipelineOrder_FogBlendAlpha].
 * 3..15 are not known (xemu asserts): taken as none [guess]. */
#define NV2A_CONTROL0_CSC_SHIFT 28
static inline int nv2a_csc_mode(uint32_t control0)
{
    uint32_t m = control0 >> NV2A_CONTROL0_CSC_SHIFT;
    return m == 1u || m == 2u ? (int)m : 0;
}

/* The conversion of one 8-bit pixel, in place: c[0] Y, c[1] Cb, c[2] Cr in,
 * R, G, B out. Fixed point in 1/256, fitted to the hardware frames
 * (tests/hw_goldens/golden/Color_space_convert, nxdk_pgraph_tests_golden_results
 * 91ff0b66): each channel a minimax fit, exact on the neutral (grey) swatches,
 * over the swatches of Diffuse_OffVsOn, FullRangeCrYCb and the test's stated
 * values [verified: R and B of mode 1 exact on all 11 points, G within 1;
 * mode 2 within 1, G within 2; the hardware's internal form is not known, a
 * linear 8-bit model fits no channel's G exactly]. BT.601's 298/409/100/
 * 208/516 is 3-4 off in green. The GLSL (D3D8_GLSL_CSC) is the same integer
 * sums. A negative sum is 0 (no shift of a negative number). */
static inline void nv2a_csc_apply8(int mode, uint8_t c[3])
{
    int y = c[0], cb = (int)c[1] - 128, cr = (int)c[2] - 128, v[3], k;
    if (mode == 1) {
        int l = 298 * (y - 16);
        v[0] = l - 3 * cb + 408 * cr - 176;
        v[1] = l - 96 * cb - 205 * cr + 208;
        v[2] = l + 516 * cb + cr - 226;
    } else if (mode == 2) {
        int l = y << 8;
        v[0] = l - cb + 358 * cr;
        v[1] = l - 88 * cb - 182 * cr + 188;
        v[2] = l + 455 * cb + cr;
    } else {
        return;
    }
    for (k = 0; k < 3; k++)
        c[k] = v[k] <= 0 ? 0u : v[k] >= 255 * 256 ? 255u : (uint8_t)(v[k] >> 8);
}

/* nv2a_csc_apply8 on a float pixel (red, green, blue in 0..1, alpha kept):
 * each channel first to 8 bits, as the combiner hands it on. */
static inline void nv2a_csc_apply(int mode, float col[4])
{
    uint8_t c[3];
    int k;
    if (!mode)
        return;
    for (k = 0; k < 3; k++) {
        float f = col[k] < 0.0f ? 0.0f : col[k] > 1.0f ? 1.0f : col[k];
        c[k] = (uint8_t)(f * 255.0f + 0.5f);
    }
    nv2a_csc_apply8(mode, c);
    for (k = 0; k < 3; k++)
        col[k] = (float)c[k] / 255.0f;
}

/* nv2a_csc_apply8 on an A8R8G8B8 pixel. */
static inline uint32_t nv2a_csc_argb(int mode, uint32_t argb)
{
    uint8_t c[3];
    if (!mode)
        return argb;
    c[0] = (uint8_t)(argb >> 16); c[1] = (uint8_t)(argb >> 8); c[2] = (uint8_t)argb;
    nv2a_csc_apply8(mode, c);
    return (argb & 0xFF000000u) | ((uint32_t)c[0] << 16) | ((uint32_t)c[1] << 8) | c[2];
}

/* The frozen renderers (D3D11, Metal; ANTBOX.md "Renderer: Vulkan only")
 * keep the conversion at decode they had before CONTROL0's was modelled: a
 * decoded YUY2 / UYVY texel (raw, nv2a_tex_decode_texel) to RGB, BT.601
 * studio swing, as the D3D8 upload path does. n texels in place. */
static inline void nv2a_tex_yuv_legacy_rgb(uint32_t fmt, uint32_t *argb, size_t n)
{
    size_t i;
    if (fmt != 0x24 && fmt != 0x25)
        return;
    for (i = 0; i < n; i++) {
        int c  = (int)((argb[i] >> 16) & 0xFFu) - 16;
        int cu = (int)((argb[i] >> 8) & 0xFFu) - 128;
        int cv = (int)(argb[i] & 0xFFu) - 128;
        argb[i] = 0xFF000000u
                | ((uint32_t)nv2a_clamp255((298 * c + 409 * cv + 128) >> 8) << 16)
                | ((uint32_t)nv2a_clamp255((298 * c - 100 * cu - 208 * cv + 128) >> 8) << 8)
                |  (uint32_t)nv2a_clamp255((298 * c + 516 * cu + 128) >> 8);
    }
}

#define NV2A_ZMAX_F16 511.9375f
#define NV2A_ZMAX_F24 1.0e30f

static inline float nv2a_f24_to_float(uint32_t f24)
{
    union { uint32_t u; float f; } c;
    f24 &= 0xFFFFFFu;
    if (!f24)
        return 0.0f;
    c.u = f24 << 7;
    return c.f;
}

static inline float nv2a_f16_to_float(uint32_t f16)
{
    union { uint32_t u; float f; } c;
    f16 &= 0xFFFFu;
    if (!f16)
        return 0.0f;
    c.u = (f16 << 11) + 0x3C000000u;
    return c.f;
}

/* nv2a_zmax and nv2a_zclear_depth with SET_CONTROL0's Z_FORMAT. */
static inline float nv2a_zmax_c0(uint32_t surface_format, uint32_t control0)
{
    if (!(control0 & NV2A_CONTROL0_Z_FLOAT))
        return nv2a_zmax(surface_format);
    return ((surface_format >> 4) & 0xF) == 1 ? NV2A_ZMAX_F16 : NV2A_ZMAX_F24;
}

/* A depth in [0, 1] as a 24-bit word. In float, as ever, but for the far
 * plane: 16777215.0f + 0.5f is 2^24, which was stored as depth 0
 * (hw_goldens wbuf_* on cpu). */
static inline uint32_t nv2a_depth_d24(float f)
{
    const uint32_t v = (uint32_t)(f * 16777215.0f + 0.5f);
    return v > 0xFFFFFFu ? 0xFFFFFFu : v;
}

static inline float nv2a_zclear_depth_c0(uint32_t surface_format, uint32_t control0,
                                         uint32_t zclear)
{
    if (!(control0 & NV2A_CONTROL0_Z_FLOAT))
        return nv2a_zclear_depth(surface_format, zclear);
    return ((surface_format >> 4) & 0xF) == 1
         ? nv2a_f16_to_float(zclear & 0xFFFFu) / NV2A_ZMAX_F16
         : nv2a_f24_to_float(zclear >> 8) / NV2A_ZMAX_F24;
}

/* The zeta surface in guest memory (branch surfsync). The renderers keep
 * depth as z / zmax in [0,1] and stencil as a byte; the title's memory holds
 * Z16 or Z24S8 words (depth in bits 31:8, stencil 7:0), fixed point or, under
 * CONTROL0's Z_FORMAT, e4m12 / e8m16, in rows at the zeta pitch
 * (SET_SURFACE_PITCH bits 31:16) or, on a swizzled surface (format type 2), in
 * Morton order over the format's log2 width and height. nv2a_zeta_bytes is
 * the bytes a w x h surface covers (0 when it cannot be laid out);
 * nv2a_zeta_decode reads them into z / s (w x h, rows of w; s may be NULL),
 * nv2a_zeta_encode writes them (the CPU rasteriser's old zeta_write_back,
 * moved here so the GPU renderers' write-back is the same). Pixels outside a
 * swizzled surface's power-of-two extent decode as the far plane, stencil 0. */
uint32_t nv2a_zeta_bytes(uint32_t format, uint32_t pitch, uint32_t w, uint32_t h);
void nv2a_zeta_decode(const uint8_t *mem, uint32_t format, uint32_t control0, uint32_t pitch,
                      uint32_t w, uint32_t h, float *z, uint8_t *s);
void nv2a_zeta_encode(uint8_t *mem, uint32_t format, uint32_t control0, uint32_t pitch,
                      uint32_t w, uint32_t h, const float *z, const uint8_t *s);
/* Whether a zeta surface's n bytes are all zero: memory no one has written
 * (a fresh allocation), which a new depth buffer does not take as its
 * depths (nv2a_zeta_seed_wanted) [guess]. */
int nv2a_zeta_blank(const uint8_t *mem, uint32_t n);

/* Whether a depth buffer kept as (format, control0, pitch) is another one to
 * the title now: Z16 against Z24S8, float against fixed depths, or, linear,
 * the pitch. The rest of SET_SURFACE_FORMAT is the colour's. Ask it only of a
 * clear or a draw that uses depth or stencil: without, the zeta field follows
 * the colour format. Said, the first few times. RECOMP_DEBUG=zeta_relayout=0:
 * never, the buffer keeps the layout it was made with, as before 2026-12-23. */
int nv2a_zeta_relayout(uint32_t zeta, uint32_t format, uint32_t control0, uint32_t pitch,
                       uint32_t format_now, uint32_t control0_now, uint32_t pitch_now);

/* Whether a CLEAR_SURFACE (param) clears all a zeta of SET_SURFACE_FORMAT
 * `format` holds: depth and stencil, or Z16's depth, which has no stencil. */
static inline int nv2a_zclear_whole(uint32_t format, uint32_t param)
{
    return (param & 3u) == 3u || ((param & 1u) && ((format >> 4) & 0xFu) == 1u);
}

/* RECOMP_DEBUG=wbuf_earlyz=1 (branch surfsync; maxiumpro ac7a552's idea,
 * MIT): the W-buffer with early-Z kept on, Vulkan and native. Today a
 * W-buffered draw writes gl_FragDepth = w / clip_max per pixel (a rasteriser
 * interpolates only a + b / w exactly in screen space), which turns the
 * host's early-Z and HiZ off. In this mode a depth buffer stores
 *     E(f) = B / (f * cm) - B / cm,  f = w / cm, cm = SET_CLIP_MAX,
 * B = NV2A_WBUF_B: the vertex stage writes z = B - B * w / cm with w kept
 * (z / w is E, exact per pixel) and the fragment shader no depth. E falls as
 * w grows, so every depth test on such a buffer is reversed
 * (nv2a_cmp_reverse), its clears store E of the clear depth, its seeds and
 * write-backs convert (nv2a_wbuf_e / nv2a_wbuf_f). A batch with polygon
 * offset writes E of its offset w per pixel (the old cost). A buffer takes
 * the mode at a depth clear while the batches are W; a plain-z depth batch
 * on one turns the mode off for good from the next clear
 * (nv2a_wbuf_earlyz_latch, a log line), and a buffer in the mode is not
 * sampled on the card (its bytes are written back and decoded instead).
 * Off by default: on only if the hardware goldens are pixel-identical. */
#define NV2A_WBUF_B 0.0009765625f
int  nv2a_wbuf_earlyz_on(void);        /* asked for and not latched off */
int  nv2a_wbuf_earlyz_asked(void);     /* asked for (latched off or not) */
void nv2a_wbuf_earlyz_latch(const char *why);
/* Tests: 0 off, 1 on, -1 back to RECOMP_DEBUG; the latch cleared. */
void nv2a_wbuf_earlyz_test_set(int on);

static inline float nv2a_wbuf_e(float f, float cm)
{
    float e;
    if (!(f > 0.0f))
        return 1.0f;
    e = NV2A_WBUF_B / (f * cm) - NV2A_WBUF_B / cm;
    return e < 0.0f ? 0.0f : e > 1.0f ? 1.0f : e;
}

static inline float nv2a_wbuf_f(float e, float cm)
{
    float f;
    if (!(e > 0.0f))
        return 1.0f;
    f = NV2A_WBUF_B / (cm * e + NV2A_WBUF_B);
    return f > 1.0f ? 1.0f : f;
}

/* A depth compare (nv2a_cmp_from_gl: 0 NEVER .. 7 ALWAYS) on a buffer that
 * stores E: LESS <-> GREATER, LEQUAL <-> GEQUAL. */
static inline uint32_t nv2a_cmp_reverse(uint32_t f)
{
    switch (f & 7u) {
    case 1u: return 4u;
    case 4u: return 1u;
    case 3u: return 6u;
    case 6u: return 3u;
    default: return f & 7u;
    }
}

/* DOT_ZW (texture-shader mode 10, D3D's texm3x2depth): the pixel's depth is
 * z / w, z the dot of the stage before (DOTPRODUCT), w this stage's, in the
 * zeta surface's own units (not 0..1), clamped to 0..zmax and, on a
 * fixed-point zeta, with the fraction dropped [documented, from readbacks on
 * the console: nxdk_pgraph_tests pixel_shader_tests.cpp DotZW_Z16/Z24: 0.25/1,
 * 0.5/1 and 1/4 store 0, 1/1 and 1.5/1 store 1, 255/1 0xFF, 65535/1 and more
 * 0xFFFF on Z16; DotZW_Z16F/Z24F: the quotient's own float, 1/1 e4m12 0x7000,
 * 0.25 0x5000, 4096/1 and more 0xFFFF; no golden image]. w = 0 reads the far
 * plane [guess: D3D's texm3x2depth gives 1.0 there]; a negative or NaN
 * quotient the near one [guess]. Returns depth / zmax, the depth buffers'
 * form here (nv2a_zmax_c0); `fixed` is !Z_FLOAT. */
static inline float nv2a_dotzw_depth(float z, float w, float zmax, int fixed)
{
    float d;
    if (w == 0.0f)
        return 1.0f;
    d = z / w;
    if (!(d > 0.0f))
        return 0.0f;
    if (d >= zmax)
        return 1.0f;
    if (fixed)
        d = floorf(d);
    return d / zmax;
}

/* Polygon stipple (nv2a_pb_vsh.stipple): whether the pattern keeps the
 * fragment at surface pixel (x, y). Row y uses word 31 - (y mod 32); in the
 * row, the word's bytes in memory order cover 8 pixels each, most
 * significant bit first [verified: nxdk_pgraph_tests Stipple_tests goldens
 * Border_On, Asymmetric_On, Checkered_On, Alternating_On: of 5 bit/byte
 * orders, flipped or not, at every 32 x 32 offset, the one mapping that
 * matches all four. 480 lines being 15 x 32, whether the flip counts from
 * the surface's bottom is not seen]. */
static inline int nv2a_stipple_pass(const uint32_t pat[32], uint32_t x, uint32_t y)
{
    uint32_t w = pat[31u - (y & 31u)];
    x &= 31u;
    return (int)((w >> ((x & ~7u) | (7u - (x & 7u)))) & 1u);
}

/* SET_LOGIC_OP's 16 operations on a source and destination word, bit by
 * bit (op: the GL code's low nibble, 0 CLEAR .. 15 SET, GL's and VkLogicOp's
 * order). The Logic_op hardware goldens give every one on A8R8G8B8 with
 * src F0CCAA over 000000, FFFFFF, 3C0F55, 9933CC and 202020. */
static inline uint32_t nv2a_logic_op(uint32_t op, uint32_t s, uint32_t d)
{
    switch (op & 0xFu) {
    case 0x0: return 0;
    case 0x1: return s & d;
    case 0x2: return s & ~d;
    case 0x3: return s;
    case 0x4: return ~s & d;
    case 0x5: return d;
    case 0x6: return s ^ d;
    case 0x7: return s | d;
    case 0x8: return ~(s | d);
    case 0x9: return ~(s ^ d);
    case 0xA: return ~d;
    case 0xB: return s | ~d;
    case 0xC: return ~s;
    case 0xD: return ~s | d;
    case 0xE: return ~(s & d);
    default:  return 0xFFFFFFFFu;
    }
}

/* Word 0 of a GPU backend's pipeline key's blend state: bit 0 blending on,
 * bit 1 a logic op on (which replaces blending, so bit 0 is then clear),
 * bits 4-7 the op. One word, so a pipeline cache on disk keeps its layout. */
static inline uint32_t nv2a_blend_key0(uint32_t blend_enable, uint32_t logic_enable,
                                       uint32_t logic_op)
{
    if (logic_enable)
        return 2u | (logic_op & 0xFu) << 4;
    return blend_enable ? 1u : 0u;
}

/* Blend factors (SET_BLEND_FUNC_SFACTOR / DFACTOR take GL's codes). */
enum nv2a_blend {
    NV2A_BF_ZERO = 0, NV2A_BF_ONE,
    NV2A_BF_SRC_COLOR, NV2A_BF_INV_SRC_COLOR,
    NV2A_BF_SRC_ALPHA, NV2A_BF_INV_SRC_ALPHA,
    NV2A_BF_DST_ALPHA, NV2A_BF_INV_DST_ALPHA,
    NV2A_BF_DST_COLOR, NV2A_BF_INV_DST_COLOR,
    NV2A_BF_SRC_ALPHA_SAT,
    NV2A_BF_CONST_COLOR, NV2A_BF_INV_CONST_COLOR,
    NV2A_BF_CONST_ALPHA, NV2A_BF_INV_CONST_ALPHA,
    NV2A_BF_UNKNOWN
};

static inline uint32_t nv2a_blend_from_gl(uint32_t gl)
{
    switch (gl) {
    case 0x0000: return NV2A_BF_ZERO;
    case 0x0001: return NV2A_BF_ONE;
    case 0x0300: return NV2A_BF_SRC_COLOR;
    case 0x0301: return NV2A_BF_INV_SRC_COLOR;
    case 0x0302: return NV2A_BF_SRC_ALPHA;
    case 0x0303: return NV2A_BF_INV_SRC_ALPHA;
    case 0x0304: return NV2A_BF_DST_ALPHA;
    case 0x0305: return NV2A_BF_INV_DST_ALPHA;
    case 0x0306: return NV2A_BF_DST_COLOR;
    case 0x0307: return NV2A_BF_INV_DST_COLOR;
    case 0x0308: return NV2A_BF_SRC_ALPHA_SAT;
    case 0x8001: return NV2A_BF_CONST_COLOR;
    case 0x8002: return NV2A_BF_INV_CONST_COLOR;
    case 0x8003: return NV2A_BF_CONST_ALPHA;
    case 0x8004: return NV2A_BF_INV_CONST_ALPHA;
    default:     return NV2A_BF_UNKNOWN;
    }
}

/* A GL blend factor as the blender sees it on a surface of SET_SURFACE_FORMAT
 * colour format `surface_format`: a surface with no alpha of its own --
 * X1R5G5B5 (Z, O), R5G6B5, X8R8G8B8 (Z, O), B8, G8B8 -- reads a
 * destination alpha of 1, whatever its top byte holds, so DST_ALPHA is ONE
 * and ONE_MINUS_DST_ALPHA is ZERO there; X1A7R8G8B8 and A8R8G8B8 read the
 * alpha drawn (nxdk_pgraph_tests Blend_surface DstAlpha_* / 1-DstAlpha_*,
 * #395 [verified: the goldens: the X and R5G6B5 swatches all white under
 * DstAlpha, the X1A7 ones scale with the background's alpha]). The GPU
 * targets are BGRA8 whatever the format, and blended against the image's
 * own alpha before. */
static inline uint32_t nv2a_blend_gl_for_surface(uint32_t gl, uint32_t surface_format)
{
    switch (surface_format & 0xFu) {
    case 0x6: case 0x7: case 0x8:
        return gl;
    default:
        return gl == 0x0304u ? 0x0001u : gl == 0x0305u ? 0x0000u : gl;
    }
}

/* The factor the GPU backends blend with for equation eq: ONE for the
 * signed equations (0xF005 / 0xF006), which ignore the factors (as
 * nv2a_pb_exec.c blend_eq); there the source is added or subtracted as an
 * unsigned byte, right for source bytes below 0x80 only: a UNORM blender
 * has no signed source [guess: no extension for it on Vulkan]. */
static inline uint32_t nv2a_blend_gl_for_draw(uint32_t gl, uint32_t surface_format, uint32_t eq)
{
    if (eq == 0xF005u || eq == 0xF006u)
        return 0x0001u;
    return nv2a_blend_gl_for_surface(gl, surface_format);
}

/* The factor as used on the alpha channel: a _COLOR factor reads alpha. */
static inline uint32_t nv2a_blend_for_alpha(uint32_t bf)
{
    switch (bf) {
    case NV2A_BF_SRC_COLOR:     return NV2A_BF_SRC_ALPHA;
    case NV2A_BF_INV_SRC_COLOR: return NV2A_BF_INV_SRC_ALPHA;
    case NV2A_BF_DST_COLOR:     return NV2A_BF_DST_ALPHA;
    case NV2A_BF_INV_DST_COLOR: return NV2A_BF_INV_DST_ALPHA;
    default:                    return bf;
    }
}

/* A factor for the channel at bit `sh` of the ARGB words, 0..255, as the CPU
 * blender computes it. ponytail: SRC_ALPHA_SAT and unknown codes read as
 * INV_DST_COLOR here, as the CPU path always has. */
static inline uint32_t nv2a_blend_factor_u8(uint32_t bf, uint32_t src,
                                            uint32_t dst, uint32_t constant,
                                            uint32_t sh)
{
    switch (bf) {
    case NV2A_BF_ZERO:            return 0;
    case NV2A_BF_ONE:             return 255;
    case NV2A_BF_SRC_COLOR:       return (src >> sh) & 0xFF;
    case NV2A_BF_INV_SRC_COLOR:   return 255 - ((src >> sh) & 0xFF);
    case NV2A_BF_SRC_ALPHA:       return src >> 24;
    case NV2A_BF_INV_SRC_ALPHA:   return 255 - (src >> 24);
    case NV2A_BF_DST_ALPHA:       return dst >> 24;
    case NV2A_BF_INV_DST_ALPHA:   return 255 - (dst >> 24);
    case NV2A_BF_DST_COLOR:       return (dst >> sh) & 0xFF;
    case NV2A_BF_CONST_COLOR:     return (constant >> sh) & 0xFF;
    case NV2A_BF_INV_CONST_COLOR: return 255 - ((constant >> sh) & 0xFF);
    case NV2A_BF_CONST_ALPHA:     return constant >> 24;
    case NV2A_BF_INV_CONST_ALPHA: return 255 - (constant >> 24);
    case NV2A_BF_SRC_ALPHA_SAT: {         /* min(As, 1 - Ad); 1 for alpha */
        uint32_t sa = src >> 24, ida = 255 - (dst >> 24);
        return sh == 24 ? 255 : (sa < ida ? sa : ida);
    }
    default:                      return 255 - ((dst >> sh) & 0xFF);
    }
}

/* The constant blend factor an API with one RGBA constant needs, from
 * SET_BLEND_COLOR (ARGB) and the two factors: with only _ALPHA constants the
 * alpha is replicated into all four, a mix of _COLOR and _ALPHA keeps the
 * colour (*mixed set, for the caller to report). With no constant factor in
 * use, (1,1,1,1) and 0 is returned. */
int nv2a_blend_constant(int enable, uint32_t sfactor, uint32_t dfactor,
                        uint32_t color, float bf[4], int *mixed);

/* ------------------------------------------------------------------------ */
/* Fog                                                                       */
/* ------------------------------------------------------------------------ */

/* SET_FOG_MODE, decoded: func 0 linear, 1 exp, 2 exp2; abs_ for the _ABS
 * forms; edge_one when an infinite or NaN fog distance gives 1 (LINEAR,
 * LINEAR_ABS, EXP) rather than 0. Returns 0 for a mode that is not set. */
static inline int nv2a_fog_mode(uint32_t mode, uint32_t *func, uint32_t *abs_,
                                uint32_t *edge_one)
{
    switch (mode) {
    case 0x2601: *func = 0; *abs_ = 0; *edge_one = 1; return 1;  /* LINEAR */
    case 0x0804: *func = 0; *abs_ = 1; *edge_one = 1; return 1;  /* LINEAR_ABS */
    case 0x0800: *func = 1; *abs_ = 0; *edge_one = 1; return 1;  /* EXP */
    case 0x0802: *func = 1; *abs_ = 1; *edge_one = 0; return 1;  /* EXP_ABS */
    case 0x0801: *func = 2; *abs_ = 0; *edge_one = 0; return 1;  /* EXP2 */
    case 0x0803: *func = 2; *abs_ = 1; *edge_one = 0; return 1;  /* EXP2_ABS */
    default:     *func = 0; *abs_ = 0; *edge_one = 0; return 0;
    }
}

/* The fog factor for fog distance d, with SET_FOG_PARAMS p0, p1; 1 when
 * fog is off or the mode is not set. The hardware evaluates it per pixel,
 * on the distance interpolated across the primitive (see the CPU
 * rasteriser and the GLSL fragment shaders).
 *
 * LINEAR: p0 + d p1 - 1, LINEAR_ABS the same of |d| [verified: hw_goldens
 * Fog/AFF-linear_abs-planar.png equals the LINEAR one pixel for pixel; with
 * abs(factor) the factor past the fog end, below 0, came back up].
 *
 * The EXP forms take the bias inside the exponent: with x = p0 - 1.5 +
 * d p1, EXP is 2^(16 x), EXP_ABS 2^(-16 |x|), EXP2 and EXP2_ABS 2^(-32 x^2)
 * [verified: hw_goldens Fog_param: FogZeroBias-exp* sweep p0 at p1 0 (EXP2
 * peaks at p0 1.5 and falls off on both sides, EXP_ABS too, EXP stays 1
 * past it); FogParam+-1.00-exp_abs are mirror images (|x|, not |d|)].
 * xemu's p0 + 2^(16 d p1) - 1.5 and its abs(factor) agree with these only
 * at D3D's p0 = 1.5 with d p1 <= 0; Fog_gen's spec_alpha scenes (p0 0.5,
 * p1 > 0) are fog colour for EXP on the hardware, as here. EXP2_ABS = EXP2
 * is all the goldens can tell (x squared). */
/* A vertex's fog distance as the interpolators take it: a finite one past
 * +-2^100 held there, so interpolating it cannot overflow to infinity
 * between the vertices (the hardware draws a quad at oFog FLT_MAX in one
 * colour, hw_goldens FogExc Max / -Max; xemu clamps the factor to
 * +-FLT_MAX for the same reason). Infinities and NaN go through. */
static inline float nv2a_fog_dist_clamp(float d)
{
    const float big = 1.2676506e30f;                 /* 2^100 */
    if (d > big && !isinf(d))
        return big;
    if (d < -big && !isinf(d))
        return -big;
    return d;
}

/* The fog distance at barycentric weights pa, pb, pc of the vertices' a,
 * b, c: a vertex of weight 0 adds nothing, so an infinite distance stays
 * infinite up to the edge instead of 0 * inf making NaN there. */
static inline float nv2a_fog_interp(float pa, float a, float pb, float b, float pc, float c)
{
    float d = 0.0f;
    if (pa != 0.0f) d += pa * a;
    if (pb != 0.0f) d += pb * b;
    if (pc != 0.0f) d += pc * c;
    return d;
}

static inline float nv2a_fog_factor(int enable, uint32_t mode, float p0,
                                    float p1, float d)
{
    uint32_t func, abs_, edge_one;
    int known;
    float f;

    if (!enable)
        return 1.0f;
    known = nv2a_fog_mode(mode, &func, &abs_, &edge_one);
    /* An infinite distance gives the mode's edge value, except that the
     * EXP forms take it times a zero multiplier as 0 [verified: hw_goldens
     * INF-FogExc-exp*: the p1 0 quads show 2^(16 (p0 - 1.5)) and the like;
     * LINEAR keeps the edge value there]. */
    if (isinf(d)) {
        if (func != 0 && p1 == 0.0f && known)
            d = 0.0f;
        else
            return edge_one ? 1.0f : 0.0f;
    }
    if (!known)
        return 1.0f;
    if (func == 0) {
        if (abs_)
            d = fabsf(d);
        f = p0 + d * p1 - 1.0f;
    } else {
        float x = p0 - 1.5f + d * p1;
        if (func == 2)
            f = exp2f(-32.0f * x * x);
        else
            f = exp2f(abs_ ? -16.0f * fabsf(x) : 16.0f * x);
    }
    if (isnan(f))
        return edge_one ? 1.0f : 0.0f;
    return f;
}

/* ------------------------------------------------------------------------ */
/* Shader constants                                                          */
/* ------------------------------------------------------------------------ */

static inline void nv2a_argb_to_float4(uint32_t c, float o[4])
{
    o[0] = (float)((c >> 16) & 0xFF) / 255.0f;
    o[1] = (float)((c >> 8) & 0xFF) / 255.0f;
    o[2] = (float)(c & 0xFF) / 255.0f;
    o[3] = (float)(c >> 24) / 255.0f;
}

/* The combiner pixel shader's constants. This layout is the shader ABI any
 * emitter (HLSL now, MSL later) must honour: the same layout as
 * NV2APSConstants in d3d8_combiners.h, which nv2a_pb_d3d11.c checks field by
 * field with _Static_assert, and the cbuffer PS_CB_DECL declares there. */
struct nv2a_ps_consts {
    float    c0[8][4], c1[8][4], fc0[4], fc1[4], fog_color[4];
    float    alpha_ref;
    uint32_t alpha_func;        /* enum nv2a_cmp + 1: 1 NEVER .. 8 ALWAYS */
    uint32_t alpha_test_enable, fog_enable;
    uint32_t alpha_only[4];
    float    tex_scale[4][4];   /* xy: texcoord multiplier (1/size for linear) */
    uint32_t tex_mode[4];       /* stage texture-shader mode, 0 = none */
};

/* Fill pc from the combiner registers and the four stages. A stage that
 * samples a render target instead of guest memory has its linear scale set
 * by the caller (1/target size). */
void nv2a_ps_consts_fill(const struct nv2a_pb_vsh *v,
                         const struct nv2a_stage st[4],
                         struct nv2a_ps_consts *pc);

/* The vertex stage's viewport and fog constants: c = 2/w, -2/h, 1/zmax, 0,
 * -1, 1, 0, 0, fog params 0..2, 0; u = fog on, fog func, fog abs, fog
 * edge-one, specular on, light_ctl bit 17 (separate specular), 0, 0. */
struct nv2a_vp_consts {
    float    c[12];
    uint32_t u[8];
    /* Points (xemu glsl/vsh.c, vsh-ff.c): pt.x the size in guest pixels
     * when no formula applies, pt.z the host render scale (the backend's:
     * 1 from the fill); pt_ctl.x 0 that size, 1 the program's oPts.x,
     * 2 SET_POINT_PARAMS' formula on oPts.x as the eye distance (the
     * fixed-function program, NV2A_FFP_EYE_DIST); pp the eight params.
     * pt.y is not a point value: the carried oFog.x a vertex program
     * starts with (nv2a_pb_vsh.fog_carry), in a free slot of this block. */
    float    pt[4];
    uint32_t pt_ctl[4];
    float    pp[8];
};

void nv2a_vp_consts_fill(const struct nv2a_pb_vsh *v, uint32_t surface_format,
                         uint32_t w, uint32_t h, struct nv2a_vp_consts *o);

/* ------------------------------------------------------------------------ */
/* Visibility-test reports (GET_REPORT)                                      */
/* ------------------------------------------------------------------------ */

/* A report's 16 bytes at guest va: timestamp (two words), count, status.
 * The count is stored before the status, with a fence between, so a title
 * polling the status from another core never reads a stale count. */
void nv2a_report_write(uint8_t *mem, uint32_t va, uint32_t count);

/* Mark a report pending: status 0xFFFFFFFF, which GetVisibilityTestResult
 * reads as D3DERR_TESTINCOMPLETE. */
void nv2a_report_set_pending(uint8_t *mem, uint32_t va);

/* API-independent bookkeeping for occlusion queries.
 *
 * Each stretch with SET_ZPASS_PIXEL_COUNT_ENABLE on is one query (begun at
 * enable, or at a clear while enabled; ended at disable or the report), and
 * a report sums the stretches since the last clear. Reports go on a pending
 * list and are polled; one still pending after NV2A_OCC_LATE_US, or with
 * more than NV2A_OCC_SEG stretches, completes as visible (NV2A_OCC_VISIBLE).
 * A GET_REPORT naming a va that still has one pending supersedes it: the old
 * queries go back unread, and nothing is written for the old test. The
 * backend supplies the queries through nv2a_occ_ops; handles are opaque. */
#define NV2A_OCC_SEG      8         /* stretches per report */
#define NV2A_OCC_PENDING  128
#define NV2A_OCC_VISIBLE  0x10000u
#define NV2A_OCC_LATE_US  250000u

struct nv2a_occ_ops {
    void *(*get)(void *ctx);                        /* NULL if none */
    void  (*put)(void *ctx, void *q);               /* back to the pool */
    void  (*begin)(void *ctx, void *q);
    void  (*end)(void *ctx, void *q);
    /* 1 and *count when q's result is in; flush: may push the GPU. */
    int   (*result)(void *ctx, void *q, int flush, uint64_t *count);
    uint64_t (*now_us)(void *ctx);
    void *ctx;
};

struct nv2a_occ_report {
    uint32_t va;
    int      n, overflow;
    uint64_t t0;
    void    *q[NV2A_OCC_SEG];
};

struct nv2a_occ {
    const struct nv2a_occ_ops *ops;
    uint8_t *mem;                       /* guest memory base */
    void    *seg[NV2A_OCC_SEG];         /* since the last clear */
    int      nseg, open, en, ovf;
    struct nv2a_occ_report pend[NV2A_OCC_PENDING];
    int      npend;
    /* For the flip log: reports, completed visible (count != 0, fallbacks
     * included), late fallbacks, superseded, and microseconds waited in
     * sync mode. */
    uint64_t reports, vis, late, super, sync_us;
    /* Render scale of the targets counted (0 or 1 = guest size): a count
     * is samples, N*N of them per guest pixel, so it is divided back. */
    unsigned scale;
    unsigned scale_x2;          /* in halves when set (nv2a_occ_set_scale_x2), else `scale` */
    double   area;              /* host samples per guest pixel when not 0: an exact size's */
};

void nv2a_occ_init(struct nv2a_occ *o, const struct nv2a_occ_ops *ops,
                   uint8_t *mem);
void nv2a_occ_zpass(struct nv2a_occ *o, int enable);
void nv2a_occ_zpass_clear(struct nv2a_occ *o);
/* GET_REPORT at va; sync waits (up to NV2A_OCC_LATE_US) for the result. */
void nv2a_occ_report(struct nv2a_occ *o, uint32_t va, int sync);
void nv2a_occ_poll(struct nv2a_occ *o, int flush);
/* nv2a_occ_init takes the scale from nv2a_host_opts(); this overrides it. */
void nv2a_occ_set_scale(struct nv2a_occ *o, unsigned scale);
/* A summed sample count at `scale` as the guest-size count: / scale^2,
 * rounded, a non-zero count staying >= 1 (visible never turns hidden),
 * saturated to 32 bits. */
uint32_t nv2a_occ_scale_count(uint64_t samples, unsigned scale);

/* ---- Host options: enhancements the backends and the presenter honour ----
 *
 * Filled once by the opt-in enhancements layer (src/enhance, xbox_enhance_init)
 * before the guest starts, read-only afterwards. All zero is stock: guest-size
 * targets, nearest letterbox, windowed. Without the layer nothing sets them. */
enum nv2a_present_filter {
    NV2A_PRESENT_NEAREST = 0,   /* stock: letterbox, nearest */
    NV2A_PRESENT_LINEAR,        /* letterbox, bilinear */
    NV2A_PRESENT_INTEGER        /* largest whole multiple that fits, centred */
};

/* The shape the window gives a frame. FRAME (stock) keeps the frame's own
 * pixel aspect (640x480 shows 4:3). 16_9 shows any frame 16:9: a title in
 * its widescreen mode draws 16:9 anamorphic into a 4:3-sized buffer (the
 * console's TV stretched it), so its pixels are wider than tall. */
enum nv2a_present_aspect {
    NV2A_ASPECT_FRAME = 0,      /* stock: the frame's width:height */
    NV2A_ASPECT_4_3,
    NV2A_ASPECT_16_9,
    NV2A_ASPECT_16_10           /* a title's 16:9 mode set up for a 16:10 picture (BO-271) */
};

struct nv2a_host_opts {
    unsigned render_scale;      /* 0 or 1 = guest size; 2..4 */
    int      present_filter;    /* enum nv2a_present_filter */
    int      fullscreen;        /* borderless desktop fullscreen at start */
    int      present_aspect;    /* enum nv2a_present_aspect */
    /* render.shader_cache: the pipeline cache's directory (nv2a_pcache_dir),
     * "none" for no disk cache; NULL is the per-user default. */
    const char *shader_cache;
    /* Last, so positional initialisers keep their meaning. 1: render.scale
     * is 1.5 (render_scale is 1 then), for a backend that sizes in halves
     * (Vulkan). */
    unsigned render_scale_half;
    /* render.scale as a size ("1080p", "1920x1080", "screen"), for a backend
     * that sizes by nv2a_host_size_x2 (Vulkan); render_scale is then the
     * whole step for the others. render_h lines, render_w 0: the width the
     * picture's shape gives. render_screen: the display's size. */
    unsigned render_w, render_h;
    int      render_screen;
};

/* render.scale's text as a size: 1 and the fields above set, 0 when it is
 * none (a factor, or not understood). */
int nv2a_host_parse_size(const char *s, struct nv2a_host_opts *o);
/* The size the title draws its picture at on the console, which an exact
 * size is a multiple of (640x480 until told), and the display's, for
 * "screen". Taken into account until the first render target is made. */
void nv2a_host_base_size(unsigned w, unsigned h);
/* A title's own answer wins over the fixed size: asked by the settings rows
 * each time, and once by the renderer, at its first target. */
void nv2a_host_base_size_fn(void (*fn)(int *w, int *h));
void nv2a_host_base(unsigned *w, unsigned *h);
/* The part of that frame the title draws in, for one that keeps to the TV's
 * safe area and is shown with present.crop = "clip": the frame is made larger
 * so that this part has the size asked for. The overscan crop is allowed for
 * without it. Asked once, with the base size. */
void nv2a_host_shown_size_fn(void (*fn)(int *w, int *h));
void nv2a_host_screen_size(unsigned w, unsigned h);
/* Host pixels per guest pixel across and down, not whole at an exact size.
 * They differ for a widescreen picture in a 640x480 frame: 1920x1080 is
 * 3 across and 2.25 down. A square surface (a cube's face, a shadow map) is
 * no picture and stays square: nv2a_host_size_x2 gives it the scale down
 * both ways. */
void nv2a_host_scale_xy(double *x, double *y);
/* Where guest edge a of a surface b across falls in its f host pixels: the
 * first pixel whose centre is at or past it, as the card draws a shape that
 * ends there. The scissor, the clears and the present's crop all use it: each
 * rounded its own way, a frame showed a line at its edge that nothing drew
 * (1280 at 1422: 1216 is 1350.9). Whole and half steps are as rounded down. */
static inline uint32_t nv2a_host_edge(uint32_t a, uint32_t f, uint32_t b)
{
    return (uint32_t)((2u * (uint64_t)a * f + b - 1u) / (2u * (uint64_t)b));
}
/* The picture size `scale_text` (render.scale's text) gives at an enum
 * nv2a_present_aspect, -1 this session's, for a menu: 0 when it is not a size. */
int nv2a_host_size_of(const char *scale_text, int aspect, unsigned *w, unsigned *h);

/* RECOMP_GFX_ANISO: the anisotropic filtering level asked for in place of the
 * title's, 2, 4, 8 or 16; 1 (off, the default): none asked for, the title's
 * own stands (nv2a_stage_aniso). Only a mipmapped sampler with a linear
 * minification filter gets it, never a point-filtered one or a render-target
 * read (the backends' sampler()), and the sampler caches key on the level, so
 * a change while running reaches the next draw. */
int  nv2a_host_aniso(void);
void nv2a_host_set_aniso(int level);

/* The anisotropy a stage is sampled with, 1 for none: RECOMP_GFX_ANISO's when
 * it asks for one and the stage is `eligible` (mipmapped, minified linearly),
 * else the title's own (SET_TEXTURE_CONTROL0's MAX_ANISOTROPY), which the
 * console applies whatever the filter, with one level or many [verified:
 * hw_goldens aniso_Anisotropy-2/4/8, a point-sampled one-level floor].
 * RECOMP_GFX_ANISO=none: neither. */
uint32_t nv2a_stage_aniso(const struct nv2a_stage *t, int eligible);

/* The console cuts a tent filter's weights to 1/256ths, floor(256 f) / 256
 * [verified: hw_goldens csc_YUY2_FilterPreConvert, a ramp of 146 pixels; the
 * filtered value itself is rounded to nearest]. The 1/64 keeps a coordinate
 * that is a texel centre but for its rounding on it. */
static inline float nv2a_tent_weight(float f)
{
    return floorf(f * 256.0f + 1.0f / 64.0f) * (1.0f / 256.0f);
}

/* The same for a host sampler, which rounds to the nearest 1/256th: how far
 * to move a normalised coordinate of a texture `size` texels wide, just under
 * half a step down (exact texel centres and midpoints stay). Only for a stage
 * linear both ways (nv2a_stage_tent): a point sample must not move. A
 * smaller mip level gets less of it (`size` is level 0's), so its weights
 * stay nearer the host's rounding. */
static inline float nv2a_tent_shift(uint32_t size)
{
    return size ? -0.48f / 256.0f / (float)size : 0.0f;
}
int nv2a_stage_tent(const struct nv2a_stage *t);

/* A W-buffered triangle's polygon offset slope, |dw| from one pixel to the
 * next along the steeper axis, for SET_POLYGON_OFFSET_SCALE_FACTOR to
 * multiply. w is not linear on the screen, so the slope depends on where it is
 * taken; the console takes it once a triangle, in the first 4x4 block it
 * covers inside the clip (the top one, then the leftmost), between its last
 * two rows (columns), or its first two rows where the block's left half is
 * outside [measured: nxdk_pgraph_tests_golden_results W_buffering
 * WBuf24D_{FloorQuad,RoofQuad,TriH}_V1_ZB{0,1}_ZS1, to 2 units in 113383.
 * Some vertex orders take it further along: WallQuad's second triangle and
 * TriV are 9-10% off, not modelled]. x, y are screen pixels and w the
 * perspective w of its corners (w may be negative: x w, y w, w is the
 * homogeneous corner); clip (x0, y0, x1, y1), end exclusive. 0 when nothing is
 * covered. */
float nv2a_wbuf_slope(const float x[3], const float y[3], const float w[3],
                      const uint32_t clip[4]);

/* RECOMP_GFX_LOD_BIAS: an extra mip LOD bias for mipmapped textures, added
 * to the title's own (the per-draw texture-bias constant both backends hand
 * the pixel shader), so a supersampled frame (render scale > 1) gets the
 * sharper mip level its pixel density can show. 0 is today's picture.
 * Mode 0 off, 1 auto (-log2(render scale) / 2), 2 an explicit value.
 * nv2a_host_lod_bias() is the bias now, in mip levels (0 when off). */
enum { NV2A_LOD_OFF = 0, NV2A_LOD_AUTO = 1, NV2A_LOD_VALUE = 2 };
float nv2a_host_lod_bias(void);
void  nv2a_host_set_lod_bias(int mode, float value);

/* BO-110, HDR output. graphics.hdr (RECOMP_GFX_HDR) asks for it; it is
 * active only where the window's display can show more than its SDR white
 * (nv2a_host_hdr_display, set by the presenter) or RECOMP_DEBUG=hdr forces
 * it (headless tests). Levels in nits: peak (0: the display's), the scene's
 * paper white, the HUD's white (0: the paper white), the same defaults on
 * every platform (BO-244). On macOS the output is HDR10 too; its metadata
 * tells macOS the SDR white's nits so a code of N nits is N nits on the
 * panel (fb_present_metal.m hdr_meta). nv2a_host_hdr_display: what the
 * display shows at most and now, in SDR whites (macOS changes the latter
 * with the brightness slider: granted = the panel's peak / the SDR white,
 * potential = the panel's peak / 100); nv2a_host_hdr_display_peak: its
 * EDID's peak in nits (0: none). The default peak on macOS: potential x
 * 100 = the panel's peak, the EDID's only while no headroom is known. */
#define NV2A_HDR_PAPER_DEFAULT 200.0
int   nv2a_host_hdr(void);                 /* asked for (setting or debug) */
int   nv2a_host_hdr_active(void);          /* asked for and possible */
/* The renderer that draws has no HDR (the native one): nv2a_host_hdr_active
 * and nv2a_host_hdr_potential say no from here on, so the window stays SDR
 * and the settings do not offer it. The saved setting is kept. */
void  nv2a_host_hdr_unavailable(void);
void  nv2a_host_set_hdr(int on);
void  nv2a_host_set_hdr_levels(int which, float peak, float paper, float hud);
void  nv2a_host_hdr_levels(float *peak_nits, float *paper_nits, float *hud_nits);
void  nv2a_host_hdr_display(float potential, float now);   /* presenter: headroom, x SDR white */
void  nv2a_host_hdr_display_peak(float edid_nits);         /* presenter (macOS): 0 none */
/* The tone controls (Vulkan): shadows, a power on luminance below 0.18
 * (1 = the art); highlights, a gain on light past paper white before the
 * roll-off (1 = as stacked); srgb, decode with the piecewise sRGB curve
 * instead of gamma 2.2. which: 0 shadows, 1 highlights, 2 decode (v != 0: srgb). */
void  nv2a_host_set_hdr_tone(int which, float v);
void  nv2a_host_hdr_tone(float *shadows, float *highlights, int *srgb);
/* BO-195: the roll-off's softer top (0 = off) and the black level in nits. */
void  nv2a_host_hdr_shape(float *shoulder, float *black_nits);
float nv2a_host_hdr_potential(void);       /* 0: unknown (no window) */
float nv2a_host_hdr_granted(void);         /* BO-244: the headroom macOS grants (held), x SDR white */
/* The provider of the peak calibration patch (overlay): a texture handle
 * with a symbol at `symbol_nits` on a background at the display's maximum,
 * or NULL. Set by a presenter that can make one. */
void  nv2a_host_set_hdr_patch_fn(void *(*fn)(float symbol_nits));
void *nv2a_host_hdr_patch(float symbol_nits);
/* BO-227: the overlay notes where it drew the patch (window pixels); a
 * probe asks (1 when drawn since the last ask). */
void  nv2a_host_hdr_patch_at(float x0, float y0, float x1, float y1);
int   nv2a_host_hdr_patch_where(float *x0, float *y0, float *x1, float *y1);
/* For a presenter without a patch texture (Vulkan HDR10): the overlay asks
 * for a pattern in window pixels this frame; the presenter takes it after
 * drawing the overlay. kind 0: a disc at a nits on a background at b nits
 * (the peak patch); kind 1: the left half at a nits, the right half at b
 * (paper white beside the HUD's white). */
void  nv2a_host_hdr_pattern(int kind, float x0, float y0, float x1, float y1, float a, float b);
int   nv2a_host_hdr_pattern_take(int *kind, float r[4], float *a, float *b);

/* RECOMP_GFX_DITHER: 1 asks the Metal presenter for a +-0.5 LSB noise dither
 * in its scale to the window. Read on every present. */
int   nv2a_host_dither(void);
void  nv2a_host_set_dither(int on);

/* RECOMP_GFX_AA and RECOMP_GFX_SHARPEN: the window presenters' post passes
 * (src/video/fb_present_metal.m, fb_present_vulkan.c), read on every present
 * so a change while running shows at once. AA: 0 off, 1 FXAA, 2 SMAA.
 * Sharpen: CAS strength 0..1, 0 off. */
enum { NV2A_AA_OFF = 0, NV2A_AA_FXAA = 1, NV2A_AA_SMAA = 2 };
int   nv2a_host_post_aa(void);
void  nv2a_host_set_post_aa(int aa);
float nv2a_host_sharpen(void);
void  nv2a_host_set_sharpen(float strength);

void nv2a_host_opts_set(const struct nv2a_host_opts *o);
const struct nv2a_host_opts *nv2a_host_opts(void);
/* render_scale as a factor: 1 when unset. */
unsigned nv2a_host_render_scale(void);

/* The same in halves, for a backend that can draw at 1.5x: 2, 3 (1.5x), 4,
 * 6, 8. nv2a_host_size_x2 sizes a w x h guest surface at x2 halves (an odd
 * product rounds up: 3 guest pixels are 5 host pixels at 1.5x), going down a
 * half at a time while a side passes max_dim; it returns the halves used.
 * nv2a_occ_scale_count_x2 is nv2a_occ_scale_count for such a factor. */
unsigned nv2a_host_render_scale_x2(void);
unsigned nv2a_host_size_x2(uint32_t w, uint32_t h, unsigned x2, uint32_t max_dim,
                           uint32_t *hw, uint32_t *hh);
uint32_t nv2a_occ_scale_count_x2(uint64_t samples, unsigned x2);
struct nv2a_occ;
void nv2a_occ_set_scale_x2(struct nv2a_occ *o, unsigned x2);
/* Nearest-neighbour resample of 32-bit pixels, any two sizes (the integer
 * helpers above are the fast paths). */
void nv2a_resample_nearest32(const uint8_t *src, uint32_t src_pitch, uint32_t sw, uint32_t sh,
                             uint8_t *dst, uint32_t dst_pitch, uint32_t dw, uint32_t dh);

/* BO-178, reductions of a scaled render target. A title's post effect
 * (Burnout 3's bloom: 640x480 -> 320x240 -> 160x120) reads a whole target
 * into a smaller one with a few point or bilinear taps placed in the
 * title's texels: at 1x they cover the source, at a render scale they hit
 * a few host texels of each title texel and skip the rest, so the result
 * is coarser than 1x and flickers as the picture moves. A draw that reads
 * a scaled target (host size above guest size) into a target smaller than
 * it in guest pixels (not larger on either side, well smaller on one) reads
 * instead an area-averaged copy of it at its guest size: the 1x texels,
 * sampled at host-pixel positions. Same-size passes (a blur in place, a
 * self copy) and enlargements keep the host-size texture. At 1x nothing is
 * scaled and nothing changes.
 *
 * An anti-aliased source (src_format, its SET_SURFACE_FORMAT) counts at its
 * 1x size: the title's own resolve, 1280x480 into 640x480, is a same-size
 * pass. Taken as a reduction it cut the whole 3D scene back to the console's
 * size at every render scale (Test Drive: Eve of Destruction).
 *
 * And it takes a third off at least one side: a scene fitted to the frame
 * (Double-S.T.E.A.L. 2's 640x576 into 640x480) skips no texels, and as a
 * reduction it lost its resolution the same way. */
int nv2a_rt_reduce_draw(uint32_t src_format, uint32_t src_w, uint32_t src_h,
                        uint32_t src_hw, uint32_t src_hh, uint32_t dst_w, uint32_t dst_h);
/* RECOMP_DEBUG=rt_reduce=0 turns it off; rt_reduce_ab=n on for n flips,
 * off for n (one line on each change). `flips`: the backend's flip count. */
int nv2a_rt_reduce_on(uint32_t flips);

/* Host size of a guest w x h target at `scale`: w*N x h*N, N lowered for
 * this target until both fit max_dim. Returns the N used (>= 1). */
unsigned nv2a_host_size(uint32_t w, uint32_t h, unsigned scale, uint32_t max_dim,
                        uint32_t *hw, uint32_t *hh);

/* Where a src_w x src_h frame goes in a dst_w x dst_h output (device
 * pixels). NEAREST/LINEAR: the largest rectangle of the frame's aspect that
 * fits, centred. INTEGER: the largest whole multiple that fits, centred; if
 * 1x does not fit, the NEAREST/LINEAR fit. Returns 1 when the result is the
 * integer placement, 0 for a fit (the caller filters a downscaled fit
 * linearly). A zero size gives an empty rectangle. */
struct nv2a_rect { int32_t x, y, w, h; };
int nv2a_present_rect(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                      int filter, struct nv2a_rect *r);
/* RECOMP_PRESENT_OVERSCAN=crop|fill and RECOMP_PRESENT_FIT=fill16x10, changed
 * while running; any thread, taken at the next present. The overscan mode:
 * OFF the whole frame, CROP the 640x448 area a TV showed with the sides cut
 * alike, FILL that area at the frame's full width stretched to the height the
 * whole frame would have (about 7% taller, nothing cut at the sides). */
enum { NV2A_OVERSCAN_OFF = 0, NV2A_OVERSCAN_CROP = 1, NV2A_OVERSCAN_FILL = 2 };
void nv2a_present_set_overscan(int mode);
void nv2a_present_set_fit(int fill);
/* present.crop (RECOMP_PRESENT_CROP=clip): 1 shows only the part of each
 * frame the title drew in, which the backend gives at each present with
 * nv2a_present_set_drawn (x0, y0 to x1, y1 of a w x h frame, guest pixels;
 * nv2a_pb_present draw_x0..). It replaces the overscan crop for such a
 * frame: the title's own border is what a TV's overscan hid. A frame drawn
 * edge to edge shows whole, as with 0 (stock). */
void nv2a_present_set_crop(int mode);
void nv2a_present_set_drawn(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                            uint32_t w, uint32_t h);
/* The part of an fw x fh frame a window shows and where it goes:
 * nv2a_present_rect, after RECOMP_PRESENT_OVERSCAN=crop (16 rows of 480 off
 * the top and bottom, as a TV's overscan hid them, and the same share of
 * the width, so the aspect holds; =fill: those rows only, across the whole
 * width, into the rectangle the whole frame gets, so visible_x is the full
 * width) and with RECOMP_PRESENT_FIT=fill16x10 (the
 * window's full height, the frame's sides cropped where wider: the Deck's
 * 16:10 panel). src is in frame pixels; returns `whole` as nv2a_present_rect. */
int nv2a_present_layout(uint32_t fw, uint32_t fh, uint32_t dw, uint32_t dh, int filter,
                        struct nv2a_rect *src, struct nv2a_rect *dst);
/* Non-zero when nv2a_present_layout shows less than the whole frame or
 * stretches it (an overscan choice or the fit is on): a presenter that copies
 * a frame whole in the stock case has to draw it through the layout then. */
int nv2a_present_layout_cuts(void);
/* A frame's own shape. A host whose title draws some frames for a wider
 * picture than the configured aspect (its 3D, but not its menus) gives a
 * function: the frame of that flip number is width:height `fn(flip)`, or 0
 * for the configured aspect. The backends call nv2a_present_frame(flip)
 * before nv2a_present_layout for that frame (present thread). Without a
 * function every layout is what it was. */
void nv2a_present_frame_aspect_fn(double (*fn)(uint32_t flip));
void nv2a_present_frame(uint32_t flip);
/* The shape a new window opens at, when it is not the configured aspect
 * (0: that one, nv2a_present_width), and the width that gives a src_h-high
 * frame. Set before the window is made. */
void nv2a_present_window_aspect(double aspect);
/* A title's HUD in a picture wider than its art (a Hor+ widescreen patch:
 * the frame drawn 4:3 and shown 16:9, its 2D stretched with it). The draws
 * by vertex program `vs_hash` (nv2a_vsh_program_hash), whose x input is a
 * fraction of the target's width (0 its left edge, 1 its right), are
 * narrowed by `k` about their own middle: each element keeps its place on
 * the screen and its shape. A draw nearly as wide as the target (a bar, a
 * fade) is left alone. k 1 or vs_hash 0: off. Any thread; read per draw
 * (Vulkan). */
void nv2a_hud_squeeze(uint32_t vs_hash, float k);
/* Non-zero with the program and k while on. */
int nv2a_hud_squeeze_get(uint32_t *vs_hash, float *k);
uint32_t nv2a_present_window_width(uint32_t src_w, uint32_t src_h);
/* Width:height of the output of the last present (the window's drawable);
 * 0 before the first, and headless. Any thread. */
double nv2a_present_output_aspect(void);
/* The columns of an fw x fh frame the window shows, [x0, x1) in frame
 * pixels: the src of nv2a_present_layout at the current overscan and fit
 * settings and the last present's output size (before the first present, or
 * headless: the overscan crop alone). For a host that places things by the
 * visible picture (a guest patch's layout values). Any thread. */
void nv2a_present_visible_x(uint32_t fw, uint32_t fh, double *x0, double *x1);
/* The same for a frame shown at `aspect` (enum nv2a_present_aspect) in the
 * same output: what a 4:3 picture would show there is the reference for a
 * layout that keeps the 4:3 margins in a wider picture (the 16:10 fill crops
 * a 16:9 picture's sides, not a 4:3 one's). */
void nv2a_present_visible_x_at(uint32_t fw, uint32_t fh, int aspect, double *x0, double *x1);
/* And for a frame of its own shape (width:height `ratio`, as
 * nv2a_present_frame_aspect_fn answers) at the configured settings: what the
 * window will show of a frame drawn for that picture. */
void nv2a_present_visible_x_ratio(uint32_t fw, uint32_t fh, double ratio, double *x0, double *x1);
/* The output's size as soon as the window exists (the presenter calls this
 * once it has one), so the helpers above do not have to wait for the first
 * present. A present's own size replaces it. */
void nv2a_present_note_output(uint32_t dw, uint32_t dh);
/* The same at a display aspect (enum nv2a_present_aspect); nv2a_present_rect
 * is this at nv2a_host_opts()->present_aspect. At any aspect but the frame's
 * own, INTEGER scales the height by a whole number and stretches the width
 * to the aspect, and the result is a fit (0: filter it linearly). */
int nv2a_present_rect_aspect(uint32_t src_w, uint32_t src_h, int aspect,
                             uint32_t dst_w, uint32_t dst_h, int filter,
                             struct nv2a_rect *r);
/* The width a src_w x src_h frame is shown at, its height kept, at the host
 * option's aspect: src_w at FRAME, else src_h * aspect, rounded. For window
 * sizes and renderer logical sizes. */
uint32_t nv2a_present_width(uint32_t src_w, uint32_t src_h);

/* 32-bit pixels: nearest N x upscale of a w x h image (src_pitch bytes a
 * row) into dst (w*n x h*n, dst_pitch bytes a row), and the box filter back:
 * each n x n block of src (w*n x h*n) averaged per byte channel, rounded,
 * into dst (w x h). */
void nv2a_upscale_nearest32(const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                            unsigned n, uint8_t *dst, uint32_t dst_pitch);
/* hw x hh BGRA8 to w x h, each pixel the rounded average of the host pixels
 * [x * hw / w, (x + 1) * hw / w) by the same down: nv2a_downscale_box32 where
 * the scale is whole. */
void nv2a_downscale_area32(const uint8_t *src, uint32_t src_pitch, uint32_t hw, uint32_t hh,
                           uint8_t *dst, uint32_t dst_pitch, uint32_t w, uint32_t h);
void nv2a_downscale_box32(const uint8_t *src, uint32_t src_pitch, uint32_t w, uint32_t h,
                          unsigned n, uint8_t *dst, uint32_t dst_pitch);

#ifdef __cplusplus
}
#endif

#endif /* NV2A_BACKEND_COMMON_H */

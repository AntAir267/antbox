/* The texture helpers every path shares (nv2a_backend_common.h): cube-map
 * face selection and face stride, and SET_TEXTURE_FILTER's linear rule. */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include "nv2a_backend_common.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define NEAR(a, b) ((a) - (b) < 1e-6f && (b) - (a) < 1e-6f)

static uint32_t resolve_id(uint32_t offset) { return offset; }

static uint32_t rng_state = 0x12345678u;
static uint32_t rng(void)
{
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5;
    return rng_state;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Volume textures (nv2a_tex_decode_volume) on known data. A swizzled box:
 * each texel's value names its (x, y, z), written at the address
 * xbox_swizzle_offset_3d gives (the per-texel Z order, an independent
 * walker from the masks the decoder uses), for 8x4x2 A8R8G8B8 with its
 * second level (4x2x1) after it, and 64x64x4 A8Y8 (MechAssault 2's smoke).
 * A DXT1 volume: 8x8x8, one solid-colour block per (block x, block y,
 * slice), laid out as xemu's s3tc_decompress_3d reads it -- slices in
 * groups of four, block row, block column, slice -- then 8x8x2 (one group,
 * two slices) and a 2x2x1 level. */
static uint32_t vol_argb(uint32_t x, uint32_t y, uint32_t z, uint32_t l)
{
    return 0x80000000u | (l << 28) | (x << 16) | (y << 8) | z;
}

static int volume_decode(void)
{
    static uint8_t mem[64 * 64 * 4 * 4];
    static uint32_t out[64 * 64 * 4 + 64];
    uint32_t x, y, z, i, n;

    /* 8x4x2 A8R8G8B8, two levels. */
    {
        uint32_t *m = (uint32_t *)mem, l, base = 0;
        for (l = 0; l < 2; l++) {
            uint32_t w = 8u >> l, h = 4u >> l, d = 2u >> l;
            for (z = 0; z < d; z++)
                for (y = 0; y < h; y++)
                    for (x = 0; x < w; x++)
                        m[base + xbox_swizzle_offset_3d(x, y, z, w, h, d)] = vol_argb(x, y, z, l);
            base += w * h * d;
        }
        CHECK(nv2a_tex_volume_extent(0x06, 8, 4, 2, 2) == base * 4u);
        CHECK(nv2a_tex_volume_texels(8, 4, 2, 2) == base);
        memset(out, 0xCD, sizeof out);
        nv2a_tex_decode_volume(mem, 0x06, 8, 4, 2, 2, NULL, 0, out);
        for (i = 0, l = 0; l < 2; l++) {
            uint32_t w = 8u >> l, h = 4u >> l, d = 2u >> l;
            for (z = 0; z < d; z++)
                for (y = 0; y < h; y++)
                    for (x = 0; x < w; x++, i++)
                        if (out[i] != vol_argb(x, y, z, l)) {
                            printf("FAIL volume A8R8G8B8 l%u (%u,%u,%u): %08X\n", l, x, y, z, out[i]);
                            return 1;
                        }
        }
        CHECK(out[i] == 0xCDCDCDCDu);
    }
    /* 64x64x4 A8Y8: Y low byte, A high (LIN_A8Y8's decode). */
    {
        uint16_t *m = (uint16_t *)mem;
        for (z = 0; z < 4; z++)
            for (y = 0; y < 64; y++)
                for (x = 0; x < 64; x++)
                    m[xbox_swizzle_offset_3d(x, y, z, 64, 64, 4)] =
                        (uint16_t)(((x * 4 + z) << 8) | (y * 4 + z));
        CHECK(nv2a_tex_volume_level_bytes(0x1A, 64, 64, 4) == 64u * 64u * 4u * 2u);
        nv2a_tex_decode_volume(mem, 0x1A, 64, 64, 4, 1, NULL, 0, out);
        for (z = 0; z < 4; z++)
            for (y = 0; y < 64; y++)
                for (x = 0; x < 64; x++) {
                    uint32_t a = x * 4 + z, yy = y * 4 + z;
                    CHECK(out[(z * 64 + y) * 64 + x] == ((a << 24) | yy * 0x010101u));
                }
    }
    /* DXT1 8x8x8 (two groups of four slices), then 4x4x4 and 2x2x2 levels.
     * A solid block: c0 = c1 = the colour, every index 0. */
    {
        uint8_t *b = mem;
        uint32_t lw[3] = { 8, 4, 2 }, ld[3] = { 8, 4, 2 }, l, z0, bx, by, sl, total = 0;
        for (l = 0; l < 3; l++) {
            uint32_t nb = (lw[l] + 3) / 4;
            for (z0 = 0; z0 < ld[l]; z0 += 4)
                for (by = 0; by < nb; by++)
                    for (bx = 0; bx < nb; bx++)
                        for (sl = 0; sl < 4 && z0 + sl < ld[l]; sl++) {
                            /* 565: r = bx * 8 + l, g = by * 16 + 1, b = slice */
                            uint16_t c = (uint16_t)(((bx * 8 + l) << 11) | ((by * 16 + 1) << 5) | (z0 + sl));
                            b[0] = (uint8_t)c; b[1] = (uint8_t)(c >> 8);
                            b[2] = (uint8_t)c; b[3] = (uint8_t)(c >> 8);
                            b[4] = b[5] = b[6] = b[7] = 0;
                            b += 8;
                        }
            total += nb * nb * ld[l] * 8;
        }
        CHECK(nv2a_tex_volume_extent(0x0C, 8, 8, 8, 3) == total);
        CHECK((uint32_t)(b - mem) == total);
        n = (uint32_t)nv2a_tex_volume_texels(8, 8, 8, 3);
        memset(out, 0xCD, sizeof out);
        nv2a_tex_decode_volume(mem, 0x0C, 8, 8, 8, 3, NULL, 0, out);
        for (i = 0, l = 0; l < 3; l++)
            for (z = 0; z < ld[l]; z++)
                for (y = 0; y < lw[l]; y++)
                    for (x = 0; x < lw[l]; x++, i++) {
                        uint32_t want = 0xFF000000u
                            | (d3d8_expand_channel((x / 4) * 8 + l, 5) << 16)
                            | (d3d8_expand_channel((y / 4) * 16 + 1, 6) << 8)
                            | d3d8_expand_channel(z, 5);
                        if (out[i] != want) {
                            printf("FAIL volume DXT1 l%u (%u,%u,%u): %08X want %08X\n",
                                   l, x, y, z, out[i], want);
                            return 1;
                        }
                    }
        CHECK(i == n && out[n] == 0xCDCDCDCDu);
        /* Six slices: a group of four, then one of two. */
        CHECK(nv2a_tex_volume_level_bytes(0x0C, 8, 8, 6) == 2u * 2u * 6u * 8u);
        CHECK(nv2a_tex_volume_level_bytes(0x0F, 4, 4, 3) == 3u * 16u);
        CHECK(nv2a_tex_volume_level_bytes(0x12, 4, 4, 2) == 0);   /* linear: none */
    }
    {   /* FORMAT: BASE_SIZE_P [31:28] is the depth; ADDRESS P [19:16];
         * a volume's levels stop at 4x4 (xemu). 64x64x4, 7 levels asked. */
        uint32_t r[16] = { 0 };
        uint8_t set[16] = { 0 };
        struct nv2a_stage st;
        r[0] = 0x1000;
        r[0x08 / 4] = 0x00030101u;
        r[0x0C / 4] = (1u << 30) | (0xFFFu << 6);
        /* bit 3, BORDER_SOURCE colour: without it the size counts the texture's own border texels */
        r[0x04 / 4] = (2u << 28) | (6u << 24) | (6u << 20) | (7u << 16) | (0x1Au << 8) | (3u << 4) | 8u;
        nv2a_stage_decode(0, r, set, 0, 0, resolve_id, NV2A_STAGE_MIPS, &st);
        CHECK(st.dims == 3 && st.depth == 4 && st.width == 64 && st.height == 64);
        CHECK(st.addr_p == 3 && st.levels == 5 && st.lod_max == 4);
        r[0x04 / 4] = (r[0x04 / 4] & ~0xF0u) | (2u << 4);    /* 2D: depth 1 */
        nv2a_stage_decode(0, r, set, 0, 0, resolve_id, NV2A_STAGE_MIPS, &st);
        CHECK(st.depth == 1 && st.levels == 7);
    }
    return 0;
}

/* The block decoder against the texel decoder it replaces in whole-level
 * uploads: every texel the same, on random blocks (both DXT1 modes, both
 * DXT5 alpha modes, by chance and forced) and on levels below 4x4 and not a
 * multiple of 4. Then the time for a 256x256 level each way. */
static int dxt_block_vs_texel(void)
{
    static const uint32_t fmts[3] = { 0x0C, 0x0E, 0x0F };
    static const uint32_t dims[][2] = { {1,1}, {2,2}, {4,4}, {8,4}, {2,8}, {12,20}, {64,64}, {256,256} };
    static uint8_t img[256 * 256];
    static uint32_t a[256 * 256], b[256 * 256 + 1];
    uint32_t f, d, i, x, y;
    for (f = 0; f < 3; f++)
        for (d = 0; d < sizeof dims / sizeof dims[0]; d++) {
            uint32_t w = dims[d][0], h = dims[d][1], bb = d3d8_format_dxt_block_bytes(fmts[f]);
            uint32_t n = ((w + 3) / 4) * ((h + 3) / 4) * bb, k;
            for (k = 0; k < 4; k++) {       /* 0: random; 1/2: endpoint order forced */
                for (i = 0; i < n; i++)
                    img[i] = (uint8_t)rng();
                if (k) {
                    for (i = 0; i < n; i += bb) {
                        uint8_t *c = img + i + (bb == 16 ? 8 : 0), t;
                        uint32_t c0 = c[0] | c[1] << 8, c1 = c[2] | c[3] << 8;
                        if ((k == 1) != (c0 > c1)) {     /* k 1: c0 > c1, else c0 <= c1 */
                            t = c[0]; c[0] = c[2]; c[2] = t; t = c[1]; c[1] = c[3]; c[3] = t;
                        }
                        if (k == 3) { c[2] = c[0]; c[3] = c[1]; }    /* equal endpoints */
                        if (bb == 16 && (k == 2) != (img[i] <= img[i + 1])) {
                            t = img[i]; img[i] = img[i + 1]; img[i + 1] = t;
                        }
                    }
                }
                for (y = 0; y < h; y++)
                    for (x = 0; x < w; x++) {
                        a[y * w + x] = 0xDEADBEEFu;
                        if (!d3d8_dxt_decode_texel(img, fmts[f], x, y, w, &a[y * w + x])) {
                            printf("FAIL texel decode fmt %02X\n", fmts[f]);
                            return 1;
                        }
                    }
                memset(b, 0xCD, sizeof b);
                if (nv2a_tex_decode_level(img, fmts[f], w, h, NULL, 0, b) != n) {
                    printf("FAIL level size fmt %02X %ux%u\n", fmts[f], w, h);
                    return 1;
                }
                for (i = 0; i < w * h; i++)
                    if (a[i] != b[i]) {
                        printf("FAIL dxt fmt %02X %ux%u case %u texel %u: block %08X texel %08X\n",
                               fmts[f], w, h, k, i, b[i], a[i]);
                        return 1;
                    }
                if (b[w * h] != 0xCDCDCDCDu) {
                    printf("FAIL dxt fmt %02X %ux%u wrote past the level\n", fmts[f], w, h);
                    return 1;
                }
            }
        }
    for (f = 0; f < 3; f++) {
        const int reps = 20;
        double t0, t1, t2;
        int r;
        uint32_t sink = 0;
        for (i = 0; i < sizeof img; i++)
            img[i] = (uint8_t)rng();
        t0 = now_s();
        for (r = 0; r < reps; r++) {
            for (y = 0; y < 256; y++)
                for (x = 0; x < 256; x++)
                    d3d8_dxt_decode_texel(img, fmts[f], x, y, 256, &a[y * 256 + x]);
            sink += a[r];
        }
        t1 = now_s();
        for (r = 0; r < reps; r++) {
            nv2a_tex_decode_level(img, fmts[f], 256, 256, NULL, 0, b);
            sink += b[r];
        }
        t2 = now_s();
        printf("nv2a_tex: DXT fmt %02X 256x256: per texel %.3f ms, per block %.3f ms (x%.1f)%s\n",
               fmts[f], (t1 - t0) * 1e3 / reps, (t2 - t1) * 1e3 / reps,
               (t1 - t0) / (t2 - t1 > 0 ? t2 - t1 : 1e-9), sink == 1 ? " " : "");
    }
    return 0;
}

/* YUY2 / UYVY decode raw (red Y, green Cb, blue Cr), and SET_CONTROL0's
 * conversion after the combiners (nv2a_csc_apply8) against the hardware
 * frames' swatches (Color_space_convert, golden results 91ff0b66): the model
 * is a fit, so a few greens are 1 off the hardware's (noted). Full range
 * keeps 16 / 235 / 0 / 128 / 255 grey. */
static int csc_rgb(int mode, int y, int cb, int cr, int r, int g, int b)
{
    uint8_t c[3];
    c[0] = (uint8_t)y; c[1] = (uint8_t)cb; c[2] = (uint8_t)cr;
    nv2a_csc_apply8(mode, c);
    if (c[0] == r && c[1] == g && c[2] == b)
        return 1;
    printf("  csc %d (%d,%d,%d) -> (%d,%d,%d), want (%d,%d,%d)\n", mode, y, cb, cr,
           c[0], c[1], c[2], r, g, b);
    return 0;
}

static int yuv_csc(void)
{
    static const uint8_t yuy2[8] = { 235, 128, 16, 128,   41, 240, 200, 110 };
    static const uint8_t uyvy[8] = { 128, 235, 128, 16,   240, 41, 110, 200 };
    uint32_t a, b;
    int u;
    float col[4];

    for (u = 0; u < 4; u++) {
        CHECK(nv2a_tex_decode_texel(0x24, yuy2, (uint32_t)u, NULL, 0, &a));
        CHECK(nv2a_tex_decode_texel(0x25, uyvy, (uint32_t)u, NULL, 0, &b));
        CHECK(a == b);
    }
    CHECK(nv2a_tex_decode_texel(0x24, yuy2, 0, NULL, 0, &a) && a == 0xFFEB8080u);
    CHECK(nv2a_tex_decode_texel(0x24, yuy2, 1, NULL, 0, &a) && a == 0xFF108080u);
    CHECK(nv2a_tex_decode_texel(0x24, yuy2, 2, NULL, 0, &a) && a == 0xFF29F06Eu);
    CHECK(nv2a_tex_decode_texel(0x24, yuy2, 3, NULL, 0, &a) && a == 0xFFC8F06Eu);

    CHECK(nv2a_csc_mode(0x00100001u) == 0);
    CHECK(nv2a_csc_mode(0x10100001u) == 1);
    CHECK(nv2a_csc_mode(0x20000000u) == 2);
    CHECK(nv2a_csc_mode(0x30000000u) == 0 && nv2a_csc_mode(0xF0000000u) == 0);
    CHECK(nv2a_csc_mode(0x40000000u) == 0);     /* PGRAPH's own CONTROL_0 bits, not the method's */

    CHECK(csc_rgb(1, 235, 128, 128, 254, 255, 254));
    CHECK(csc_rgb(1, 16, 128, 128, 0, 0, 0));
    CHECK(csc_rgb(1, 0, 128, 128, 0, 0, 0));
    CHECK(csc_rgb(1, 41, 240, 110, 0, 2, 253));
    CHECK(csc_rgb(1, 200, 240, 110, 183, 187, 255));
    CHECK(csc_rgb(1, 136, 128, 192, 241, 89, 139));
    CHECK(csc_rgb(1, 125, 128, 128, 126, 127, 126));
    CHECK(csc_rgb(1, 126, 128, 128, 127, 128, 127));
    CHECK(csc_rgb(1, 81, 90, 240, 253, 1, 0));          /* hardware (253, 2, 0) */
    CHECK(csc_rgb(1, 255, 0, 255, 255, 225, 19));       /* hardware (255, 226, 19) */
    CHECK(csc_rgb(2, 81, 90, 240, 237, 15, 13));        /* hardware, exact */
    CHECK(csc_rgb(2, 255, 0, 255, 255, 209, 27));
    CHECK(csc_rgb(2, 16, 128, 128, 16, 16, 16));
    CHECK(csc_rgb(2, 235, 128, 128, 235, 235, 235));
    CHECK(csc_rgb(2, 0, 128, 128, 0, 0, 0));
    CHECK(csc_rgb(2, 128, 128, 128, 128, 128, 128));
    CHECK(csc_rgb(2, 255, 128, 128, 255, 255, 255));
    CHECK(csc_rgb(0, 81, 90, 240, 81, 90, 240));

    /* The float form: 8 bits first, alpha kept; mode 0 changes nothing. */
    col[0] = 235.0f / 255.0f; col[1] = col[2] = 128.0f / 255.0f; col[3] = 0.25f;
    nv2a_csc_apply(1, col);
    CHECK(NEAR(col[0], 254.0f / 255.0f) && NEAR(col[1], 1.0f) && NEAR(col[2], 254.0f / 255.0f));
    CHECK(col[3] == 0.25f);
    col[0] = 0.3f;
    nv2a_csc_apply(0, col);
    CHECK(col[0] == 0.3f);

    /* The frozen renderers' decode-time form: what the decoder gave before. */
    a = 0xFFEB8080u;
    nv2a_tex_yuv_legacy_rgb(0x24, &a, 1);
    CHECK(a == 0xFFFFFFFFu);
    a = 0xFFEB8080u;
    nv2a_tex_yuv_legacy_rgb(0x06, &a, 1);
    CHECK(a == 0xFFEB8080u);
    return 0;
}

int main(void)
{
    static const float dir[6][3] = {
        { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
    };
    float s, t;
    uint32_t f;

    /* Each axis picks its face, at the face's centre. */
    for (f = 0; f < 6; f++) {
        CHECK(nv2a_cube_face(dir[f], &s, &t) == f);
        CHECK(NEAR(s, 0.5f) && NEAR(t, 0.5f));
    }
    /* +X: s runs along -z, t along -y (D3D's cube layout). */
    { const float c[3] = { 1.0f, -0.5f, -0.5f };
      CHECK(nv2a_cube_face(c, &s, &t) == 0);
      CHECK(NEAR(s, 0.75f) && NEAR(t, 0.75f)); }
    /* +Y: s along x, t along z. */
    { const float c[3] = { 0.5f, 1.0f, -0.5f };
      CHECK(nv2a_cube_face(c, &s, &t) == 2);
      CHECK(NEAR(s, 0.75f) && NEAR(t, 0.25f)); }
    /* -Z: s along -x. */
    { const float c[3] = { 0.5f, 0.0f, -1.0f };
      CHECK(nv2a_cube_face(c, &s, &t) == 5);
      CHECK(NEAR(s, 0.25f) && NEAR(t, 0.5f)); }
    /* The zero vector reads +X's texel (0, 0) (Texture_cubemap/CubemapZeroVector). */
    { const float c[3] = { 0, 0, 0 };
      CHECK(nv2a_cube_face(c, &s, &t) == 0);
      CHECK(s == 0.0f && t == 0.0f); }

    /* Face stride: every level of a face, 128-aligned. A8R8G8B8 (0x06,
     * swizzled) 4x4, three levels: (16 + 4 + 1) * 4 = 84 -> 128. 16x16 one
     * level: 1024. DXT1 (0x0C) 8x8, four levels: 32 + 8 + 8 + 8 = 56 -> 128. */
    CHECK(nv2a_tex_face_stride(0x06, 4, 4, 0, 3) == 128);
    CHECK(nv2a_tex_face_stride(0x06, 16, 16, 0, 1) == 1024);
    CHECK(nv2a_tex_face_stride(0x0C, 8, 8, 0, 4) == 128);
    CHECK(nv2a_tex_face_stride(0x06, 32, 32, 0, 6) == 5504);
    /* Linear (LIN_A8R8G8B8 0x12): pitch * height. */
    CHECK(nv2a_tex_face_stride(0x12, 10, 10, 64, 1) == 640);

    /* SET_TEXTURE_FILTER: MAG [27:24], MIN [21:16]. */
    CHECK(!nv2a_tex_filter_linear(0x01010000u, 1) && !nv2a_tex_filter_linear(0x01010000u, 0));
    CHECK(nv2a_tex_filter_linear(0x02000000u, 1));      /* MAG tent */
    CHECK(nv2a_tex_filter_linear(0x04000000u, 1));      /* MAG convolution */
    CHECK(nv2a_tex_filter_linear(0x00020000u, 0));      /* MIN tent LOD 0 */
    CHECK(nv2a_tex_filter_linear(0x00060000u, 0));      /* MIN tent-tent */
    CHECK(!nv2a_tex_filter_linear(0x00050000u, 0));     /* MIN box-tent */
    CHECK(nv2a_tex_filter_mip(0x00060000u) == 2 && nv2a_tex_filter_mip(0x00030000u) == 1);
    CHECK(NEAR(nv2a_tex_lod_bias(0x1F00u), -1.0f) && NEAR(nv2a_tex_lod_bias(0x0080u), 0.5f));

    /* Mip levels and LOD (the CPU sampler's; the GPU paths take the same
     * bias and clamps as sampler state). Level offsets: A8R8G8B8 (0x06)
     * 16x8 is 512 bytes, then 8x4 128, then 4x2; DXT1 (0x0C) 8x8 is 32,
     * then 4x4 8, then 2x2 rounds up to a whole block. */
    CHECK(nv2a_tex_level_offset(0x06, 16, 8, 0) == 0);
    CHECK(nv2a_tex_level_offset(0x06, 16, 8, 1) == 512);
    CHECK(nv2a_tex_level_offset(0x06, 16, 8, 2) == 640);
    CHECK(nv2a_tex_level_offset(0x0C, 8, 8, 3) == 48);
    /* rho 4 texels a pixel: LOD 2; the larger axis wins; the bias adds;
     * the clamps hold; no footprint (0 or NaN) is lod_min. */
    CHECK(NEAR(nv2a_tex_lod(16.0f, 1.0f, 0.0f, 0.0f, 7.0f), 2.0f));
    CHECK(NEAR(nv2a_tex_lod(1.0f, 64.0f, 0.0f, 0.0f, 7.0f), 3.0f));
    CHECK(NEAR(nv2a_tex_lod(16.0f, 0.0f, -0.5f, 0.0f, 7.0f), 1.5f));
    CHECK(NEAR(nv2a_tex_lod(0.25f, 0.0f, 0.0f, 0.0f, 7.0f), 0.0f));   /* magnified */
    CHECK(NEAR(nv2a_tex_lod(1e12f, 0.0f, 0.0f, 0.0f, 5.0f), 5.0f));
    CHECK(NEAR(nv2a_tex_lod(1.0f, 1.0f, 0.0f, 2.0f, 5.0f), 2.0f));
    CHECK(NEAR(nv2a_tex_lod(0.0f, 0.0f, 0.0f, 1.0f, 5.0f), 1.0f));
    { float nan = 0.0f / 0.0f * 0.0f;
      CHECK(NEAR(nv2a_tex_lod(nan, nan, 0.0f, 1.0f, 5.0f), 1.0f)); }
    {   /* Which levels: nearest rounds, linear blends floor and floor + 1,
         * the last level stands alone, mode 0 is level 0. */
        uint32_t l0, l1;
        float w;
        nv2a_tex_mip_levels(1, 1.4f, 8, &l0, &l1, &w);
        CHECK(l0 == 1 && l1 == 1 && w == 0.0f);
        nv2a_tex_mip_levels(1, 1.6f, 8, &l0, &l1, &w);
        CHECK(l0 == 2 && l1 == 2);
        nv2a_tex_mip_levels(1, 7.9f, 8, &l0, &l1, &w);
        CHECK(l0 == 7);
        nv2a_tex_mip_levels(2, 2.25f, 8, &l0, &l1, &w);
        CHECK(l0 == 2 && l1 == 3 && NEAR(w, 0.25f));
        nv2a_tex_mip_levels(2, 7.0f, 8, &l0, &l1, &w);
        CHECK(l0 == 7 && l1 == 7 && w == 0.0f);
        nv2a_tex_mip_levels(2, 0.0f, 8, &l0, &l1, &w);
        CHECK(l0 == 0 && l1 == 1 && w == 0.0f);
        nv2a_tex_mip_levels(0, 3.0f, 8, &l0, &l1, &w);
        CHECK(l0 == 0 && l1 == 0);
    }

    {   /* FORMAT's DIMENSIONALITY [7:4] and CUBEMAP [2]: the CPU sampler
         * mipmaps neither a cube map nor a volume (its level offsets assume
         * a 2D chain). A8R8G8B8 (0x06), 3 levels, log2 sizes 4 x 4. */
        uint32_t r[16] = { 0 };
        uint8_t set[16] = { 0 };
        struct nv2a_stage st;
        r[0] = 0x1000;
        r[0x0C / 4] = (1u << 30) | ((7u << 8) << 6);    /* enabled, LOD max 7 (4.8 fixed) */
        r[0x04 / 4] = (4u << 24) | (4u << 20) | (3u << 16) | (0x06u << 8) | (2u << 4);
        nv2a_stage_decode(0, r, set, 0, 0, resolve_id, NV2A_STAGE_MIPS, &st);
        CHECK(st.dims == 2 && !st.cube && st.levels == 3 && st.valid);
        CHECK(st.lod_min == 0 && st.lod_max == 2);
        /* The clamps are 4.8 fixed point: D3D's "no clamp" is MAX 0xFFF,
         * and MIN 0x100 is level 1 (Double-S.T.E.A.L 2 skips its top
         * levels so); read as whole levels both pinned the last level. */
        r[0x0C / 4] = (1u << 30) | (0x100u << 18) | (0xFFFu << 6);
        nv2a_stage_decode(0, r, set, 0, 0, resolve_id, NV2A_STAGE_MIPS, &st);
        CHECK(st.levels == 3 && st.lod_min == 1 && st.lod_max == 2);
        r[0x0C / 4] = (1u << 30) | ((7u << 8) << 6);
        r[0x04 / 4] = (r[0x04 / 4] & ~0xF0u) | (3u << 4);
        nv2a_stage_decode(0, r, set, 0, 0, resolve_id, NV2A_STAGE_MIPS, &st);
        CHECK(st.dims == 3 && !st.cube);
        r[0x04 / 4] = (r[0x04 / 4] & ~0xF0u) | (2u << 4) | (1u << 2);
        nv2a_stage_decode(0, r, set, 0, 0, resolve_id, NV2A_STAGE_MIPS, &st);
        CHECK(st.dims == 2 && st.cube);
    }

    if (yuv_csc())
        return 1;
    if (dxt_block_vs_texel())
        return 1;
    if (volume_decode())
        return 1;

    puts("nv2a_tex: all passed");
    return 0;
}

/*
 * fuzz_tex - texture decoding as the GPU backends drive it (nv2a_pb_vulkan.c
 * tex upload, nvr_backend.c): a texture stage's 16 registers through
 * nv2a_stage_decode, then exactly nv2a_tex_extent bytes of guest memory (and
 * the P8 palette's pal_len words) handed to nv2a_tex_decode, or the volume
 * forms; the depth surface reader (nv2a_zeta_decode over nv2a_zeta_bytes);
 * and the swizzle rect/box copies at their stated sizes. The property: no
 * decoder reads outside the bytes its own extent function says it needs.
 *
 * Input: [u8 mode] then the mode's fields (fuzz.h reader), the rest the
 * texture's bytes (zero padded to the extent).
 */
#include "fuzz.h"
#include "nv2a_backend_common.h"
#include "d3d8_swizzle.h"

#include <stdio.h>
#include <stdlib.h>

#define MAX_BYTES  (4u << 20)
#define MAX_TEXELS (1u << 20)

static uint32_t resolve(uint32_t off) { return off ? 0x1000u : 0u; }

static uint8_t *dup_exact(fz *f, size_t n)
{
    uint8_t *p = (uint8_t *)malloc(n ? n : 1);
    if (p)
        fz_take(f, p, n);
    return p;
}

static void stage_case(fz *f)
{
    uint32_t r[16], shader_prog, bytes, i;
    uint8_t set[16];
    struct nv2a_stage t;
    unsigned flags;
    int n;
    uint8_t *mem;
    uint32_t *pal = NULL, *out;
    size_t texels;

    n = fz_u8(f) & 3;
    flags = fz_u8(f) & 7u;
    shader_prog = fz_u32(f);
    for (i = 0; i < 16; i++)
        r[i] = fz_u32(f);
    fz_take(f, set, sizeof set);
    nv2a_stage_decode(n, r, set, 1, shader_prog, resolve, flags, &t);
    if (!t.valid)
        return;
    if (t.dims == 3) {
        uint32_t w = t.width, h = t.height, d = t.depth, lv = t.levels;
        bytes = nv2a_tex_volume_extent(t.color, w, h, d, lv);
        texels = nv2a_tex_volume_texels(w, h, d, lv);
    } else {
        bytes = nv2a_tex_extent(t.color, t.width, t.height, t.pitch, t.levels);
        texels = nv2a_tex_size_from_format(t.color)
               ? nv2a_tex_texels(t.width, t.height, t.levels)
               : (size_t)t.width * t.height;
    }
    if (!bytes || bytes > MAX_BYTES || !texels || texels > MAX_TEXELS)
        return;
    mem = dup_exact(f, bytes);
    out = (uint32_t *)malloc(texels * 4u);
    if (t.color == NV2A_TEX_P8 && t.palette) {
        pal = (uint32_t *)dup_exact(f, (size_t)t.pal_len * 4u);
    }
    if (mem && out) {
        if (t.dims == 3)
            nv2a_tex_decode_volume(mem, t.color, t.width, t.height, t.depth, t.levels,
                                   pal, pal ? t.pal_len : 0, out);
        else
            nv2a_tex_decode(mem, t.color, t.width, t.height, t.pitch, t.levels,
                            pal, pal ? t.pal_len : 0, out);
    }
    free(pal);
    free(out);
    free(mem);
}

static void zeta_case(fz *f)
{
    uint32_t format = fz_u32(f), control0 = fz_u32(f), pitch = fz_u16(f);
    uint32_t w = fz_u16(f) & 0xFFFu, h = fz_u16(f) & 0xFFFu, bytes;
    uint8_t *mem, *s;
    float *z;

    bytes = nv2a_zeta_bytes(format, pitch, w, h);
    if (!bytes || bytes > MAX_BYTES || !w || !h || (size_t)w * h > MAX_TEXELS)
        return;
    mem = dup_exact(f, bytes);
    z = (float *)malloc((size_t)w * h * sizeof *z);
    s = (uint8_t *)malloc((size_t)w * h);
    if (mem && z && s) {
        nv2a_zeta_decode(mem, format, control0, pitch, w, h, z, s);
        nv2a_zeta_encode(mem, format, control0, pitch, w, h, z, s);
    }
    free(mem);
    free(z);
    free(s);
}

static void swizzle_case(fz *f)
{
    static const uint32_t bpps[4] = { 1, 2, 4, 8 };
    uint32_t w = 1u << (fz_u8(f) % 11u), h = 1u << (fz_u8(f) % 11u);
    uint32_t d = 1u << (fz_u8(f) % 7u), bpp = bpps[fz_u8(f) & 3u], vol = fz_u8(f) & 1u;
    size_t n = (size_t)w * h * (vol ? d : 1u) * bpp;
    uint8_t *a, *b;

    if (n > MAX_BYTES)
        return;
    a = dup_exact(f, n);
    b = (uint8_t *)malloc(n);
    if (a && b) {
        if (vol) {
            xbox_unswizzle_box(b, a, w, h, d, bpp);
            xbox_swizzle_box(a, b, w, h, d, bpp);
        } else {
            xbox_unswizzle_rect(b, a, w, h, bpp);
            xbox_swizzle_rect(a, b, w, h, bpp);
        }
    }
    free(a);
    free(b);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fz f = { data, size };
    switch (fz_u8(&f) % 3u) {
    case 0: stage_case(&f); break;
    case 1: zeta_case(&f); break;
    default: swizzle_case(&f); break;
    }
    return 0;
}

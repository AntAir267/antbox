/*
 * xbox_pvideo.c - the NV2A video overlay's registers, source rectangle,
 * colour conversion and composite (xbox_pvideo.h). Plain functions of the
 * registers: the ack thread (xbox_memory_layout.c) records a frame at each
 * buffer flip with xbox_pvideo_decode, the presenters and the frame dumps
 * draw it with xbox_pvideo_to_bgra / xbox_pvideo_compose.
 *
 * What the hardware does, and where it was read:
 *
 * - The registers [verified: xemu hw/xbox/nv2a/nv2a_regs.h, Linux nouveau
 *   dispnv04/nvreg.h]: two buffers, each with BASE, LIMIT, LUMINANCE,
 *   CHROMINANCE, OFFSET, SIZE_IN, POINT_IN, DS_DX, DT_DY, POINT_OUT,
 *   SIZE_OUT and FORMAT at +4 for buffer 1; one COLOR_KEY. FORMAT: pitch in
 *   bits 0-12, colour in 16-17 (1, LE_CR8YB8CB8YA8: bytes Y0 Cb Y1 Cr, i.e.
 *   YUY2), the colour-key display bit 20, the BT.709 matrix bit 24 (nouveau
 *   sets it for BT.709 sources; BT.601 otherwise).
 * - POINT_IN: S in bits 0-14 in 1/16 pixel, T in bits 17-31 in 1/8 pixel
 *   [verified: xemu vk/display.c divides them by 16 and 8; XDK D3D's
 *   UpdateOverlay puts the surface's sub-64-byte start in S as bytes x 8 and
 *   never sets T].
 * - DS_DX / DT_DY: source step per output pixel, 12.20, endpoints aligned:
 *   D3D writes ((src - 1) << 20) / (dst - 1), unity (1 << 20) for a
 *   destination of one pixel or less [verified: the D3D library's
 *   UpdateOverlay]; xemu's pvideo_calculate_scale takes the source extent
 *   back the same way, round(step * (out - 1)) + 1.
 * - A SIZE_IN larger than the output's extent is cut to it, not scaled
 *   [verified: xemu vk/display.c get_pvideo_state, from hardware tests].
 * - The overlay stays up, showing the last buffer flipped, until it is
 *   stopped [verified: xemu pvideo.c keeps it until PVIDEO_STOP bit 0]. XDK
 *   D3D's EnableOverlay writes STOP only while a buffer is still in use,
 *   waits for the buffers to clear, then sets buffer 0's SIZE_IN to
 *   0xFFFFFFFF (with OFFSET, POINT_IN and BASE 0) [verified: the D3D
 *   library's EnableOverlay]; xemu takes that SIZE_IN as the overlay off.
 *   Here the ack thread clears the in-use bits at once, so most stops are
 *   only that SIZE_IN: both are taken as off.
 * - The colour key is compared with the framebuffer's RGB, alpha ignored
 *   [verified: xemu vk/display.c].
 * - YUV to RGB: video range, Y from 16, chroma from 128; BT.601 with xemu's
 *   integer coefficients (pgraph/util.h convert_yuy2_to_rgb, the same as the
 *   YUY2 texture decode in nv2a_backend_common.h), BT.709 with the standard
 *   ones on the same scale [guess: what the hardware's 709 matrix rounds to].
 * - Not modelled: LUMINANCE / CHROMINANCE (brightness, contrast, hue and
 *   saturation; D3D sets both to 0x1000, nouveau's unity), the planar
 *   format (FORMAT bit 0, UV plane at 0x8800), and the scaler's filter (the
 *   Vulkan composite filters linearly, the CPU one takes the nearest pixel).
 */
#include "xbox_pvideo.h"

#include <stddef.h>

#define PVW(pv, off) ((pv)[(off) / 4u])

void xbox_pvideo_decode(const volatile uint32_t *pv, uint32_t bank,
                        struct xbox_pvideo_frame *f)
{
    uint32_t b = bank ? 4u : 0u, fmt, si, pi, po, so;

    fmt = PVW(pv, XBOX_PV_FORMAT + b);
    si = PVW(pv, XBOX_PV_SIZE_IN + b);
    pi = PVW(pv, XBOX_PV_POINT_IN + b);
    po = PVW(pv, XBOX_PV_POINT_OUT + b);
    so = PVW(pv, XBOX_PV_SIZE_OUT + b);
    f->seq = 0;
    f->bank = bank ? 1u : 0u;
    f->addr = PVW(pv, XBOX_PV_BASE + b) + PVW(pv, XBOX_PV_OFFSET + b);
    f->size_in = si;
    f->b0_size_in = PVW(pv, XBOX_PV_SIZE_IN);
    f->in_w = si & 0x7FFu;
    f->in_h = (si >> 16) & 0x7FFu;
    f->s16 = pi & 0x7FFFu;
    f->t8 = pi >> 17;
    f->dsdx = PVW(pv, XBOX_PV_DS_DX + b);
    f->dtdy = PVW(pv, XBOX_PV_DT_DY + b);
    f->out_x = po & 0xFFFu;
    f->out_y = (po >> 16) & 0xFFFu;
    f->out_w = so & 0xFFFu;
    f->out_h = (so >> 16) & 0xFFFu;
    f->pitch = fmt & 0x1FFFu;
    f->color = (fmt >> 16) & 3u;
    f->yuyv = f->color == 1u;
    f->bt709 = (fmt >> 24) & 1u;
    f->key_on = (fmt >> 20) & 1u;
    f->key = PVW(pv, XBOX_PV_COLOR_KEY) & 0xFFFFFFu;
    f->host = NULL;
}

/* The source extent an output extent of `out` pixels covers at `step`. */
static uint32_t pv_extent(uint32_t step, uint32_t out)
{
    if (out <= 1)
        return out;
    return (uint32_t)((((uint64_t)step * (out - 1u)) + (1u << 19)) >> 20) + 1u;
}

int xbox_pvideo_source(const struct xbox_pvideo_frame *f, uint32_t *sx, uint32_t *sy,
                       uint32_t *sw, uint32_t *sh)
{
    uint32_t x = (f->s16 >> 4) & ~1u, y = f->t8 >> 3, w, h;

    if (f->size_in == XBOX_PV_SIZE_IN_OFF || f->color > 1u || !f->out_w || !f->out_h
            || x >= f->in_w || y >= f->in_h)
        return 0;
    w = pv_extent(f->dsdx, f->out_w);
    h = pv_extent(f->dtdy, f->out_h);
    if (!w || w > f->in_w - x)
        w = f->in_w - x;
    if (!h || h > f->in_h - y)
        h = f->in_h - y;
    /* Whole pairs of the rows read (the chroma is shared by two). */
    if ((uint64_t)((x + w + 1u) & ~1u) * 2u > f->pitch)
        return 0;
    *sx = x;
    *sy = y;
    *sw = w;
    *sh = h;
    return 1;
}

int xbox_pvideo_shown(const volatile uint32_t *pv, const struct xbox_pvideo_frame *f)
{
    uint32_t sx, sy, sw, sh;

    if (!f->seq || (PVW(pv, XBOX_PV_STOP) & 1u))
        return 0;
    if (PVW(pv, XBOX_PV_SIZE_IN + 4u * f->bank) == XBOX_PV_SIZE_IN_OFF)
        return 0;                       /* its buffer released */
    if (f->bank && f->b0_size_in != XBOX_PV_SIZE_IN_OFF
            && PVW(pv, XBOX_PV_SIZE_IN) == XBOX_PV_SIZE_IN_OFF)
        return 0;                       /* buffer 0 released since: the D3D stop */
    return xbox_pvideo_source(f, &sx, &sy, &sw, &sh);
}

static uint8_t pv_clamp(int v)
{
    return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
}

void xbox_pvideo_rgb(const struct xbox_pvideo_frame *f, const uint8_t *src, uint32_t x,
                     uint32_t y, uint8_t rgb[3])
{
    const uint8_t *p = src + (size_t)y * f->pitch + (size_t)(x & ~1u) * 2u;
    int c, d, e;

    if (f->yuyv) {                      /* Y0 U Y1 V */
        c = p[(x & 1u) * 2u] - 16;
        d = p[1] - 128;
        e = p[3] - 128;
    } else {                            /* U Y0 V Y1 */
        c = p[(x & 1u) * 2u + 1u] - 16;
        d = p[0] - 128;
        e = p[2] - 128;
    }
    c *= 298;
    if (f->bt709) {
        rgb[0] = pv_clamp((c + 459 * e + 128) >> 8);
        rgb[1] = pv_clamp((c - 55 * d - 136 * e + 128) >> 8);
        rgb[2] = pv_clamp((c + 541 * d + 128) >> 8);
    } else {
        rgb[0] = pv_clamp((c + 409 * e + 128) >> 8);
        rgb[1] = pv_clamp((c - 100 * d - 208 * e + 128) >> 8);
        rgb[2] = pv_clamp((c + 516 * d + 128) >> 8);
    }
}

int xbox_pvideo_to_bgra(const struct xbox_pvideo_frame *f, const uint8_t *src,
                        uint8_t *dst, uint32_t dst_pitch)
{
    uint32_t sx, sy, sw, sh, x, y;

    if (!src || !xbox_pvideo_source(f, &sx, &sy, &sw, &sh))
        return 0;
    for (y = 0; y < sh; y++) {
        uint8_t *o = dst + (size_t)y * dst_pitch;
        for (x = 0; x < sw; x++, o += 4) {
            uint8_t rgb[3];
            xbox_pvideo_rgb(f, src, sx + x, sy + y, rgb);
            o[0] = rgb[2];
            o[1] = rgb[1];
            o[2] = rgb[0];
            o[3] = 255;
        }
    }
    return 1;
}

int xbox_pvideo_compose(const struct xbox_pvideo_frame *f, uint32_t *dst, uint32_t pitch,
                        uint32_t w, uint32_t h, uint32_t disp_w, uint32_t disp_h)
{
    uint32_t sx, sy, sw, sh, x, y;
    uint64_t spanx, spany;
    int drew = 0;

    if (!f->host || !w || !h || !xbox_pvideo_source(f, &sx, &sy, &sw, &sh))
        return 0;
    if (!disp_w || !disp_h) {
        disp_w = w;
        disp_h = h;
    }
    /* Frame pixel X's centre is display x (2X + 1) * disp_w / 2w: in units
     * of 1 / 2w display pixels it is inside the rectangle from 2w * out_x,
     * for 2w * out_w, and samples source pixel u * sw / (2w * out_w). */
    spanx = 2ull * w * f->out_w;
    spany = 2ull * h * f->out_h;
    for (y = 0; y < h; y++) {
        int64_t v = (int64_t)(2ull * y + 1u) * disp_h - (int64_t)(2ull * h * f->out_y);
        uint32_t ty;
        uint32_t *row = dst + (size_t)y * pitch;
        if (v < 0 || (uint64_t)v >= spany)
            continue;
        ty = sy + (uint32_t)((uint64_t)v * sh / spany);
        for (x = 0; x < w; x++) {
            int64_t u = (int64_t)(2ull * x + 1u) * disp_w - (int64_t)(2ull * w * f->out_x);
            uint8_t rgb[3];
            if (u < 0 || (uint64_t)u >= spanx)
                continue;
            if (f->key_on && (row[x] & 0xFFFFFFu) != f->key)
                continue;
            xbox_pvideo_rgb(f, f->host, sx + (uint32_t)((uint64_t)u * sw / spanx), ty, rgb);
            row[x] = 0xFF000000u | (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];
            drew = 1;
        }
    }
    return drew;
}

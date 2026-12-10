/*
 * xbox_pvideo.h - the NV2A video overlay (PVIDEO), as a display shows it.
 *
 * XDK D3D's overlay (D3DDevice_EnableOverlay / UpdateOverlay, which the XMV
 * movie player uses) points PVIDEO at a YUV surface and an output rectangle
 * and sets a buffer's in-use bit in NV_PVIDEO_BUFFER at every new frame. On
 * the console the display hardware composites it over the framebuffer at
 * scanout, where the framebuffer shows the colour key (or everywhere, with
 * the key off); nothing of it is in guest memory. The NV2A ack thread
 * (xbox_memory_layout.c) acknowledges the buffer bits and records the
 * registers of each frame here; a presenter composites the latest one:
 * fb_present_vulkan.c (post pass "pvideo", the vulkan and native backends),
 * fb_present_sdl.c (the SDL renderer: the cpu backend) and the frame dumps
 * (nv2a_pb_exec.c, every backend) through xbox_pvideo_compose.
 *
 * The register decoding, the source rectangle, the YUV conversion and the
 * CPU composite are plain functions of the registers (xbox_pvideo.c), so a
 * test can drive them with no GPU (tests/pvideo).
 */
#ifndef XBOX_PVIDEO_H
#define XBOX_PVIDEO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Registers, byte offsets in the NV2A's PVIDEO block (0x8000 of the
 * aperture). The per-buffer ones are at +4 for buffer 1. */
#define XBOX_PV_INTR        0x100u
#define XBOX_PV_INTR_EN     0x140u
#define XBOX_PV_BUFFER      0x700u      /* bit 0 buffer 0 in use, bit 4 buffer 1 */
#define XBOX_PV_STOP        0x704u
#define XBOX_PV_BASE        0x900u
#define XBOX_PV_LIMIT       0x908u
#define XBOX_PV_LUMINANCE   0x910u
#define XBOX_PV_CHROMINANCE 0x918u
#define XBOX_PV_OFFSET      0x920u
#define XBOX_PV_SIZE_IN     0x928u      /* height << 16 | width */
#define XBOX_PV_POINT_IN    0x930u      /* T (1/8 px) << 17 | S (1/16 px) */
#define XBOX_PV_DS_DX       0x938u      /* 12.20 */
#define XBOX_PV_DT_DY       0x940u
#define XBOX_PV_POINT_OUT   0x948u
#define XBOX_PV_SIZE_OUT    0x950u
#define XBOX_PV_FORMAT      0x958u
#define XBOX_PV_COLOR_KEY   0xB00u
#define XBOX_PV_SIZE_IN_OFF 0xFFFFFFFFu /* SIZE_IN of a buffer that holds nothing */

struct xbox_pvideo_frame {
    uint32_t seq;           /* bumped at every buffer flip */
    uint32_t bank;          /* the buffer flipped, 0 or 1 */
    uint32_t addr;          /* the frame's physical address (BASE + OFFSET) */
    uint32_t in_w, in_h;    /* SIZE_IN, source pixels */
    uint32_t size_in;       /* SIZE_IN as written */
    uint32_t b0_size_in;    /* buffer 0's SIZE_IN at the flip */
    uint32_t pitch;         /* FORMAT pitch, bytes */
    uint32_t color;         /* FORMAT colour: 1 LE_CR8YB8CB8YA8 (YUY2), 0 the other
                             * byte order (UYVY), 2 and 3 not known */
    uint32_t yuyv;          /* color == 1: Y0 U Y1 V; else U Y0 V Y1 */
    uint32_t bt709;         /* FORMAT bit 24, the BT.709 matrix (else BT.601) */
    uint32_t s16, t8;       /* POINT_IN, source origin: S in 1/16, T in 1/8 pixels */
    uint32_t dsdx, dtdy;    /* source step per output pixel, 12.20 fixed */
    uint32_t out_x, out_y;  /* POINT_OUT, display pixels */
    uint32_t out_w, out_h;  /* SIZE_OUT */
    uint32_t key_on;        /* FORMAT display bit: shown only where the frame is the key */
    uint32_t key;           /* COLOR_KEY, 0xRRGGBB */
    const uint8_t *host;    /* the frame's bytes (pitch x in_h), resolved by
                             * xbox_PvideoFrame; NULL when out of range */
};

/* Buffer `bank`'s registers into *f (host left NULL, seq 0). pv: the PVIDEO
 * block (aperture + 0x8000). */
void xbox_pvideo_decode(const volatile uint32_t *pv, uint32_t bank,
                        struct xbox_pvideo_frame *f);

/* 1 when the overlay still shows f (recorded at its flip), the registers
 * now being pv: not stopped (STOP bit 0) and the buffer not released
 * (SIZE_IN of nothing), and f a picture it can show. */
int xbox_pvideo_shown(const volatile uint32_t *pv, const struct xbox_pvideo_frame *f);

/* The part of f's source the output rectangle samples: x, y, w, h in
 * source pixels. 0 when there is none. */
int xbox_pvideo_source(const struct xbox_pvideo_frame *f, uint32_t *sx, uint32_t *sy,
                       uint32_t *sw, uint32_t *sh);

/* Source pixel (x, y) of f's frame at src to 8-bit R, G, B, through f's
 * matrix (video range BT.601, or BT.709 with the FORMAT bit). */
void xbox_pvideo_rgb(const struct xbox_pvideo_frame *f, const uint8_t *src, uint32_t x,
                     uint32_t y, uint8_t rgb[3]);

/* f's source rectangle (xbox_pvideo_source) from src into dst as
 * B8G8R8A8 (alpha 255), dst_pitch bytes a row. 0 when there is none. */
int xbox_pvideo_to_bgra(const struct xbox_pvideo_frame *f, const uint8_t *src,
                        uint8_t *dst, uint32_t dst_pitch);

/* The overlay over a frame, as the display composited it: dst is w x h
 * pixels X8R8G8B8 (pitch in pixels) showing a disp_w x disp_h display (the
 * frame may be larger, at a render scale, or smaller). Each pixel inside
 * the output rectangle whose colour is the key (or every one, the key off)
 * takes the source pixel it falls on. Reads f->host; 0 when it drew
 * nothing. */
int xbox_pvideo_compose(const struct xbox_pvideo_frame *f, uint32_t *dst, uint32_t pitch,
                        uint32_t w, uint32_t h, uint32_t disp_w, uint32_t disp_h);

/* The overlay's latest frame into *f; 1 while it is up (xbox_pvideo_shown
 * and its bytes in memory), 0 otherwise. Any thread. */
int xbox_PvideoFrame(struct xbox_pvideo_frame *f);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_PVIDEO_H */

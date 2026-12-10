/*
 * tests/pvideo: the NV2A video overlay (src/kernel/xbox_pvideo.c).
 *
 * The registers are written here the way XDK D3D's UpdateOverlay and
 * EnableOverlay write them (described in xbox_pvideo.c), then read back
 * through the functions the ack thread, the presenters and the frame dumps
 * use. The expectations are xemu's (hw/xbox/nv2a/pvideo.c, pgraph/vk/
 * display.c, pgraph/util.h) and nouveau's register bits.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xbox_pvideo.h"

static int s_fail, s_checks;

#define CHECK(cond, ...) do {                                   \
        s_checks++;                                             \
        if (!(cond)) {                                          \
            s_fail++;                                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);         \
            printf(__VA_ARGS__);                                \
            printf("\n");                                       \
        }                                                       \
    } while (0)

static uint32_t pv[0x1000 / 4];
#define R(off) pv[(off) / 4]

/* UpdateOverlay(surface at phys, pitch, src l,t,r,b, dst l,t,r,b, key). */
static void update_overlay(uint32_t phys, uint32_t pitch, const int s[4], const int d[4],
                           int key_on, uint32_t key)
{
    uint32_t sw = (uint32_t)(s[2] - s[0]), sh = (uint32_t)(s[3] - s[1]);
    uint32_t dw = (uint32_t)(d[2] - d[0]), dh = (uint32_t)(d[3] - d[1]);
    uint32_t a = phys + ((uint32_t)s[1] & ~1u) * pitch + ((uint32_t)s[0] & ~1u) * 2u;
    R(XBOX_PV_STOP) = 0;
    R(XBOX_PV_COLOR_KEY) = key;
    R(XBOX_PV_OFFSET) = a & ~63u;
    R(XBOX_PV_POINT_IN) = (a & 63u) << 3;
    R(XBOX_PV_SIZE_IN) = (sh << 16 | sw) + (((a & 63u) << 3) >> 4);
    R(XBOX_PV_DS_DX) = dw <= 1 ? 0x100000u : ((sw - 1u) << 20) / (dw - 1u);
    R(XBOX_PV_DT_DY) = dh <= 1 ? 0x100000u : ((sh - 1u) << 20) / (dh - 1u);
    R(XBOX_PV_POINT_OUT) = (uint32_t)d[1] << 16 | (uint32_t)d[0];
    R(XBOX_PV_SIZE_OUT) = dh << 16 | dw;
    R(XBOX_PV_FORMAT) = pitch | 0x10000u | (key_on ? 0x100000u : 0u);
    R(XBOX_PV_LIMIT) = 0x7FFFFFFu;
    R(XBOX_PV_INTR_EN) |= 1u;
    R(XBOX_PV_BUFFER) = 1u;
}

/* EnableOverlay, with the buffers already handed back (so no STOP). */
static void enable_overlay(void)
{
    R(XBOX_PV_INTR) = 0x11u;
    R(XBOX_PV_OFFSET) = 0;
    R(XBOX_PV_SIZE_IN) = 0xFFFFFFFFu;
    R(XBOX_PV_POINT_IN) = 0;
    R(XBOX_PV_BASE) = 0;
    R(XBOX_PV_LUMINANCE) = 0x1000u;
    R(XBOX_PV_CHROMINANCE) = 0x1000u;
}

/* What the ack thread records at a flip. */
static void flip(struct xbox_pvideo_frame *f, uint32_t bank)
{
    static uint32_t seq;
    xbox_pvideo_decode(pv, bank, f);
    f->seq = ++seq;
    R(XBOX_PV_BUFFER) = 0;
}

static void test_decode(void)
{
    struct xbox_pvideo_frame f;
    memset(pv, 0, sizeof pv);
    R(XBOX_PV_BASE + 4) = 0x01000000u;
    R(XBOX_PV_OFFSET + 4) = 0x00012340u;
    R(XBOX_PV_SIZE_IN + 4) = 480u << 16 | 640u;
    R(XBOX_PV_POINT_IN + 4) = 24u << 17 | 40u;      /* T 3 px, S 2.5 px */
    R(XBOX_PV_DS_DX + 4) = 0x80000u;
    R(XBOX_PV_DT_DY + 4) = 0x100000u;
    R(XBOX_PV_POINT_OUT + 4) = 36u << 16 | 208u;
    R(XBOX_PV_SIZE_OUT + 4) = 648u << 16 | 864u;
    R(XBOX_PV_FORMAT + 4) = 1280u | 0x10000u | 0x100000u | 0x1000000u;
    R(XBOX_PV_COLOR_KEY) = 0xFF102030u;
    R(XBOX_PV_SIZE_IN) = 0xFFFFFFFFu;
    xbox_pvideo_decode(pv, 1, &f);
    CHECK(f.bank == 1 && f.addr == 0x01012340u, "bank %u addr 0x%08X", f.bank, f.addr);
    CHECK(f.in_w == 640 && f.in_h == 480, "size in %ux%u", f.in_w, f.in_h);
    CHECK(f.s16 == 40 && f.t8 == 24, "point in s %u t %u", f.s16, f.t8);
    CHECK(f.out_x == 208 && f.out_y == 36 && f.out_w == 864 && f.out_h == 648,
          "out %u,%u %ux%u", f.out_x, f.out_y, f.out_w, f.out_h);
    CHECK(f.pitch == 1280 && f.yuyv && f.color == 1, "pitch %u colour %u", f.pitch, f.color);
    CHECK(f.key_on && f.key == 0x102030u, "key %u 0x%06X (alpha ignored)", f.key_on, f.key);
    CHECK(f.bt709 == 1, "BT.709 bit (FORMAT bit 24) %u", f.bt709);
    CHECK(f.b0_size_in == 0xFFFFFFFFu, "buffer 0's SIZE_IN 0x%08X", f.b0_size_in);
}

static void test_source(void)
{
    struct xbox_pvideo_frame f;
    uint32_t sx = 0, sy = 0, sw = 0, sh = 0;
    static const int src[4] = {0, 0, 640, 480}, big[4] = {208, 36, 1072, 684};
    static const int half[4] = {0, 0, 320, 240}, sub[4] = {0, 0, 720, 480};

    /* T is in 1/8 pixel: 16 is 2 rows (xemu divides it by 8). */
    memset(pv, 0, sizeof pv);
    update_overlay(0x02000000u, 1280, src, src, 0, 0);
    R(XBOX_PV_POINT_IN) = 16u << 17;
    flip(&f, 0);
    CHECK(xbox_pvideo_source(&f, &sx, &sy, &sw, &sh) && sy == 2 && sh == 478,
          "T 16/8: source y %u h %u (want 2, 478)", sy, sh);

    /* 640x480 to 864x648 (DS2 at 720p): the whole source, endpoints aligned. */
    memset(pv, 0, sizeof pv);
    update_overlay(0x02000000u, 1280, src, big, 0, 0);
    flip(&f, 0);
    CHECK(xbox_pvideo_source(&f, &sx, &sy, &sw, &sh) && sx == 0 && sy == 0 && sw == 640
          && sh == 480, "640x480 -> 864x648: source %u,%u %ux%u", sx, sy, sw, sh);

    /* Half the source shown at full size. */
    memset(pv, 0, sizeof pv);
    update_overlay(0x02000000u, 1280, half, src, 0, 0);
    flip(&f, 0);
    CHECK(xbox_pvideo_source(&f, &sx, &sy, &sw, &sh) && sw == 320 && sh == 240,
          "320x240 -> 640x480: source %ux%u", sw, sh);

    /* 720 wide into 640: shrunk, every source column covered. */
    memset(pv, 0, sizeof pv);
    update_overlay(0x02000000u, 1472, sub, src, 0, 0);
    flip(&f, 0);
    CHECK(xbox_pvideo_source(&f, &sx, &sy, &sw, &sh) && sw == 720 && sh == 480,
          "720x480 -> 640x480: source %ux%u", sw, sh);

    /* A SIZE_IN past the output's extent is cut to it, not scaled (xemu). */
    memset(pv, 0, sizeof pv);
    update_overlay(0x02000000u, 1280, src, src, 0, 0);
    R(XBOX_PV_SIZE_IN) = 1000u << 16 | 1000u;
    R(XBOX_PV_FORMAT) = 2048u | 0x10000u;
    flip(&f, 0);
    CHECK(xbox_pvideo_source(&f, &sx, &sy, &sw, &sh) && sw == 640 && sh == 480,
          "SIZE_IN 1000x1000 at unity into 640x480: source %ux%u", sw, sh);

    /* A surface that starts mid 64-byte block: S carries it. */
    {
        static const int off[4] = {8, 0, 648, 480};
        memset(pv, 0, sizeof pv);
        update_overlay(0x02000000u, 1408, off, src, 0, 0);
        flip(&f, 0);
        CHECK(xbox_pvideo_source(&f, &sx, &sy, &sw, &sh) && sx == 8 && sw == 640
              && f.addr == 0x02000000u, "left 8: source x %u w %u at 0x%08X", sx, sw, f.addr);
    }

    /* SIZE_IN of nothing (the D3D reset) is no source; nor are colours 2, 3. */
    memset(pv, 0, sizeof pv);
    update_overlay(0x02000000u, 1280, src, src, 0, 0);
    R(XBOX_PV_SIZE_IN) = 0xFFFFFFFFu;
    flip(&f, 0);
    CHECK(!xbox_pvideo_source(&f, &sx, &sy, &sw, &sh), "SIZE_IN 0xFFFFFFFF has a source");
    update_overlay(0x02000000u, 1280, src, src, 0, 0);
    R(XBOX_PV_FORMAT) = 1280u | 0x20000u;
    flip(&f, 0);
    CHECK(!xbox_pvideo_source(&f, &sx, &sy, &sw, &sh), "colour 2 has a source");
}

static void test_shown(void)
{
    struct xbox_pvideo_frame f;
    static const int src[4] = {0, 0, 640, 480};

    memset(pv, 0, sizeof pv);
    enable_overlay();                   /* the player's start */
    update_overlay(0x02000000u, 1280, src, src, 0, 0);
    flip(&f, 0);
    CHECK(xbox_pvideo_shown(pv, &f), "a frame after EnableOverlay and UpdateOverlay not shown");

    /* Nothing new for a long time: the last buffer stays on screen. */
    CHECK(xbox_pvideo_shown(pv, &f), "the last frame not held");

    /* The player's end: EnableOverlay with the buffer handed back writes no
     * STOP, only buffer 0's SIZE_IN of nothing. */
    enable_overlay();
    CHECK(!xbox_pvideo_shown(pv, &f), "still shown after EnableOverlay (no STOP)");

    /* The next film: UpdateOverlay clears STOP and sets SIZE_IN again. */
    update_overlay(0x02000000u, 1280, src, src, 0, 0);
    flip(&f, 0);
    CHECK(xbox_pvideo_shown(pv, &f), "the next film's frame not shown");

    /* PVIDEO_STOP bit 0 takes it down; other bits do not (xemu). */
    R(XBOX_PV_STOP) = 2u;
    CHECK(xbox_pvideo_shown(pv, &f), "STOP 2 took the overlay down");
    R(XBOX_PV_STOP) = 1u;
    CHECK(!xbox_pvideo_shown(pv, &f), "STOP 1 left the overlay up");

    /* A title on buffer 1 with buffer 0 reset before its first frame. */
    memset(pv, 0, sizeof pv);
    enable_overlay();
    R(XBOX_PV_SIZE_IN + 4) = 480u << 16 | 640u;
    R(XBOX_PV_SIZE_OUT + 4) = 480u << 16 | 640u;
    R(XBOX_PV_DS_DX + 4) = R(XBOX_PV_DT_DY + 4) = 0x100000u;
    R(XBOX_PV_FORMAT + 4) = 1280u | 0x10000u;
    flip(&f, 1);
    CHECK(xbox_pvideo_shown(pv, &f), "buffer 1's frame not shown (buffer 0 was reset before)");
    R(XBOX_PV_SIZE_IN + 4) = 0xFFFFFFFFu;
    CHECK(!xbox_pvideo_shown(pv, &f), "buffer 1 released, still shown");
}

static void test_rgb(void)
{
    struct xbox_pvideo_frame f;
    uint8_t px[8], rgb[3];

    memset(&f, 0, sizeof f);
    f.pitch = 8;
    f.yuyv = 1;
    f.color = 1;
    /* YUY2: Y0 U Y1 V. White (235) then black (16), grey chroma. */
    px[0] = 235; px[1] = 128; px[2] = 16; px[3] = 128;
    xbox_pvideo_rgb(&f, px, 0, 0, rgb);
    CHECK(rgb[0] == 255 && rgb[1] == 255 && rgb[2] == 255, "Y 235: %u %u %u", rgb[0], rgb[1], rgb[2]);
    xbox_pvideo_rgb(&f, px, 1, 0, rgb);
    CHECK(rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 0, "Y 16: %u %u %u", rgb[0], rgb[1], rgb[2]);
    /* BT.601 video range, xemu's integers: Y 81 U 90 V 240 is red. */
    px[0] = 81; px[1] = 90; px[2] = 81; px[3] = 240;
    xbox_pvideo_rgb(&f, px, 1, 0, rgb);
    CHECK(rgb[0] >= 253 && rgb[1] <= 2 && rgb[2] <= 2, "601 red: %u %u %u", rgb[0], rgb[1], rgb[2]);
    /* UYVY: U Y0 V Y1, the same pixel. */
    f.yuyv = 0;
    f.color = 0;
    px[0] = 90; px[1] = 81; px[2] = 240; px[3] = 81;
    xbox_pvideo_rgb(&f, px, 0, 0, rgb);
    CHECK(rgb[0] >= 253 && rgb[1] <= 2 && rgb[2] <= 2, "UYVY red: %u %u %u", rgb[0], rgb[1], rgb[2]);
    /* BT.709 (FORMAT bit 24): its red is Y 63 U 102 V 240. */
    f.yuyv = 1;
    f.color = 1;
    f.bt709 = 1;
    px[0] = 63; px[1] = 102; px[2] = 63; px[3] = 240;
    xbox_pvideo_rgb(&f, px, 0, 0, rgb);
    CHECK(rgb[0] >= 253 && rgb[1] <= 2 && rgb[2] <= 2, "709 red: %u %u %u", rgb[0], rgb[1], rgb[2]);
    f.bt709 = 0;
    xbox_pvideo_rgb(&f, px, 0, 0, rgb);
    CHECK(rgb[0] < 250 || rgb[1] > 2, "the 601 matrix gave 709's red: %u %u %u",
          rgb[0], rgb[1], rgb[2]);
}

/* A w x h YUY2 frame whose pixel (x, y) has luma 16 + 16 * (y * w + x). */
static uint8_t *make_frame(uint32_t w, uint32_t h, uint32_t pitch)
{
    uint8_t *m = calloc(1, (size_t)pitch * h);
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) {
            m[y * pitch + x * 2] = (uint8_t)(16 + 16 * (y * w + x));
            m[y * pitch + x * 2 + 1] = 128;
        }
    return m;
}

static uint32_t grey(uint32_t px)
{
    uint8_t rgb[3];
    struct xbox_pvideo_frame f;
    uint8_t p[4] = {(uint8_t)px, 128, (uint8_t)px, 128};
    memset(&f, 0, sizeof f);
    f.yuyv = 1;
    f.pitch = 4;
    xbox_pvideo_rgb(&f, p, 0, 0, rgb);
    return 0xFF000000u | (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];
}

static void test_compose(void)
{
    struct xbox_pvideo_frame f;
    static const int src[4] = {0, 0, 4, 2}, dst[4] = {2, 1, 10, 5};
    uint32_t fb[12 * 6], x, y, bad = 0;
    uint8_t *m = make_frame(4, 2, 64);
    uint8_t bgra[4 * 2 * 4];

    /* 4x2 into 8x4 at 2,1 on a 12x6 display, keyed on 0x00FF00FF: the
     * frame is the key except column 3 (red) and row 4 (blue). */
    memset(pv, 0, sizeof pv);
    update_overlay(0x02000000u, 64, src, dst, 1, 0x00FF00FFu);
    flip(&f, 0);
    f.host = m;
    for (y = 0; y < 6; y++)
        for (x = 0; x < 12; x++)
            fb[y * 12 + x] = x == 3 ? 0xFFFF0000u : y == 4 ? 0xFF0000FFu : 0xFFFF00FFu;
    CHECK(xbox_pvideo_compose(&f, fb, 12, 12, 6, 12, 6), "keyed compose drew nothing");
    for (y = 0; y < 6; y++)
        for (x = 0; x < 12; x++) {
            uint32_t want = x == 3 ? 0xFFFF0000u : y == 4 ? 0xFF0000FFu : 0xFFFF00FFu;
            if (x >= 2 && x < 10 && y >= 1 && y < 5 && want == 0xFFFF00FFu) {
                uint32_t sx = (x - 2) / 2, sy = (y - 1) / 2;
                want = grey(16 + 16 * (sy * 4 + sx));
            }
            if (fb[y * 12 + x] != want && bad++ < 4)
                CHECK(0, "keyed 2x: pixel %u,%u 0x%08X want 0x%08X", x, y, fb[y * 12 + x], want);
        }
    CHECK(!bad, "keyed 2x: %u pixels wrong", bad);

    /* The same at a render scale of 2: a 24x12 frame of the 12x6 display;
     * the key off, so everything in the rectangle is the overlay. */
    {
        static uint32_t big[24 * 12];
        bad = 0;
        R(XBOX_PV_FORMAT) = 64u | 0x10000u;
        flip(&f, 0);
        f.host = m;
        for (x = 0; x < 24 * 12; x++)
            big[x] = 0xFF123456u;
        CHECK(xbox_pvideo_compose(&f, big, 24, 24, 12, 12, 6), "scaled compose drew nothing");
        for (y = 0; y < 12; y++)
            for (x = 0; x < 24; x++) {
                uint32_t want = 0xFF123456u;
                if (x >= 4 && x < 20 && y >= 2 && y < 10)
                    want = grey(16 + 16 * (((y - 2) / 4) * 4 + (x - 4) / 4));
                if (big[y * 24 + x] != want && bad++ < 4)
                    CHECK(0, "render scale 2: pixel %u,%u 0x%08X want 0x%08X", x, y,
                          big[y * 24 + x], want);
            }
        CHECK(!bad, "render scale 2: %u pixels wrong", bad);
    }

    /* The upload for the GPU composite: the source rectangle as BGRA. */
    CHECK(xbox_pvideo_to_bgra(&f, m, bgra, 16), "to_bgra refused");
    CHECK(0xFF000000u | (uint32_t)bgra[4 * 5 + 2] << 16 | (uint32_t)bgra[4 * 5 + 1] << 8
          | bgra[4 * 5] == grey(16 + 16 * 5), "to_bgra pixel 1,1");
    free(m);
}

int main(void)
{
    test_decode();
    test_source();
    test_shown();
    test_rgb();
    test_compose();
    printf("pvideo: %d of %d checks failed\n", s_fail, s_checks);
    return s_fail ? 1 : 0;
}

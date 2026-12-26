/* Surfaces and the guest memory under them, on the Vulkan backend and the
 * native renderer (smoke.c includes this; ctest nv2a_backend_smoke_surfmem
 * and _surfhdr, with the validation layer when it is installed). Each case
 * says what a title would see; each prints one PASS or FAIL line. */

/* A surface state: SET_SURFACE_FORMAT fmt (its zeta field and layout too),
 * both pitches, nothing bound, no depth or stencil test. */
static void sm_surface(uint32_t fmt, uint32_t color, uint32_t pitch, uint32_t zeta,
                       uint32_t zpitch, uint32_t w, uint32_t h)
{
    uint32_t k;
    identity_composite();
    M(0x0200, w << 16);
    M(0x0204, h << 16);
    M(0x0208, fmt);
    M(0x020C, (zpitch << 16) | pitch);
    M(0x0210, color);
    M(0x0214, zeta);
    M(0x0290, 0);
    M(0x0304, 0);
    M(0x030C, 0);
    M(0x032C, 0);
    M(0x035C, 1);
    for (k = 0; k < 4; k++)
        M(0x1B0C + 0x40 * k, 0);
    clear_rect(0, 0, w - 1, h - 1);
}

/* A pixel-space quad through a program: position, colour and, for a
 * textured one, stage 0's coordinates (0,0)-(u,v). */
static void sm_quad(float x0, float y0, float x1, float y1, float z, uint32_t argb, float u, float v)
{
    const int tex = u != 0.0f;
    int a, k;
    for (a = 0; a < 16; a++)
        M(0x1760 + 4 * a, a == 0 ? 0x42u : a == 3 ? 0x40u : a == 9 && tex ? 0x22u : 0x02u);
    M(0x1E9C, 0);                          /* mov oPos, v0; mov oD0, v3; mov oT0, v9 */
    for (k = 0; k < 2 + tex; k++) {
        uint32_t i = k == 2 ? 9u : k ? 3u : 0u;
        M(0x0B00 + 16 * k + 0, 0);
        M(0x0B00 + 16 * k + 4, (1u << 21) | (i << 9) | 0x1Bu);
        M(0x0B00 + 16 * k + 8, 2u << 26);
        M(0x0B00 + 16 * k + 12, (0xFu << 12) | (1u << 11) | (i << 3) | (k == 1 + tex ? 1u : 0u));
    }
    M(0x1EA0, 0);
    M(0x1E94, 2);                          /* EXECUTION_MODE: program */
    M(0x17FC, 8);                          /* QUADS */
    for (k = 0; k < 4; k++) {
        const int right = k == 1 || k == 2, low = k >= 2;
        z_vertex(right ? x1 : x0, low ? y1 : y0, z, argb);
        if (tex) {
            M(0x1818, f2u(right ? u : 0.0f));
            M(0x1818, f2u(low ? v : 0.0f));
        }
    }
    M(0x17FC, 0);
    M(0x1E94, 0);
    M(0x1760 + 4 * 9, 0x02u);
}

static void sm_flip(void)
{
    M(0x012C, 0);                          /* FLIP_INCREMENT_WRITE */
    M(0x0130, 0);                          /* FLIP_STALL */
}

static uint32_t sm_px(uint32_t base, uint32_t pitch, uint32_t x, uint32_t y)
{
    uint32_t v;
    memcpy(&v, guest(base) + (size_t)y * pitch + x * 4u, 4);
    return v;
}

static void sm_fill32(uint32_t base, uint32_t n, uint32_t v)
{
    uint32_t i;
    for (i = 0; i < n; i++)
        memcpy(guest(base) + i * 4u, &v, 4);
}

/* Z24S8, w x h packed: near left of the middle, far right of it. */
static void sm_zfill(uint32_t base, uint32_t w, uint32_t h)
{
    uint32_t x, y;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            uint32_t v = x < w / 2 ? 0x40000000u : 0xC0000000u;
            memcpy(guest(base) + ((size_t)y * w + x) * 4u, &v, 4);
        }
}

static void sm_scale(unsigned scale, unsigned rw, unsigned rh)
{
    struct nv2a_host_opts o;
    memset(&o, 0, sizeof o);
    o.render_scale = scale;
    o.render_w = rw;
    o.render_h = rh;
    o.shader_cache = "none";
    nv2a_host_opts_set(&o);
}

static int sm_say(const char *who, const char *what, int ok, uint32_t a, uint32_t b, uint32_t c)
{
    fprintf(stderr, "[backend-smoke] surfmem %s %s: 0x%08X 0x%08X 0x%08X %s\n", who, what, a, b, c,
            ok ? "PASS" : "FAIL");
    return !ok;
}

#define SM_RED  0xFFFF0000u
#define SM_YEL  0xFFFFFF00u
#define SM_PAT  0xFF204060u
#define SM_ZMID ((float)0x800000)

/* Case: the first write-back of the run comes while a draw's pass opens (its
 * depth buffer lies over a target drawn before), and grows the buffer it is
 * read into. The draw's vertices are placed by then; more draws in the same
 * submit must not land on them. First in the run, so that the buffer grows. */
static int sm_grow_readback(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t rt = 0x01000000u, z = 0x01010000u;
    uint32_t first, last;
    int k;
    sm_fill32(rt, 64 * 64, SM_PAT);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, rt, 256, z, 256, 64, 64);            /* the depth buffer exists, unwritten */
    M(0x030C, 1);
    M(0x0354, 0x201);                      /* LESS */
    M(0x035C, 0);
    sm_quad(0, 56, 64, 64, SM_ZMID, SM_YEL, 0, 0);
    sm_surface(0x00000128u, z, 256, 0x01020000u, 256, 64, 64);   /* the zeta's bytes: all far */
    M(0x1D90, 0xFFFFFF00u);
    M(0x1D94, 0xF0);
    sm_surface(0x00000128u, rt, 256, z, 256, 64, 64);
    M(0x030C, 1);
    M(0x0354, 0x201);                      /* LESS */
    M(0x035C, 0);
    sm_quad(0, 0, 64, 16, SM_ZMID, SM_RED, 0, 0);
    for (k = 0; k < 8; k++)
        sm_quad(0, 32, 64, 48, SM_ZMID, SM_YEL, 0, 0);
    M(0x030C, 0);
    b->sync_guest(rt, 256, 64, 64);
    first = sm_px(rt, 256, 32, 8);
    last = sm_px(rt, 256, 32, 40);
    return sm_say(who, "readback buffer grown inside a draw", first == SM_RED && last == SM_YEL,
                  first, last, 0);
}

/* Case: a depth buffer's guest bytes do not fit in what the frame has left of
 * the staging ring (render.scale 4: 20 MB for the colour of a 640x480 target,
 * 25 for its depth, 48 in all). The draw goes on with the depths, and the
 * draws after it do not land on its vertices. */
static int sm_ring_full(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t c0 = 0x01100000u, c1 = 0x01300000u, z = 0x01500000u;
    uint32_t in, out, late;
    int k;
    sm_fill32(c0, 640 * 480, SM_PAT);
    sm_fill32(c1, 640 * 480, SM_PAT);
    sm_zfill(z, 640, 480);
    sm_scale(4, 0, 0);
    nv2a_pb_set_backend(b);
    sm_flip();                             /* an empty ring */
    sm_surface(0x00000128u, c0, 2560, 0x03F00000u, 2560, 640, 480);
    M(0x1D98, 7u << 16);                   /* a corner: the rest is the seed's */
    M(0x1D9C, 7u << 16);
    M(0x1D90, SM_RED);
    M(0x1D94, 0xF0);
    sm_surface(0x00000128u, c1, 2560, z, 2560, 640, 480);
    M(0x030C, 1);
    M(0x0354, 0x201);                      /* LESS */
    M(0x035C, 0);
    sm_quad(0, 0, 640, 100, SM_ZMID, SM_RED, 0, 0);
    for (k = 0; k < 8; k++)
        sm_quad(0, 200, 640, 300, SM_ZMID, SM_YEL, 0, 0);
    M(0x030C, 0);
    b->sync_guest(c1, 2560, 640, 480);
    out = sm_px(c1, 2560, 160, 50);
    in = sm_px(c1, 2560, 480, 50);
    late = sm_px(c1, 2560, 480, 250);
    sm_scale(1, 0, 0);
    return sm_say(who, "depth seed past the staging ring's end",
                  out == SM_PAT && in == SM_RED && late == SM_YEL, out, in, late);
}

/* Case: a 1280x720 surface at render.scale 4, whose colour (59 MB) and depth
 * (73 MB) never fit in the staging ring: what guest memory held stays round a
 * small draw. */
static int sm_huge_seed(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t c = 0x01700000u, z = 0x01B00000u;
    uint32_t in, out, below;
    sm_fill32(c, 1280 * 720, SM_PAT);
    sm_zfill(z, 1280, 720);
    sm_scale(4, 0, 0);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, c, 5120, z, 5120, 1280, 720);
    M(0x030C, 1);
    M(0x0354, 0x201);                      /* LESS */
    M(0x035C, 0);
    sm_quad(0, 0, 1280, 100, SM_ZMID, SM_RED, 0, 0);
    M(0x030C, 0);
    b->sync_guest(c, 5120, 1280, 720);
    out = sm_px(c, 5120, 320, 50);
    in = sm_px(c, 5120, 960, 50);
    below = sm_px(c, 5120, 960, 600);
    sm_scale(1, 0, 0);
    return sm_say(who, "1280x720 at 4x, larger than the ring",
                  out == SM_PAT && in == SM_RED && below == SM_PAT, out, in, below);
}

/* Case: an exact size that enlarges only the height (640x960 for a 640x480
 * title): the title's picture under a small draw keeps its rows, down to the
 * last. Runs in HDR too. */
static int sm_exact_height(const struct nv2a_pb_backend *b, const char *who, uint32_t c)
{
    uint32_t y, x, top, mid, low;
    for (y = 0; y < 480; y++)
        for (x = 0; x < 640; x++) {
            uint32_t v = 0xFF000000u | (y >> 1);
            memcpy(guest(c) + (y * 640u + x) * 4u, &v, 4);
        }
    sm_scale(1, 640, 960);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, c, 2560, 0x03F00000u, 2560, 640, 480);
    sm_quad(0, 0, 8, 8, 0.0f, SM_RED, 0, 0);
    b->sync_guest(c, 2560, 640, 480);
    top = sm_px(c, 2560, 4, 4);
    mid = sm_px(c, 2560, 320, 240);
    low = sm_px(c, 2560, 320, 479);
    sm_scale(1, 0, 0);
    return sm_say(who, "640x960 for 640x480", top == SM_RED && mid == 0xFF000078u
                  && low == 0xFF0000EFu, top, mid, low);
}

/* Case: HDR on, a target first drawn through a clip under 640 wide (BGRA8),
 * then at 640x480 (half float): the first drawing stays. */
static int sm_hdr_grow(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t c = 0x01000000u;
    uint32_t kept, seeded, drawn;
    sm_fill32(c, 640 * 480, SM_PAT);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, c, 2560, 0x03F00000u, 2560, 159, 344);
    M(0x1D90, 0xFF804020u);
    M(0x1D94, 0xF0);
    sm_surface(0x00000128u, c, 2560, 0x03F00000u, 2560, 640, 480);
    sm_quad(400, 0, 640, 100, 0.0f, SM_RED, 0, 0);
    b->sync_guest(c, 2560, 640, 480);
    kept = sm_px(c, 2560, 80, 200);
    seeded = sm_px(c, 2560, 300, 400);
    drawn = sm_px(c, 2560, 500, 50);
    return sm_say(who, "HDR, 159x344 grown to 640x480", kept == 0xFF804020u && seeded == SM_PAT
                  && drawn == SM_RED, kept, seeded, drawn);
}

/* Case: an off-screen picture drawn once and then only sampled, across a
 * switch of HDR in the menu (hdr_ab switches every two flips). */
static int sm_hdr_offscreen(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t pic = 0x01400000u;
    const int was = nv2a_texrep_hdr();
    uint32_t got;
    int i;
    sm_fill32(pic, 64 * 64, 0xFF00FF00u);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, pic, 256, 0x03F00000u, 256, 64, 64);
    M(0x1D90, SM_RED);
    M(0x1D94, 0xF0);
    for (i = 0; i < 4 && nv2a_texrep_hdr() == was; i++) {
        sm_surface(0x00000128u, BUF1, 2560, 0x03F00000u, 2560, 640, 480);
        M(0x1D90, 0xFF000000u);
        M(0x1D94, 0xF0);
        sm_flip();
    }
    got = sample_rtt(b, pic);
    return sm_say(who, "off-screen picture across an HDR switch",
                  nv2a_texrep_hdr() != was && got == SM_RED, got, (uint32_t)was, 0);
}

/* Case: a 16-bit surface drawn through a clip narrower than it is: w pixels
 * of a 5:6:5 surface of `pitch` bytes written back as 5:6:5, the rest of each
 * row as it was. */
static int sm_narrow_clip(const struct nv2a_pb_backend *b, const char *who, uint32_t c, uint32_t w,
                          uint32_t pitch)
{
    char what[64];
    uint32_t x, y, bad = 0, over = 0;
    memset(guest(c), 0x55, pitch * 64u);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000123u, c, pitch, 0x03F00000u, pitch, w, 64);
    sm_quad(0, 0, (float)w, 64, 0.0f, SM_RED, 0, 0);
    b->sync_guest(c, pitch, w, 64);
    for (y = 0; y < 64; y++)
        for (x = 0; x < pitch / 2u; x++) {
            uint16_t v;
            memcpy(&v, guest(c) + y * pitch + x * 2u, 2);
            if (x < w)
                bad += v != 0xF800u;
            else
                over += v != 0x5555u;
        }
    snprintf(what, sizeof what, "R5G6B5, pitch %u, %u wide (wrong, overwritten)", pitch, w);
    return sm_say(who, what, !bad && !over, bad, over, 0);
}

/* Case: a 16-bit surface the title's CPU filled (a loading picture), the GPU
 * drawing a small quad over it: every pixel round the quad is what the CPU
 * wrote. `code` SET_SURFACE_FORMAT's colour; 64x64, linear or swizzled. */
static int sm_seed16(const struct nv2a_pb_backend *b, const char *who, uint32_t c, uint32_t code,
                     int swz, unsigned scale)
{
    char what[64];
    uint32_t x, y, bad = 0, first = 0, drawn = 0, mx = 0, my = 0;
    const uint16_t want = nv2a_px16_pack(code, SM_RED);
    if (swz)
        xbox_swizzle_masks(64, 64, &mx, &my);
#define SM_AT(x_, y_) (guest(c) + 2u * (swz ? (swizzle_deposit((x_), mx) | swizzle_deposit((y_), my)) \
                                            : (y_) * 64u + (x_)))
#define SM_PIC(x_, y_) ((uint16_t)(((((x_) * 1031u + (y_) * 5003u + 77u) & (code == 1 ? 0x7FFFu : 0xFFFFu)) \
                                   | (code == 2 ? 0x8000u : 0u))))
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            uint16_t v = SM_PIC(x, y);
            memcpy(SM_AT(x, y), &v, 2);
        }
    sm_scale(scale, 0, 0);
    nv2a_pb_set_backend(b);
    sm_surface((swz ? 0x06060220u : 0x00000120u) | code, c, 128, 0x03F00000u, 256, 64, 64);
    sm_quad(16, 16, 32, 32, 0.0f, SM_RED, 0, 0);
    b->sync_guest(c, 128, 64, 64);
    for (y = 0; y < 64; y++)
        for (x = 0; x < 64; x++) {
            const int in = x >= 16 && x < 32 && y >= 16 && y < 32;
            uint16_t v;
            memcpy(&v, SM_AT(x, y), 2);
            if (in)
                drawn += v == want;
            else if (v != SM_PIC(x, y) && !bad++)
                first = (uint32_t)SM_PIC(x, y) << 16 | v;
        }
#undef SM_AT
#undef SM_PIC
    sm_scale(1, 0, 0);
    snprintf(what, sizeof what, "16-bit code %X%s at %ux (wrong, first, drawn)", code,
             swz ? " swizzled" : "", scale);
    return sm_say(who, what, !bad && drawn == 256, bad, first, drawn);
}

/* Stage 0 a linear texture, and combiners whose result is its texel, alpha
 * and all; sm_untex ends it. */
static void sm_tex(uint32_t off, uint32_t color, uint32_t w, uint32_t h, uint32_t pitch)
{
    M(0x1B00, off);
    M(0x1B04, (1u << 16) | (color << 8) | (2u << 4) | (1u << 3) | 2u);
    M(0x1B08, 0x00030303u);
    M(0x1B0C, 0x40000000u);
    M(0x1B10, pitch << 16);
    M(0x1B14, 0x01010000u);
    M(0x1B1C, (w << 16) | h);
    M(0x1E70, 1u);                         /* stage 0 PROJECT2D */
    M(0x1E60, 1);
    M(0x0AC0, 0x08200000u);                /* spare0 = t0 */
    M(0x0260, 0x18200000u);
    M(0x1E40, 0x000000C0u);
    M(0x0AA0, 0x000000C0u);
    M(0x0288, 0x0000000Cu);
    M(0x028C, 0x00001C00u);
}

static void sm_untex(void)
{
    M(0x1B0C, 0);
    M(0x1E70, 0);
    M(0x1E60, 0);
}

/* Case: a target whose alpha is 0 sampled as X8R8G8B8 while it is drawn into:
 * the texture's alpha reads 1. */
static int sm_self_x8(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t c = 0x02200000u;
    uint32_t in, out;
    sm_fill32(c, 64 * 64, 0);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, c, 256, 0x03F00000u, 256, 64, 64);
    M(0x1D90, 0x00FF0000u);
    M(0x1D94, 0xF0);
    sm_tex(c, 0x1Eu, 64, 64, 256);
    sm_quad(32, 0, 64, 64, 0.0f, 0xFFFFFFFFu, 64.0f, 64.0f);
    sm_untex();
    b->sync_guest(c, 256, 64, 64);
    out = sm_px(c, 256, 16, 32);
    in = sm_px(c, 256, 48, 32);
    return sm_say(who, "X8R8G8B8 over the target drawn", out == 0x00FF0000u && in == SM_RED,
                  out, in, 0);
}

/* Case: render.scale 2, a 256x256 G8B8 target read into a 128x128 one (which
 * reads a title-size copy, BO-178): red and blue its low byte, green and
 * alpha its high one, as at 1x. */
static int sm_g8b8_reduce(const struct nv2a_pb_backend *b, const char *who, unsigned scale)
{
    const uint32_t c = 0x02300000u + 0x100000u * scale, d = c + 0x80000u;
    char what[48];
    uint32_t got;
    memset(guest(c), 0, 256u * 512u);
    sm_fill32(d, 128 * 128, 0);
    sm_scale(scale, 0, 0);
    nv2a_pb_set_backend(b);
    sm_surface(0x0000012Au, c, 512, 0x03F00000u, 1024, 256, 256);
    sm_quad(0, 0, 256, 256, 0.0f, 0xFF112233u, 0, 0);
    sm_surface(0x00000128u, d, 512, 0x03F00000u, 512, 128, 128);
    sm_tex(c, 0x17u, 256, 256, 512);
    sm_quad(0, 0, 128, 128, 0.0f, 0xFFFFFFFFu, 256.0f, 256.0f);
    sm_untex();
    b->sync_guest(d, 512, 128, 128);
    got = sm_px(d, 512, 64, 64);
    sm_scale(1, 0, 0);
    snprintf(what, sizeof what, "G8B8 256x256 into 128x128 at %ux", scale);
    return sm_say(who, what, got == 0x22332233u, got, 0, 0);
}

/* Case: a drawn A8R8G8B8 target read as the 32-bit formats that name its bytes
 * in another order, from another target and from itself; and a 16-bit one read
 * as 32-bit texels, two pixels each. */
static int sm_order(const struct nv2a_pb_backend *b, const char *who, int self)
{
    static const uint32_t fmt[3] = { 0x3F, 0x40, 0x41 },
                          want[3] = { 0x80302010u, 0x30201080u, 0x30801020u };
    static const char *const name[3] = { "A8B8G8R8", "B8G8R8A8", "R8G8B8A8" };
    uint32_t c = 0x02700000u + (self ? 0x40000u : 0u), got;
    char what[64];
    int f = 0, i;
    nv2a_pb_set_backend(b);
    for (i = 0; i < 3; i++, c += 0x8000u) {
        const uint32_t d = self ? c : c + 0x4000u;
        sm_surface(0x00000128u, c, 256, 0x03F00000u, 256, 64, 64);
        M(0x1D90, 0x80102030u);
        M(0x1D94, 0xF0);
        sm_surface(0x00000128u, d, 256, 0x03F00000u, 256, 64, 64);
        sm_tex(c, fmt[i], 64, 64, 256);
        sm_quad(32, 0, 64, 64, 0.0f, 0xFFFFFFFFu, 64.0f, 64.0f);
        sm_untex();
        b->sync_guest(d, 256, 64, 64);
        got = sm_px(d, 256, 48, 32);
        snprintf(what, sizeof what, "%s over %s", name[i], self ? "the target drawn" : "a target");
        f += sm_say(who, what, got == want[i], got, want[i], 0);
    }
    return f;
}

static int sm_two_in_one(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t c = 0x027C0000u, d = 0x027D0000u;
    uint32_t got;
    nv2a_pb_set_backend(b);
    sm_surface(0x00000123u, c, 128, 0x03F00000u, 256, 64, 64);
    sm_quad(0, 0, 64, 64, 0.0f, SM_RED, 0, 0);
    sm_surface(0x00000128u, d, 256, 0x03F00000u, 256, 64, 64);
    sm_tex(c, 0x12u, 32, 64, 128);
    sm_quad(0, 0, 64, 64, 0.0f, 0xFFFFFFFFu, 32.0f, 64.0f);
    sm_untex();
    b->sync_guest(d, 256, 64, 64);
    got = sm_px(d, 256, 32, 32);
    return sm_say(who, "R5G6B5 target as A8R8G8B8", got == 0xF800F800u, got, 0, 0);
}

/* Case: the 2D engine copies a picture into the bound depth buffer in the flip
 * it was cleared in. Before the copy the bytes round it are the depths
 * drawn; after it the next draw tests against the copied ones. */
static int sm_blit_depth(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t c = 0x02800000u, z = 0x02810000u;
    uint32_t held, left, right;
    sm_fill32(c, 64 * 64, 0);
    sm_fill32(z, 64 * 64, 0);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, c, 256, z, 256, 64, 64);
    M(0x1D8C, 0x10000000u);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);
    M(0x030C, 1);
    M(0x0354, 0x201);                      /* LESS */
    b->guest_write(z, 64u * 256u, 0);
    held = sm_px(z, 256, 32, 32);
    sm_zfill(z, 64, 64);
    b->guest_write(z, 64u * 256u, 1);
    sm_quad(0, 0, 64, 64, SM_ZMID, SM_RED, 0, 0);
    M(0x030C, 0);
    b->sync_guest(c, 256, 64, 64);
    left = sm_px(c, 256, 16, 32);
    right = sm_px(c, 256, 48, 32);
    return sm_say(who, "2D copy into the depth buffer", held == 0x10000000u
                  && left == 0xFF000000u && right == SM_RED, held, left, right);
}

/* Case: a depth buffer's address and size used again with another layout: Z24S8
 * cleared, then read as Z16 (each word two depths, the even columns far, the
 * odd near), linear; then Z16 bytes the CPU wrote after a flip. */
static int sm_relayout(const struct nv2a_pb_backend *b, const char *who, int cpu)
{
    const uint32_t c = 0x02900000u + 0x20000u * (uint32_t)cpu, z = c + 0x10000u;
    uint32_t vis, hid, x, y;
    sm_fill32(c, 64 * 64, 0);
    sm_fill32(z, 64 * 64, 0);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, c, 256, z, 256, 64, 64);
    M(0x1D8C, 0x4000C000u);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);
    if (cpu) {
        sm_flip();
        for (y = 0; y < 64; y++)
            for (x = 0; x < 64; x++) {
                uint16_t v = x < 32 ? 0x4000u : 0xC000u;
                memcpy(guest(z) + (y * 64u + x) * 2u, &v, 2);
            }
    }
    sm_surface(0x00000118u, c, 256, z, 128, 64, 64);
    M(0x030C, 1);
    M(0x0354, 0x201);                      /* LESS */
    M(0x035C, 0);
    sm_quad(0, 0, 64, 64, (float)0x8000, SM_RED, 0, 0);
    M(0x030C, 0);
    M(0x035C, 1);
    b->sync_guest(c, 256, 64, 64);
    vis = sm_px(c, 256, cpu ? 48 : 32, 20);
    hid = sm_px(c, 256, cpu ? 16 : 33, 20);
    return sm_say(who, cpu ? "Z24S8 buffer as Z16, written by the CPU" : "Z24S8 buffer read as Z16",
                  vis == SM_RED && hid == 0xFF000000u, vis, hid, 0);
}

/* Case: Z24S8 cleared, then its first half used as Z16 and a picture drawn once
 * in the half that is free now: by the draw that brings the Z16 in, or
 * (`before`) by one without depth just before it. The old depths' write to
 * memory is not a rewrite by the title: the picture is still there a flip
 * later. */
static int sm_relayout_tail(const struct nv2a_pb_backend *b, const char *who, int before)
{
    const uint32_t c = 0x02940000u + 0x20000u * (uint32_t)before, z = c + 0x10000u,
                   pic = z + 0x2000u, d = 0x029D0000u + 0x10000u * (uint32_t)before;
    uint32_t got;
    sm_fill32(c, 64 * 64, 0);
    sm_fill32(z, 2 * 64 * 64, 0);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, c, 256, z, 256, 64, 64);
    M(0x1D8C, 0xC000C000u);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);
    if (before) {
        sm_surface(0x00000118u, pic, 256, z, 128, 64, 64);
        sm_quad(0, 0, 64, 64, 0.0f, SM_RED, 0, 0);
    }
    sm_surface(0x00000118u, before ? c : pic, 256, z, 128, 64, 64);
    M(0x030C, 1);
    M(0x0354, 0x207);                      /* ALWAYS */
    M(0x035C, 0);
    sm_quad(0, 0, 64, 64, (float)0x8000, SM_RED, 0, 0);
    M(0x030C, 0);
    M(0x035C, 1);
    sm_flip();
    sm_surface(0x00000128u, d, 256, 0x03F00000u, 256, 64, 64);
    sm_tex(pic, 0x12u, 64, 64, 256);
    sm_quad(0, 0, 64, 64, 0.0f, 0xFFFFFFFFu, 64.0f, 64.0f);
    sm_untex();
    b->sync_guest(d, 256, 64, 64);
    got = sm_px(d, 256, 32, 16);           /* a row the old depths were written over */
    return sm_say(who, before ? "picture drawn in the freed half, then the Z16 used"
                              : "picture drawn in the freed half with the Z16",
                  got == SM_RED, got, 0, 0);
}

/* Case: a Z16 buffer cleared (depth alone: it has no stencil) where a Z24S8 one
 * was: the old depths are not read back for it, and the clear's depth is the
 * one tested against. */
static int sm_relayout_clear(const struct nv2a_pb_backend *b, const char *who)
{
    const uint32_t c = 0x02980000u, z = c + 0x10000u;
    uint32_t held, vis, hid;
    sm_fill32(c, 64 * 64, 0);
    sm_fill32(z, 64 * 64, 0);
    nv2a_pb_set_backend(b);
    sm_surface(0x00000128u, c, 256, z, 256, 64, 64);
    M(0x1D8C, 0x10001000u);
    M(0x1D90, 0xFF000000u);
    M(0x1D94, 0xF3);
    sm_surface(0x00000118u, c, 256, z, 128, 64, 64);
    M(0x1D8C, 0x8000u);
    M(0x1D94, 0x01);
    held = sm_px(z, 128, 0, 0);
    M(0x030C, 1);
    M(0x0354, 0x201);                      /* LESS */
    M(0x035C, 0);
    sm_quad(0, 0, 32, 64, (float)0x4000, SM_RED, 0, 0);
    sm_quad(32, 0, 64, 64, (float)0xC000, SM_RED, 0, 0);
    M(0x030C, 0);
    M(0x035C, 1);
    b->sync_guest(c, 256, 64, 64);
    vis = sm_px(c, 256, 16, 32);
    hid = sm_px(c, 256, 48, 32);
    return sm_say(who, "Z24S8 buffer cleared as Z16, no read-back", held == 0 && vis == SM_RED
                  && hid == 0xFF000000u, held, vis, hid);
}

static int surfmem_cases(const struct nv2a_pb_backend *b, const char *who, int vulkan)
{
    int f = 0;
    f += sm_grow_readback(b, who);         /* first: see there */
    if (vulkan) {                          /* its staging ring */
        f += sm_ring_full(b, who);
        f += sm_huge_seed(b, who);
    }
    f += sm_exact_height(b, who, 0x01F00000u);
    f += sm_narrow_clip(b, who, 0x02040000u, 320, 1280);
    f += sm_narrow_clip(b, who, 0x02060000u, 40, 128);   /* a ratio of 3: nothing was written */
    {
        static const uint32_t code[4] = { 0x1, 0x2, 0x3, 0xA };
        uint32_t k;
        for (k = 0; k < 16; k++)
            f += sm_seed16(b, who, 0x02070000u + 0x2000u * k, code[k & 3u], (k & 4u) != 0,
                           (k & 8u) ? 2u : 1u);
    }
    f += sm_self_x8(b, who);
    f += sm_g8b8_reduce(b, who, 1);
    f += sm_g8b8_reduce(b, who, 2);
    f += sm_order(b, who, 0);
    f += sm_order(b, who, 1);
    f += sm_two_in_one(b, who);
    f += sm_blit_depth(b, who);
    f += sm_relayout(b, who, 0);
    f += sm_relayout(b, who, 1);
    f += sm_relayout_tail(b, who, 0);
    f += sm_relayout_tail(b, who, 1);
    f += sm_relayout_clear(b, who);
    nv2a_pb_set_backend(NULL);
    return f;
}

/* With HDR on (hdr=1, hdr_ab=2: on in flips 0 and 1): the Vulkan backend. */
static int surfhdr_cases(const struct nv2a_pb_backend *b, const char *who)
{
    int f = 0;
    f += sm_hdr_grow(b, who);
    f += sm_exact_height(b, who, 0x01200000u);
    f += sm_hdr_offscreen(b, who);
    nv2a_pb_set_backend(NULL);
    return f;
}

/**
 * hdr_present: what fb_present_vulkan.c shows, slot to swapchain format, with
 * no window: a guest-bytes frame uploaded into a slot (fbv_upload), then the
 * post passes (post_run) for an HDR10 and for an SDR window, read back. In
 * HDR10 every expected value is computed here from the levels (paper white
 * and HUD, nits) with ST 2084 and BT.2020's own numbers.
 *
 * The presenter is compiled in (the library's copy is then not linked), its
 * video overlay (xbox_PvideoFrame) replaced by the test's.
 */
#include "kernel/xbox_pvideo.h"
static int test_PvideoFrame(struct xbox_pvideo_frame *f);
#define xbox_PvideoFrame test_PvideoFrame
#include "../../src/video/fb_present_vulkan.c"
#undef xbox_PvideoFrame

/* The kernel's hooks into generated code, which a test has none of. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define FW 64u
#define FH 48u

static struct xbox_pvideo_frame s_film;
static int s_film_on;
static uint8_t s_yuy2[32 * 16 * 2];
static int s_failures;

static int test_PvideoFrame(struct xbox_pvideo_frame *f)
{
    if (s_film_on)
        *f = s_film;
    return s_film_on;
}

/* A8R8G8B8 to the 10-bit PQ pixel at `nits` for white (gamma 2.2). */
static uint32_t pq_of(uint32_t argb, double nits)
{
    static const double m[3][3] = { { 0.6274, 0.3293, 0.0433 }, { 0.0691, 0.9195, 0.0114 },
                                    { 0.0164, 0.0880, 0.8956 } };
    double l[3], v;
    uint32_t o = 0;
    int i;
    for (i = 0; i < 3; i++)
        l[i] = pow((double)((argb >> (16 - 8 * i)) & 255) / 255.0, 2.2) * nits / 10000.0;
    for (i = 0; i < 3; i++) {
        v = pow(m[i][0] * l[0] + m[i][1] * l[1] + m[i][2] * l[2], 0.1593017578125);
        v = pow((0.8359375 + 18.8515625 * v) / (1.0 + 18.6875 * v), 78.84375);
        o |= (uint32_t)(v * 1023.0 + 0.5) << (10 * i);
    }
    return o;
}

static void want(const char *what, uint32_t got, uint32_t exp, int hdr, int tol)
{
    int i, bad = 0, bits = hdr ? 10 : 8, mask = (1 << bits) - 1;
    for (i = 0; i < 3; i++)
        if (abs((int)((got >> (bits * i)) & mask) - (int)((exp >> (bits * i)) & mask)) > tol)
            bad = 1;
    s_failures += bad;
    fprintf(stderr, "[hdr-present] %-62s 0x%08X want 0x%08X %s\n", what, got & 0x3FFFFFFFu,
            exp & 0x3FFFFFFFu, bad ? "FAIL" : "PASS");
}

/* Slot 0 as a window that takes PQ (enc) or sRGB shows it: *in a pixel under
 * the film's rectangle, *out one beside it. 0: nothing to show. */
static int show(int enc, uint32_t *in, uint32_t *out)
{
    static struct nvk_buffer b;
    VkCommandBufferBeginInfo bi;
    VkBufferImageCopy bc;
    VkSubmitInfo si;
    VkImage src;
    VkImageLayout lay;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    int ok;

    if (!b.buf && !nvk_buffer_new(&b, FW * FH * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                  | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0))
        exit(1);
    vkResetCommandBuffer(s_cb[0], 0);
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(s_cb[0], &bi);
    s_pp_frame_w = FW;
    s_pp_frame_h = FH;
    ok = post_run(s_cb[0], 0, enc, &src, &lay, &fmt);
    if (ok) {
        if (fmt != (enc ? HDR_SLOT_FMT : VK_FORMAT_B8G8R8A8_UNORM)) {
            fprintf(stderr, "[hdr-present] an image of format %d for %s FAIL\n", (int)fmt,
                    enc ? "an HDR10 window" : "an SDR one");
            s_failures++;
        }
        memset(&bc, 0, sizeof bc);
        bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bc.imageSubresource.layerCount = 1;
        bc.imageExtent.width = FW;
        bc.imageExtent.height = FH;
        bc.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(s_cb[0], src, lay, b.buf, 1, &bc);
    }
    vkEndCommandBuffer(s_cb[0]);
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = s_cb;
    nvk_queue_lock();
    vkQueueSubmit(C->queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(C->queue);
    nvk_queue_unlock();
    *in = ((uint32_t *)b.map)[24 * FW + 32];
    *out = ((uint32_t *)b.map)[4 * FW + 4];
    return ok;
}

static void frame(int hdr, uint32_t argb)
{
    static uint32_t px[FW * FH];
    uint32_t i;
    nv2a_host_set_hdr(hdr);
    for (i = 0; i < FW * FH; i++)
        px[i] = argb;
    if (!fbv_upload(0, (const uint8_t *)px, FW, FH, FW * 4u, 4u)) {
        fprintf(stderr, "[hdr-present] upload FAIL\n");
        exit(1);
    }
}

static void ramp_set(int halve)
{
    uint8_t r[768];
    int i;
    for (i = 0; i < 768; i++)
        r[i] = (uint8_t)((i & 255) >> halve);
    xbox_GammaSetRamp(r);
}

int main(void)
{
    static VkCommandPool pool, up;
    VkCommandPoolCreateInfo cp;
    VkCommandBufferAllocateInfo ai;
    VkFenceCreateInfo fi;
    char err[256] = "";
    uint8_t rgb[3];
    uint32_t in, out, film, i;
    const double paper = 200.0, hud = 100.0;

    setvbuf(stderr, NULL, _IONBF, 0);
    recomp_env_set(RENV_HDR, "1");      /* no display to ask */
    C = nvk_core_init(NULL, 0, NULL, NULL, err, sizeof err);
    if (!C) {
        fprintf(stderr, "[hdr-present] no Vulkan device (%s): skipped\n", err);
        return 77;
    }
    memset(&cp, 0, sizeof cp);
    cp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cp.queueFamilyIndex = C->qfam;
    vkCreateCommandPool(C->dev, &cp, NULL, &pool);
    vkCreateCommandPool(C->dev, &cp, NULL, &up);
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = pool;
    ai.commandBufferCount = 2;
    vkAllocateCommandBuffers(C->dev, &ai, s_cb);
    ai.commandPool = up;
    ai.commandBufferCount = 1;
    vkAllocateCommandBuffers(C->dev, &ai, &s_up_cb);
    memset(&fi, 0, sizeof fi);
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    vkCreateFence(C->dev, &fi, NULL, &s_up_fence);

    nv2a_host_set_hdr_levels(0, 1000.0f, (float)paper, (float)hud);

    /* The film: one grey-orange, 32 x 16 pixels in the middle of the frame. */
    for (i = 0; i < sizeof s_yuy2; i += 4) {
        s_yuy2[i] = s_yuy2[i + 2] = 140;
        s_yuy2[i + 1] = 100;
        s_yuy2[i + 3] = 160;
    }
    s_film.seq = 1;
    s_film.in_w = s_film.out_w = 32;
    s_film.in_h = s_film.out_h = 16;
    s_film.size_in = 16u << 16 | 32u;
    s_film.pitch = 64;
    s_film.color = s_film.yuyv = 1;
    s_film.dsdx = s_film.dtdy = 1u << 20;
    s_film.out_x = s_film.out_y = 16;
    s_film.key = 0x102030u;
    s_film.host = s_yuy2;
    xbox_pvideo_rgb(&s_film, s_yuy2, 4, 4, rgb);
    film = (uint32_t)rgb[0] << 16 | (uint32_t)rgb[1] << 8 | rgb[2];

    /* The video overlay over an HDR frame. */
    s_film_on = 1;
    frame(1, 0xFF102030u);
    show(1, &in, &out);
    want("HDR: the film, no colour key", in, pq_of(film, hud), 1, 2);
    want("HDR: beside the film", out, pq_of(0x102030u, hud), 1, 2);
    s_film.key_on = 1;
    show(1, &in, &out);
    want("HDR: the film where the frame is the key", in, pq_of(film, hud), 1, 2);
    frame(1, 0xFF405060u);
    show(1, &in, &out);
    want("HDR: the frame where it is not the key", in, pq_of(0x405060u, hud), 1, 2);
    frame(0, 0xFF102030u);
    show(0, &in, &out);
    want("SDR: the film where the frame is the key", in, film, 0, 1);
    want("SDR: beside the film", out, 0x102030u, 0, 0);

    /* HDR switched with the title paused: the frame there is of the other kind. */
    show(1, &in, &out);
    want("SDR frame, HDR10 window: the film", in, pq_of(film, hud), 1, 2);
    s_film_on = 0;
    show(1, &in, &out);
    want("SDR frame, HDR10 window: white at the paper white", out, pq_of(0x102030u, paper), 1, 2);
    frame(1, 0xFF80C0FFu);
    show(1, &in, &out);
    want("HDR frame, HDR10 window: as it is", out, pq_of(0x80C0FFu, hud), 1, 2);
    nv2a_host_set_hdr_levels(0, 1000.0f, (float)paper, (float)paper);
    frame(1, 0xFF80C0FFu);
    show(0, &in, &out);
    want("HDR frame, SDR window: the title's own colour", out, 0x80C0FFu, 0, 2);
    nv2a_host_set_hdr_levels(0, 1000.0f, (float)paper, (float)hud);

    /* The title's gamma ramp: every code halved. */
    ramp_set(1);
    frame(1, 0xFF8040C0u);
    show(1, &in, &out);
    want("HDR: guest bytes through the gamma ramp", out, pq_of(0x402060u, hud), 1, 2);
    frame(0, 0xFF8040C0u);
    show(0, &in, &out);
    want("SDR: the frame through the gamma ramp", out, 0x402060u, 0, 0);
    show(1, &in, &out);
    want("SDR frame, HDR10 window: through the ramp, once", out, pq_of(0x402060u, paper), 1, 2);
    ramp_set(0);
    frame(1, 0xFF8040C0u);
    show(1, &in, &out);
    want("HDR: an identity ramp", out, pq_of(0x8040C0u, hud), 1, 2);

    fprintf(stderr, "[hdr-present] %s\n", s_failures ? "FAIL" : "PASS");
    return s_failures ? 1 : 0;
}

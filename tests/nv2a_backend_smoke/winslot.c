/**
 * winslot: the backends' hand-off to the window's back slot, without a
 * window. The linker gives the backends these stand-ins for fb_present_sdl.c's
 * functions (--wrap), so every slot taken (BackTexture) can be counted against
 * what gave it back (PublishTexture, or DropTexture when no frame went into
 * it): a slot kept leaves the close path waiting for a present that never ends.
 *
 * With HDR (argument "winslot hdr"): the 10-bit slot, and the title's gamma
 * ramp in it (xbox_gamma.h): the frame through a ramp that halves every code
 * is the frame of the halved colour.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_pb_state.h"
#include "nv2a_vk_core.h"
#include "xbox_gamma.h"

int   __real_xbox_FramebufferWindowRunning(void);
int   __real_xbox_FramebufferWindowVulkan(void);
void *__real_xbox_FramebufferWindowBackTexture(uint32_t w, uint32_t h);
void  __real_xbox_FramebufferWindowPublishTexture(void);
void  __real_xbox_FramebufferWindowDropTexture(void);

static int s_on, s_taken, s_published, s_dropped;
static VkFormat s_fmt;
static struct nvk_image s_im;

int __wrap_xbox_FramebufferWindowRunning(void)
{
    return s_on ? 1 : __real_xbox_FramebufferWindowRunning();
}
int __wrap_xbox_FramebufferWindowVulkan(void)
{
    return s_on ? 1 : __real_xbox_FramebufferWindowVulkan();
}
void *__wrap_xbox_FramebufferWindowBackTexture(uint32_t w, uint32_t h)
{
    if (!s_on)
        return __real_xbox_FramebufferWindowBackTexture(w, h);
    if (s_im.img && (s_im.format != s_fmt || s_im.w != w || s_im.h != h)) {
        nvk_queue_lock();
        vkQueueWaitIdle(nvk_core_get()->queue);
        nvk_queue_unlock();
        nvk_image_free(&s_im);
    }
    if (!s_im.img && !nvk_image_new(&s_im, s_fmt, w, h, 1,
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
                                    | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                    VK_IMAGE_ASPECT_COLOR_BIT))
        return NULL;
    s_taken++;
    return &s_im;
}
void __wrap_xbox_FramebufferWindowPublishTexture(void)
{
    if (s_on)
        s_published++;
    else
        __real_xbox_FramebufferWindowPublishTexture();
}
void __wrap_xbox_FramebufferWindowDropTexture(void)
{
    if (s_on)
        s_dropped++;
    else
        __real_xbox_FramebufferWindowDropTexture();
}

/* Before the backend starts: it asks once whether the window is Vulkan's. */
void winslot_on(void)
{
    s_on = 1;
}

/* The slot's pixel in its middle. */
static uint32_t slot_px(void)
{
    const struct nvk_core *c = nvk_core_get();
    struct nvk_buffer b;
    VkCommandPoolCreateInfo pi;
    VkCommandBufferAllocateInfo ai;
    VkCommandBufferBeginInfo bi;
    VkBufferImageCopy bc;
    VkSubmitInfo si;
    VkCommandPool pool;
    VkCommandBuffer cb;
    uint32_t v = 0;

    memset(&b, 0, sizeof b);
    if (!s_im.img || s_im.layout == VK_IMAGE_LAYOUT_UNDEFINED || !nvk_buffer_new(&b, 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0))
        return 0;
    memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pi.queueFamilyIndex = c->qfam;
    vkCreateCommandPool(c->dev, &pi, NULL, &pool);
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    vkAllocateCommandBuffers(c->dev, &ai, &cb);
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(cb, &bi);
    nvk_image_barrier(cb, s_im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL,
                      VK_IMAGE_LAYOUT_GENERAL);
    memset(&bc, 0, sizeof bc);
    bc.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bc.imageSubresource.layerCount = 1;
    bc.imageOffset.x = (int32_t)s_im.w / 2;
    bc.imageOffset.y = (int32_t)s_im.h / 2;
    bc.imageExtent.width = bc.imageExtent.height = bc.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cb, s_im.img, VK_IMAGE_LAYOUT_GENERAL, b.buf, 1, &bc);
    vkEndCommandBuffer(cb);
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    nvk_queue_lock();
    vkQueueSubmit(c->queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(c->queue);
    nvk_queue_unlock();
    memcpy(&v, b.map, 4);
    vkDestroyCommandPool(c->dev, pool, NULL);
    nvk_buffer_free(&b);
    return v;
}

static int near10(uint32_t a, uint32_t b)
{
    int s;
    for (s = 0; s < 30; s += 10)
        if (abs((int)((a >> s) & 1023) - (int)((b >> s) & 1023)) > 1)
            return 0;
    return 1;
}

static int say(int ok, const char *name, const char *what)
{
    fprintf(stderr, "[backend-smoke] winslot %s: %-52s %s (taken %d, published %d, dropped %d)\n",
            name, what, ok ? "PASS" : "FAIL", s_taken, s_published, s_dropped);
    return !ok;
}

/* `frame` clears the back buffer to a colour and flips. */
int winslot_case(const struct nv2a_pb_backend *b, const char *name, int hdr,
                 void (*frame)(uint32_t argb))
{
    const VkFormat pq = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    uint8_t ramp[768];
    uint32_t half, px;
    int i, f = 0;

    nv2a_pb_set_backend(b);
    s_fmt = hdr ? pq : VK_FORMAT_B8G8R8A8_UNORM;
    s_taken = s_published = s_dropped = 0;
    for (i = 0; i < 3; i++)
        frame(0xFF402060u);
    f += say(s_taken == 3 && s_published == 3 && !s_dropped, name, "a slot of its format is published");
    half = slot_px();

    s_fmt = hdr ? VK_FORMAT_B8G8R8A8_UNORM : pq;
    s_taken = s_published = s_dropped = 0;
    for (i = 0; i < 3; i++)
        frame(0xFF402060u);
    f += say(s_taken == 3 && !s_published && s_dropped == 3, name, "one of the other format is given back");

    if (hdr) {
        s_fmt = pq;
        for (i = 0; i < 768; i++)
            ramp[i] = (uint8_t)((i & 255) / 2);
        xbox_GammaSetRamp(ramp);
        frame(0xFF8040C0u);
        px = slot_px();
        fprintf(stderr, "[backend-smoke] winslot %s: 0x%08X through the ramp, 0x%08X the halved"
                " colour\n", name, px, half);
        f += say(near10(px, half), name, "the title's gamma ramp is in the HDR frame");
        for (i = 0; i < 768; i++)
            ramp[i] = (uint8_t)(i & 255);
        xbox_GammaSetRamp(ramp);
        frame(0xFF402060u);
        f += say(slot_px() == half, name, "an identity ramp changes nothing");
    }
    nv2a_pb_set_backend(NULL);
    return f;
}

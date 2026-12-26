/*
 * nvr_backend.c - the native Vulkan renderer (ANTBOX.md, "Native Vulkan
 * renderer"), RECOMP_PB_BACKEND=native.
 *
 * Slice 2a (draws): vertex programs and pre-transformed vertices through the
 * shared GLSL generators (d3d8_vsh_glsl.c, d3d8_combiners_glsl.c, the
 * old backend's shader ABI: three dynamic uniform buffers in set 0, four
 * texture stages in set 1), pipelines for dynamic rendering keyed on what
 * they fix, vertices gathered into a per-frame ring (as the old backend
 * does, for now), textures decoded on the CPU by the shared decoders
 * (texture replacement and the mip cut-out included, as the old backend)
 * and cached by address and layout, checked once a flip by a hash of their
 * bytes. A texture over a target drawn since its last write-back has the
 * target written back first, unless it can be sampled in place: a texture
 * whose bytes and layout are a target's reads the target's image (a copy of
 * it when that is the target being drawn). Depth
 * and stencil: a buffer per zeta surface and size, attached to its target's
 * passes; a surface with no colour draws into a scratch image.
 *
 * Slice 1: render targets on the GPU, clears, flips and read-back. A target
 * is a BGRA8 image at render.scale, made the first time a surface is drawn
 * or cleared and seeded from the guest bytes under it; a clear covers the
 * box every path uses (nv2a_clear_box); a flip submits the frame's command
 * buffer (two in flight); guest memory and the replay's pictures are read
 * back from the image when asked (sync_guest, nvr_host_pixels). Draws are
 * counted and not drawn yet: they come next, through the shared shader
 * translators and guest memory imported as a Vulkan buffer.
 *
 * Its own files, so takedawn's changes to nv2a_pb_vulkan.c merge as they
 * are; the device is nv2a_vk_core's (one per process, the window's when
 * there is one).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <pthread.h>

#include "nv2a_vk_core.h"
#include "nv2a_vk_glsl.h"
#include "d3d8_glsl.h"
#include "d3d8_vsh_parse.h"
#include "d3d8_combiners_parse.h"
#include "nv2a_pb_state.h"
#include "nv2a_backend_common.h"
#include "nvr/nvr_capture.h"
#include "nv2a_texrep.h"
#include "d3d8_swizzle.h"
#include "nv2a_texmip.h"
#include "nv2a_texscale.h"
#include "nv2a_pcache.h"
#include "nvr/nvr_backend.h"
#include "platform/recomp_env.h"
#include "platform/recomp_exit_hook.h"
#include "platform/timeline_trace.h"   /* RECOMP_TRACE=timeline */

extern int   xbox_FramebufferWindowRunning(void);
extern int   xbox_FramebufferWindowVulkan(void);
extern void *xbox_FramebufferWindowBackTexture(uint32_t w, uint32_t h);
extern void  xbox_FramebufferWindowPublishTexture(void);
extern void  xbox_FramebufferWindowDropTexture(void);
extern void  xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch);
extern void  xbox_FramebufferWindowPresent(uint32_t fb_va, uint32_t pitch);
extern void  xbox_FramebufferWindowPresentPixels(const void *px, uint32_t w, uint32_t h,
                                                uint32_t pitch, uint32_t bpp);

#define LOGP "[nvr] "
#define NVR_TARGETS 64
#define NVR_FRAMES  2

ptrdiff_t xbox_GetMemoryOffset(void);

typedef struct {
    uint32_t offset;            /* SET_SURFACE_COLOR_OFFSET as the title set it */
    uint32_t addr;              /* where its bytes are (nv2a_pb_dma_resolve) */
    uint32_t w, h, pitch, bpp;  /* guest size and layout */
    struct nvk_image im;        /* BGRA8, w * scale x h * scale */
    int      dirty;             /* drawn since guest memory last had it */
    uint64_t last_use;
    struct NvrDepth *dt;        /* the depth buffer its passes attach, or NULL */
    uint64_t gen;               /* the draw that last wrote it */
    uint64_t drew;              /* the same, but not for a draw that wrote only depth */
    int      scratch;           /* a depth-only pass's colour: no guest bytes */
    int      swz;               /* guest memory holds it swizzled */
    uint32_t cfmt;              /* SET_SURFACE_FORMAT's colour field, last drawn as */
    uint32_t sfmt;              /* all of SET_SURFACE_FORMAT, last drawn as (surface) */
    struct nv2a_rt_own own;     /* is the guest memory under it still its own */
    struct nvk_image gim;       /* BO-178: im area-averaged to w x h (rt_reduced) */
    uint64_t ggen;              /* the gen gim was made at */
    int      gopaque;           /* gim made with alpha 1 */
    VkImageView opaque, gb;     /* views: alpha read as 1; G8B8 as the console stores it */
    VkImageView ggb;            /* gim as gb reads im */
    VkImageView ord[3];         /* read as 32-bit formats of another channel order (order_view) */
} NvrTarget;

typedef struct NvrDepth {
    uint32_t zeta, w, h, zfmt;
    int      zfloat;            /* last cleared or drawn with float Z (NV2A_CONTROL0_Z_FLOAT) */
    uint64_t gen;               /* the draw that last wrote it */
    uint64_t drew;              /* s_gen when its depth or stencil was last written */
    VkImageView sview;          /* its depth aspect, for a shadow map's read */
    struct nvk_image im;
    int      fresh;             /* no pass has had it: its first one clears it */
    uint64_t last_use;
    /* surfsync (nv2a_pb_vulkan.c's dt_*): the zeta surface in guest memory
     * under it -- resolved address, bytes, layout -- whether its next load
     * takes those bytes, whether it was drawn since they were its own, and
     * their hash as of then. */
    uint32_t base, bytes, format, control0, pitch;
    int      seed, dirty;
    struct nv2a_rt_own own;
    /* RECOMP_DEBUG=wbuf_earlyz: it stores E (nv2a_wbuf_e) against clip max
     * ez_cm, from its last depth clear under a W state (dt_clear_depth). */
    int      ez;
    float    ez_cm;
} NvrDepth;

typedef struct {
    VkCommandBuffer cb;
    VkFence         fence;
    int             busy;       /* submitted, its fence not yet waited on */
    struct nvk_buffer stage;    /* seeds recorded in it */
    VkDeviceSize    stage_used;
    struct nvk_buffer ring[3];  /* NVR_RING_*: this frame's vertices, indices, constants */
    VkDeviceSize    ring_used[3];
    VkDescriptorSet set0;       /* the constants ring's three dynamic views */
    uint64_t serial;            /* the submit last made from it */
    VkDescriptorPool tpool;     /* this frame's texture sets, reset with it */
    struct nvk_image *garbage;  /* images retired while this frame recorded */
    int ngarbage, garbage_cap;
    VkImageView gviews[64];     /* and views of targets */
    int ngviews;
} NvrFrame;

enum { NVR_RING_VB, NVR_RING_IB, NVR_RING_UB };
static const VkDeviceSize s_ring_size[3] = { 32u << 20, 8u << 20, 8u << 20 };

static const struct nvk_core *C;
static VkDevice      s_dev;
static VkCommandPool s_pool;
static NvrFrame      s_frame[NVR_FRAMES];
static NvrDepth      s_dt[8];
static int           s_slot, s_rec, s_ready, s_failed;
static uint64_t      s_frame_id, s_frame_id_set;   /* frames begun; texture_set's memo's */
static NvrTarget     s_rt[NVR_TARGETS];
static uint64_t      s_tick;
static struct nvk_buffer s_rb;           /* read-back */
static uint64_t      s_clears, s_flips, s_seeds, s_readbacks, s_gen;

static NvrTarget *s_pass_rt;     /* the target the open rendering pass draws into */
static NvrDepth  *s_pass_dt;     /* and the depth buffer it attaches */
static void nvr_sync_target(NvrTarget *t);
static void pass_end(void);
static int pass_begin(NvrTarget *t);
static void retire_image(struct nvk_image *im);
static void view_garbage(VkImageView v);
static void occ_query_begin(void);
static void occ_init(void);
static void gpu_time_end(VkCommandBuffer cb);
static int draw_init_all(void);
static void occ_pass_end(void);
struct NvrOccQuery;
static struct NvrOccQuery *s_occ_q;  /* the query counting now, or NULL */
static int  s_occ_slot = -1;    /* the visibility query counting on the open pass */
static int  s_report_defer;     /* a report's counts are in this frame's commands */
static uint64_t s_next_serial = 1;   /* the submit being recorded */
static void target_own_reset(NvrTarget *t);
static int draw_init(void);

/* ---- the device and the frame's command buffer ------------------------- */

static int init(void)
{
    char err[256];
    int i;

    if (s_ready || s_failed)
        return s_ready;
    C = nvk_core_get();
    if (!C)
        C = nvk_core_init(NULL, 0, NULL, NULL, err, sizeof err);
    if (!C) {
        fprintf(stderr, LOGP "no Vulkan device: %s\n", err);
        s_failed = 1;
        return 0;
    }
    s_dev = C->dev;
    {
        VkCommandPoolCreateInfo pi;
        memset(&pi, 0, sizeof pi);
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = C->qfam;
        if (vkCreateCommandPool(s_dev, &pi, NULL, &s_pool) != VK_SUCCESS) {
            s_failed = 1;
            return 0;
        }
    }
    for (i = 0; i < NVR_FRAMES; i++) {
        VkCommandBufferAllocateInfo ai;
        VkFenceCreateInfo fi;
        memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = s_pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        memset(&fi, 0, sizeof fi);
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        {
            VkResult r1 = vkAllocateCommandBuffers(s_dev, &ai, &s_frame[i].cb);
            VkResult r2 = vkCreateFence(s_dev, &fi, NULL, &s_frame[i].fence);
            if (r1 != VK_SUCCESS || r2 != VK_SUCCESS) {
                fprintf(stderr, LOGP "command buffer %s, fence %s\n", nvk_result_str(r1),
                        nvk_result_str(r2));
                s_failed = 1;
                return 0;
            }
        }
    }
    if (!draw_init_all()) {
        s_failed = 1;
        return 0;
    }
    fprintf(stderr, LOGP "native renderer on %s\n", C->name);
    occ_init();
    s_ready = 1;
    return 1;
}

/* ---- GPU time a flip, for RECOMP_TRACE=frametime's gpu_ms (the benchmark) ----
 *
 * A timestamp where a flip's first command buffer starts and one where its
 * last ends, both on the one queue; read back a few flips later without a
 * wait, and handed to xbox_FrametimeGpu. */
#define NVR_GPU_T 4
static VkQueryPool s_tq;
static int         s_tq_on = -1;
static uint32_t    s_tq_flip, s_tq_begun, s_tq_wrote[NVR_GPU_T];
/* A slot whose start was written but whose end never was (a flip with no
 * last submit): reset before it is written again, or the next start hits an
 * unreset query (VUID-vkCmdWriteTimestamp-None-00830, DS2 on an RTX 4070). */
static uint8_t     s_tq_started[NVR_GPU_T];

void xbox_FrametimeGpu(double gpu_ms, double tu_ms, double tu_pred);

static void gpu_time_begin(VkCommandBuffer cb)
{
    uint32_t q = (s_tq_flip % NVR_GPU_T) * 2u;
    if (s_tq_on < 0) {
        VkQueryPoolCreateInfo qi;
        memset(&qi, 0, sizeof qi);
        qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = NVR_GPU_T * 2u;
        s_tq_on = C->props.limits.timestampPeriod > 0.0f
                  && vkCreateQueryPool(s_dev, &qi, NULL, &s_tq) == VK_SUCCESS;
        if (s_tq_on)
            vkResetQueryPool(s_dev, s_tq, 0, NVR_GPU_T * 2u);
    }
    if (!s_tq_on || s_tq_begun == s_tq_flip + 1u)
        return;
    s_tq_begun = s_tq_flip + 1u;
    if (s_tq_wrote[s_tq_flip % NVR_GPU_T] || s_tq_started[s_tq_flip % NVR_GPU_T])
        return;                                     /* not read back yet: skipped */
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_tq, q);
    s_tq_started[s_tq_flip % NVR_GPU_T] = 1;
}

/* Before the flip's last submit (outside a pass): its end. */
static void gpu_time_end(VkCommandBuffer cb)
{
    uint32_t slot = s_tq_flip % NVR_GPU_T;
    if (s_tq_on > 0 && cb && s_tq_begun == s_tq_flip + 1u && !s_tq_wrote[slot]) {
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_tq, slot * 2u + 1u);
        s_tq_wrote[slot] = s_tq_flip + 1u;
    }
}

/* At the flip: the next one begins, and the oldest is read back. */
static void gpu_time_flip(void)
{
    uint32_t old;
    uint64_t ts[2];

    if (s_tq_on <= 0)
        return;
    s_tq_flip++;
    old = s_tq_flip % NVR_GPU_T;        /* the oldest, next to be written */
    if (s_tq_wrote[old]
            && vkGetQueryPoolResults(s_dev, s_tq, old * 2u, 2, sizeof ts, ts, 8,
                                     VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        double ms = (double)(ts[1] - ts[0]) * C->props.limits.timestampPeriod / 1e6;
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "GPU time a flip: first reading %.3f ms\n", ms);
        xbox_FrametimeGpu(ms, 0.0, 0.0);
        vkResetQueryPool(s_dev, s_tq, old * 2u, 2);
        s_tq_wrote[old] = 0;
        s_tq_started[old] = 0;
    } else if (s_tq_started[old] && !s_tq_wrote[old]) {
        /* Started, never ended: NVR_GPU_T flips on, with two frames in
         * flight, its command buffer has finished [inference]. */
        vkResetQueryPool(s_dev, s_tq, old * 2u, 2);
        s_tq_started[old] = 0;
    }
}

/* The frame's command buffer, open for recording; waits for the slot's last
 * submit first (two frames in flight). */
static VkCommandBuffer frame_cb(void)
{
    NvrFrame *fr = &s_frame[s_slot];
    VkCommandBufferBeginInfo bi;

    if (s_rec)
        return fr->cb;
    if (fr->busy) {
        int r = nvk_wait_fence(NVK_WAIT_FRAME, "nvr frame", fr->fence, NULL);
        if (r != NVK_WAIT_OK) {
            nvk_wait_fatal(r, VK_SUCCESS, "nvr frame");
            s_failed = 1;
            return VK_NULL_HANDLE;
        }
        fr->busy = 0;
    }
    vkResetFences(s_dev, 1, &fr->fence);
    vkResetCommandBuffer(fr->cb, 0);
    fr->stage_used = 0;
    memset(fr->ring_used, 0, sizeof fr->ring_used);
    /* What this slot retired two frames ago is done with now. */
    while (fr->ngviews > 0)
        vkDestroyImageView(s_dev, fr->gviews[--fr->ngviews], NULL);
    while (fr->ngarbage > 0)
        nvk_image_free(&fr->garbage[--fr->ngarbage]);
    if (fr->tpool)
        vkResetDescriptorPool(s_dev, fr->tpool, 0);
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    {
        VkResult r = vkBeginCommandBuffer(fr->cb, &bi);
        if (r != VK_SUCCESS) {
            fprintf(stderr, LOGP "vkBeginCommandBuffer: %s\n", nvk_result_str(r));
            s_failed = 1;
            return VK_NULL_HANDLE;
        }
    }
    s_rec = 1;
    s_frame_id++;
    gpu_time_begin(fr->cb);
    return fr->cb;
}

/* The slot what is let go now waits in: the last one to use it, freed when
 * that one comes round. Between two frames that is the slot just submitted:
 * the open one's would be freed as soon as recording starts, while the GPU
 * may still read it (VUID-vkDestroyImage-image-01000, nv2a_backend_smoke
 * zseed: a target dropped by the frame's first draw). */
static NvrFrame *retire_slot(void)
{
    return &s_frame[s_rec ? s_slot : s_slot ^ 1];
}

/* The frame's commands to the queue; wait: until the GPU has run them. */
static int frame_submit(int wait, const char *what)
{
    NvrFrame *fr = &s_frame[s_slot];
    VkSubmitInfo si;
    VkResult r;

    if (!s_rec) {
        if (wait && s_frame[s_slot ^ 1].busy) {
            /* Nothing recorded: the last submit is what there is to wait for. */
            NvrFrame *pv = &s_frame[s_slot ^ 1];
            if (nvk_wait_fence(NVK_WAIT_SERIAL, what, pv->fence, NULL) != NVK_WAIT_OK)
                return 0;
            pv->busy = 0;
        }
        return 1;
    }
    pass_end();
    vkEndCommandBuffer(fr->cb);
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &fr->cb;
    uint64_t tl0 = xbox_TlNow();        /* RECOMP_TRACE=timeline */
    nvk_queue_lock();
    r = vkQueueSubmit(C->queue, 1, &si, fr->fence);
    if (r == VK_SUCCESS)
        nvk_submit_note(what);
    nvk_queue_unlock();
    if (tl0)                            /* the queue lock's wait included */
        xbox_TlSpan("vk submit", tl0, xbox_HostNowNs(), (uint32_t)s_next_serial);
    s_rec = 0;
    s_report_defer = 0;
    fr->serial = s_next_serial++;
    if (r != VK_SUCCESS) {
        fprintf(stderr, LOGP "submit (%s): %s\n", what, nvk_result_str(r));
        s_failed = 1;
        return 0;
    }
    fr->busy = 1;
    if (wait) {
        int w = nvk_wait_fence(NVK_WAIT_SERIAL, what, fr->fence, NULL);
        if (w != NVK_WAIT_OK) {
            nvk_wait_fatal(w, VK_SUCCESS, what);
            s_failed = 1;
            return 0;
        }
        fr->busy = 0;
    }
    s_slot ^= 1;
    return 1;
}

/* n bytes of the frame's staging buffer, mapped; *off its offset. The
 * buffer only grows while no frame recorded in it is in flight. */
static uint8_t *stage(VkDeviceSize n, VkDeviceSize *off)
{
    NvrFrame *fr = &s_frame[s_slot];
    if (fr->stage_used + n > fr->stage.size) {
        VkDeviceSize want = fr->stage.size ? fr->stage.size : (8u << 20);
        if (fr->stage_used) {
            /* In use by commands already recorded: run them first. */
            if (!frame_submit(1, "nvr stage") || !frame_cb())
                return NULL;
            fr = &s_frame[s_slot];
        }
        while (want < n)
            want *= 2;
        if (fr->stage.size < want) {
            nvk_buffer_free(&fr->stage);
            if (!nvk_buffer_new(&fr->stage, want, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0))
                return NULL;
        }
    }
    *off = fr->stage_used;
    fr->stage_used += (n + 15u) & ~(VkDeviceSize)15u;
    return (uint8_t *)fr->stage.map + *off;
}

/* ---- render targets ----------------------------------------------------- */

/* The image a w x h guest surface is drawn in (render.scale). */
static void host_size(uint32_t w, uint32_t h, uint32_t *hw, uint32_t *hh)
{
    nv2a_host_size_x2(w, h, nv2a_host_render_scale_x2(), C->props.limits.maxImageDimension2D,
                      hw, hh);
}

/* A depth slope per host pixel to one per guest pixel, as nv2a_pb_vulkan.c. */
static float slope_scale(void)
{
    double x, y;
    nv2a_host_scale_xy(&x, &y);
    return (float)(x > y ? x : y);
}

static uint32_t bpp_of(uint32_t cfmt)
{
    /* SET_SURFACE_FORMAT's colour field: R5G6B5 (3) and the 1555 ones are
     * 16-bit, A8R8G8B8/X8R8G8B8 32-bit. */
    switch (cfmt & 0xF) {
    case 0x1: case 0x2: case 0x3: return 2;
    case 0x4: case 0x5: case 0x6: case 0x7: case 0x8: return 4;
    case 0xA: return 2;         /* G8B8 */
    case 0x9: return 1;         /* B8: no bytes go either way for now */
    default: return 0;
    }
}

/* Guest bytes (w x h, pitch, bpp, colour code cfmt) into hw x hh BGRA8, rows
 * packed; 16-bit as the surface keeps them (nv2a_px16_unpack: G8B8 and
 * X1R5G5B5 used to read as R5G6B5). */
static void guest_to_bgra(const uint8_t *src, uint32_t pitch, uint32_t w, uint32_t h,
                          uint32_t bpp, uint32_t cfmt, uint32_t hw, uint32_t hh, uint8_t *dst)
{
    uint32_t x, y;
    if (bpp == 4) {
        if (hw == w && hh == h)
            for (y = 0; y < h; y++)
                memcpy(dst + (size_t)y * w * 4u, src + (size_t)y * pitch, (size_t)w * 4u);
        else
            nv2a_resample_nearest32(src, pitch, w, h, dst, hw * 4u, hw, hh);
        if (cfmt == 0x4 || cfmt == 0x5) {   /* X8R8G8B8: alpha as stored (nv2a_color_keep_for_surface) */
            uint32_t *q = (uint32_t *)dst;
            size_t k;
            for (k = 0; k < (size_t)hw * hh; k++)
                q[k] = nv2a_px32_store(cfmt, q[k]);
        }
        return;
    }
    for (y = 0; y < hh; y++) {
        const uint16_t *s = (const uint16_t *)(src + (size_t)((uint64_t)y * h / hh) * pitch);
        uint8_t *d = dst + (size_t)y * hw * 4u;
        for (x = 0; x < hw; x++) {
            uint32_t c = nv2a_px16_unpack(cfmt, s[(uint64_t)x * w / hw]);
            memcpy(d + x * 4, &c, 4);       /* BGRA8 is A8R8G8B8 in memory */
        }
    }
}

/* Its guest bytes into the image (at its creation, and when the title wrote
 * them since). */
static void target_seed(NvrTarget *t)
{
    VkCommandBuffer cb;
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    VkDeviceSize off;
    uint32_t hw = t->im.w, hh = t->im.h;
    uint8_t *p;
    VkBufferImageCopy r;

    pass_end();
    /* The space first: taking it can submit the frame and open the next. */
    if (!frame_cb() || !(p = stage((VkDeviceSize)hw * hh * 4u, &off)) || !(cb = frame_cb()))
        return;
    if (t->bpp < 2) {
        memset(p, 0, (size_t)hw * hh * 4u);
    } else if (t->swz && !(t->w & (t->w - 1)) && !(t->h & (t->h - 1))) {
        uint8_t *lin = (uint8_t *)malloc((size_t)t->w * t->h * t->bpp);
        if (!lin)
            return;
        xbox_unswizzle_rect(lin, mem + t->addr, t->w, t->h, t->bpp);
        guest_to_bgra(lin, t->w * t->bpp, t->w, t->h, t->bpp, t->cfmt, hw, hh, p);
        free(lin);
    } else {
        guest_to_bgra(mem + t->addr, t->pitch, t->w, t->h, t->bpp, t->cfmt, hw, hh, p);
    }
    nvk_image_to(cb, &t->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&r, 0, sizeof r);
    r.bufferOffset = off;
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.imageSubresource.layerCount = 1;
    r.imageExtent.width = hw;
    r.imageExtent.height = hh;
    r.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cb, s_frame[s_slot].stage.buf, t->im.img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    s_seeds++;
}

static void view_garbage(VkImageView v)
{
    NvrFrame *fr = retire_slot();
    if (!v)
        return;
    if (fr->ngviews == (int)(sizeof fr->gviews / sizeof fr->gviews[0])) {
        frame_submit(1, "nvr retire");
        fr = &s_frame[s_slot];
        if (!frame_cb())
            return;
    }
    fr->gviews[fr->ngviews++] = v;
}

/* The views of an image about to go, other than its own. */
static void views_drop(VkImageView *v, int n)
{
    while (n-- > 0) {
        view_garbage(v[n]);
        v[n] = VK_NULL_HANDLE;
    }
}

static void target_free(NvrTarget *t)
{
    if (s_pass_rt == t)
        pass_end();
    view_garbage(t->opaque);
    view_garbage(t->gb);
    view_garbage(t->ggb);
    views_drop(t->ord, 3);
    retire_image(&t->im);
    retire_image(&t->gim);
    memset(t, 0, sizeof *t);
}

static void target_own_reset(NvrTarget *t)
{
    if (!t->scratch)
        nv2a_rt_own_reset(&t->own, (const uint8_t *)xbox_GetMemoryOffset(), t->addr, t->pitch,
                          t->h, (uint32_t)s_flips);
}

/* The title rewrote the bytes under a target from the CPU: the target is
 * dropped, and what uses those bytes next sees the new ones. */
static int target_stale(NvrTarget *t)
{
    static int said;
    if (t->scratch || !t->im.img || !t->pitch)
        return 0;
    if (!nv2a_rt_own_stale(&t->own, (const uint8_t *)xbox_GetMemoryOffset(), t->addr, t->pitch,
                           t->h, (uint32_t)s_flips))
        return 0;
    if (said++ < 8)
        fprintf(stderr, LOGP "surface 0x%08X %ux%u dropped: the title rewrote its bytes\n",
                t->offset, t->w, t->h);
    target_free(t);
    return 1;
}

/* ---- ghosts ---------------------------------------------------------------
 *
 * A dirty target another target's bytes land on (MA2's glow chain reuses the
 * same memory several times a frame) stays on the GPU: its image is kept, the
 * new target is seeded from it there, and it goes to guest memory only when
 * something reads that range. Oldest first, by the draw that last wrote it. */
#define NVR_GHOSTS 8
static NvrTarget s_ghost[NVR_GHOSTS];
static uint64_t s_ghost_kept, s_ghost_copies, s_ghost_flushes, s_ghost_revived;

static int ranges_meet(const NvrTarget *a, const NvrTarget *b)
{
    return nv2a_rt_overlap(a->addr, a->pitch * a->h, b->addr, b->pitch * b->h);
}

/* The oldest ghost newer than `after`; NULL when none. */
static NvrTarget *ghost_next(uint64_t after)
{
    NvrTarget *best = NULL;
    int i;
    for (i = 0; i < NVR_GHOSTS; i++) {
        NvrTarget *g = &s_ghost[i];
        if (g->im.img && g->gen > after && (!best || g->gen < best->gen))
            best = g;
    }
    return best;
}

static void ghost_flush(NvrTarget *g)
{
    pass_end();
    nvr_sync_target(g);
    target_free(g);
    s_ghost_flushes++;
}

/* What reads guest memory in [lo, hi): the ghosts there, oldest first. */
static void ghost_flush_range(uint32_t lo, uint32_t hi)
{
    uint64_t after = 0;
    NvrTarget *g;
    while ((g = ghost_next(after)) != NULL) {
        uint32_t glo = g->addr & 0x07FFFFFFu;
        after = g->gen;
        if (lo < glo + g->pitch * g->h && glo < hi && !target_stale(g))
            ghost_flush(g);
    }
}

static void ghost_add(NvrTarget *t)
{
    NvrTarget *slot = NULL;
    int i;
    pass_end();
    for (i = 0; i < NVR_GHOSTS && !slot; i++)
        if (!s_ghost[i].im.img)
            slot = &s_ghost[i];
    if (!slot) {
        slot = ghost_next(0);
        ghost_flush(slot);
    }
    *slot = *t;
    memset(t, 0, sizeof *t);
    s_ghost_kept++;
}

/* A guest pixel edge of t on its image. */
static uint32_t host_x(const NvrTarget *t, uint32_t x)
{
    return nv2a_host_edge(x, t->im.w, t->w);
}
static uint32_t host_y(const NvrTarget *t, uint32_t y)
{
    return nv2a_host_edge(y, t->im.h, t->h);
}

/* g's pixels can be copied into t's image: the same whole scale, or, at any
 * other, the same place and pitch, so that every guest pixel has the same
 * edges in both. */
static int ghost_fits(const NvrTarget *g, const NvrTarget *t)
{
    if ((uint64_t)g->im.w * t->w != (uint64_t)t->im.w * g->w
            || (uint64_t)g->im.h * t->h != (uint64_t)t->im.h * g->h)
        return 0;
    return (t->im.w % t->w == 0 && t->im.h % t->h == 0)
        || (g->addr == t->addr && g->pitch == t->pitch);
}

/* g's bytes that t's layout also holds, image to image. Rows go one by one
 * where the pitches differ: the same bytes are other pixels then. */
static void ghost_copy(NvrTarget *g, NvrTarget *t, VkCommandBuffer cb)
{
    static VkImageCopy *r;
    static uint32_t cap;
    uint32_t n = 0, y, bpp = t->bpp;
    uint32_t glo = g->addr & 0x07FFFFFFu, tlo = t->addr & 0x07FFFFFFu;

    for (y = 0; y < t->h; y++) {
        uint32_t row = tlo + y * t->pitch, end = row + t->w * bpp, b = row;
        while (b < end) {
            uint32_t rel, gy, gx, len;
            if (b < glo) {
                b = glo;
                continue;
            }
            rel = b - glo;
            gy = rel / g->pitch;
            gx = rel % g->pitch;
            if (gy >= g->h)
                break;
            if (gx >= g->w * bpp) {     /* the ghost's gap at a row's end */
                b += g->pitch - gx;
                continue;
            }
            len = g->w * bpp - gx;
            if (len > end - b)
                len = end - b;
            if (n == cap) {
                uint32_t nc = cap ? cap * 2 : 256;
                VkImageCopy *q = (VkImageCopy *)realloc(r, nc * sizeof *r);
                if (!q)
                    return;
                r = q;
                cap = nc;
            }
            memset(&r[n], 0, sizeof r[n]);
            r[n].srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            r[n].srcSubresource.layerCount = 1;
            r[n].dstSubresource = r[n].srcSubresource;
            /* Edges as a clear's are; ghost_fits says the two images'
             * pixels lie alike when the scale is not whole. */
            r[n].srcOffset.x = (int32_t)host_x(g, gx / bpp);
            r[n].srcOffset.y = (int32_t)host_y(g, gy);
            r[n].dstOffset.x = (int32_t)host_x(t, (b - row) / bpp);
            r[n].dstOffset.y = (int32_t)host_y(t, y);
            r[n].extent.width = host_x(t, (b - row) / bpp + len / bpp) - (uint32_t)r[n].dstOffset.x;
            r[n].extent.height = host_y(t, y + 1u) - (uint32_t)r[n].dstOffset.y;
            r[n].extent.depth = 1;
            n++;
            b += len;
        }
    }
    if (!n)
        return;
    nvk_image_to(cb, &g->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    nvk_image_to(cb, &t->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(cb, g->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->im.img,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, r);
    s_ghost_copies++;
}

/* Every row of t inside one ghost's pixels: guest memory has nothing to add. */
static int ghosts_cover(const NvrTarget *t)
{
    uint32_t y, tlo = t->addr & 0x07FFFFFFu;
    for (y = 0; y < t->h; y++) {
        uint32_t row = tlo + y * t->pitch, len = t->w * t->bpp;
        int i, found = 0;
        for (i = 0; i < NVR_GHOSTS && !found; i++) {
            const NvrTarget *g = &s_ghost[i];
            uint32_t glo = g->addr & 0x07FFFFFFu;
            if (g->im.img && row >= glo && (row - glo) / g->pitch < g->h
                    && (row - glo) % g->pitch + len <= g->w * g->bpp)
                found = 1;
        }
        if (!found)
            return 0;
    }
    return 1;
}

/* A new target's contents: guest memory, unless ghosts have every row, with
 * the ghosts over it. `after`: the gen a revived image already has. */
static void target_fill(NvrTarget *t, int revived, uint64_t after)
{
    uint64_t at = 0;
    NvrTarget *g;
    VkCommandBuffer cb;
    int i;

    /* Ghosts this target can't take go to guest memory for its seed. */
    while ((g = ghost_next(at)) != NULL) {
        at = g->gen;
        if (!ranges_meet(g, t) || target_stale(g))
            continue;
        if (g->bpp != t->bpp || !ghost_fits(g, t) || g->swz || t->swz || g->cfmt != t->cfmt)
            ghost_flush(g);
    }
    if (!revived && !ghosts_cover(t))
        target_seed(t);
    at = after;
    while ((g = ghost_next(at)) != NULL) {
        at = g->gen;
        if (!ranges_meet(g, t))
            continue;
        pass_end();
        if (!(cb = frame_cb()))
            return;
        ghost_copy(g, t, cb);
        t->dirty = 1;
        if (t->drew < g->drew)
            t->drew = g->drew;
    }
    /* Ghosts wholly inside a gapless t: its image has their bytes now. */
    if (t->pitch == t->w * t->bpp)
        for (i = 0; i < NVR_GHOSTS; i++) {
            g = &s_ghost[i];
            if (g->im.img && ranges_meet(g, t) && (g->addr & 0x07FFFFFFu) >= (t->addr & 0x07FFFFFFu)
                    && (g->addr & 0x07FFFFFFu) + g->pitch * g->h
                       <= (t->addr & 0x07FFFFFFu) + t->pitch * t->h)
                target_free(g);
        }
}

/* The ghost that was this very target, back in slot t. */
static int ghost_revive(NvrTarget *t, uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch,
                        uint32_t bpp, int swz, uint32_t cfmt, uint32_t hw, uint32_t hh)
{
    uint32_t addr = nv2a_pb_dma_resolve(offset);
    int i;
    for (i = 0; i < NVR_GHOSTS; i++) {
        NvrTarget *g = &s_ghost[i];
        uint64_t gen;
        if (!g->im.img || g->addr != addr || g->w != w || g->h != h || g->pitch != pitch
                || g->bpp != bpp || g->swz != swz || g->cfmt != cfmt 
                || g->im.w != hw || g->im.h != hh
                || target_stale(g))
            continue;
        pass_end();
        *t = *g;
        memset(g, 0, sizeof *g);
        gen = t->gen;
        t->offset = offset;
        t->last_use = s_tick;
        target_fill(t, 1, gen);
        s_ghost_revived++;
        return 1;
    }
    return 0;
}

/* A new image on a free or least-used slot, seeded from guest memory. */
static NvrTarget *target_make(uint32_t offset, uint32_t w, uint32_t h, uint32_t pitch,
                              uint32_t bpp, int swz, uint32_t cfmt)
{
    NvrTarget *t = NULL, *lru = &s_rt[0];
    uint32_t hw, hh;
    int i;
    host_size(w, h, &hw, &hh);
    for (i = 0; i < NVR_TARGETS; i++) {
        NvrTarget *c = &s_rt[i];
        if (!c->im.img && !t)
            t = c;
        if (c->im.img && lru->im.img && c->last_use < lru->last_use)
            lru = c;
    }
    if (!t) {
        t = lru;
        pass_end();
        if (t->dirty)
            nvr_sync_target(t);
        target_free(t);
    }
    if (ghost_revive(t, offset, w, h, pitch, bpp, swz, cfmt, hw, hh))
        return t;
    if (!nvk_image_new(&t->im, VK_FORMAT_B8G8R8A8_UNORM, hw, hh, 1,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                       | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT)) {
        fprintf(stderr, LOGP "surface 0x%08X %ux%u: no image\n", offset, w, h);
        memset(t, 0, sizeof *t);
        return NULL;
    }
    t->offset = offset;
    t->addr = nv2a_pb_dma_resolve(offset);
    t->w = w;
    t->h = h;
    t->pitch = pitch;
    t->bpp = bpp;
    t->swz = swz;
    t->cfmt = cfmt;
    t->last_use = s_tick;
    target_own_reset(t);
    target_fill(t, 0, 0);
    t->gen = ++s_gen;
    fprintf(stderr, LOGP "surface 0x%08X: %ux%u, %u-bit%s, drawn at %ux%u\n", offset, w, h, bpp * 8u,
            swz ? ", swizzled" : "", hw, hh);
    return t;
}

/* The target the current surface draws into, as the old backend finds it:
 * its offset and size; else its offset and pitch at a larger size (grown when
 * the clip needs more); a new one after whatever overlaps its bytes has been
 * written back and retired. */
static NvrTarget *surface_find(void)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    uint32_t w, h;
    uint32_t bpp = bpp_of(g->format), pitch = g->pitch;
    uint32_t cfmt = g->format & 0xF, addr;
    int swz = ((g->format >> 8) & 0xF) == 2, i;
    NvrTarget *t;

    nv2a_surface_size(g, &w, &h);   /* a swizzled one: its log2 size, not the clip */

    if (!g->color_offset || !w || !h || w > 4096 || h > 4096 || !bpp)
        return NULL;
    if (pitch < w * bpp && swz)
        pitch = w * bpp;
    s_tick++;
    /* Same bytes per pixel too: a 16-bit surface where a 32-bit one was (or
     * the other way) lays its pixels out differently, so it is a new target
     * and the old one is retired below, as an overlap. */
    for (i = 0; i < NVR_TARGETS; i++) {
        t = &s_rt[i];
        if (t->im.img && !t->scratch && t->offset == g->color_offset && t->w == w && t->h == h
                && t->bpp == bpp) {
            if (target_stale(t))
                break;
            t->last_use = s_tick;
            t->swz = swz;
            t->cfmt = cfmt;
            return t;
        }
    }
    for (i = 0; i < NVR_TARGETS; i++) {
        t = &s_rt[i];
        if (!t->im.img || t->scratch || t->offset != g->color_offset || t->pitch != pitch
                || t->bpp != bpp)
            continue;
        if (target_stale(t))
            break;
        if (t->w >= w && t->h >= h) {
            t->last_use = s_tick;
            t->swz = swz;
            t->cfmt = cfmt;
            return t;
        }
        /* Grown: what it drew goes to guest memory, which seeds the new one. */
        {
            uint32_t nw = t->w > w ? t->w : w, nh = t->h > h ? t->h : h;
            pass_end();
            if (t->dirty)
                nvr_sync_target(t);
            target_free(t);
            return target_make(g->color_offset, nw, nh, pitch, bpp, swz, cfmt);
        }
    }
    addr = nv2a_pb_dma_resolve(g->color_offset);
    for (i = 0; i < NVR_TARGETS; i++) {
        t = &s_rt[i];
        if (!t->im.img || t->scratch
                || !nv2a_rt_overlap(t->addr, t->pitch * t->h, addr, pitch * h))
            continue;
        if (target_stale(t))
            continue;
        pass_end();
        if (t->dirty && !t->swz) {
            ghost_add(t);
            continue;
        }
        if (t->dirty)
            nvr_sync_target(t);
        target_free(t);
    }
    return target_make(g->color_offset, w, h, pitch, bpp, swz, cfmt);
}

/* The surface as the title draws it now. sfmt tells a later read of it
 * whether it is an anti-aliased one (nv2a_rt_reduce_draw). */
static NvrTarget *surface(void)
{
    NvrTarget *t = surface_find();
    if (t)
        t->sfmt = nv2a_pb_gpu_state()->format;
    return t;
}

static NvrDepth *depth_target_get(uint32_t w, uint32_t h);
static void ghost_flush_range(uint32_t lo, uint32_t hi);
static int target_stale(NvrTarget *t);
static uint64_t s_dt_seeds, s_dt_reseeds, s_dt_wbs, s_dt_nosync;

/* surfsync: a depth buffer is the title's zeta memory, as on the console
 * and on the cpu path (nv2a_pb_vulkan.c's dt_* say the rules): a new one
 * over bytes no other buffer holds newer depths for takes them as its
 * depths and stencils at its first load, unless they are all zero; one
 * whose bytes the title rewrote, or a colour target drew over since, is
 * seeded again at its next load; its depth goes back to guest memory when
 * it is evicted, a new buffer lies over it, a texture reads its bytes or
 * the CPU asks (sync_guest). */
static int dt_overlaps(const NvrDepth *d, uint32_t lo, uint32_t n)
{
    return d->im.img && d->bytes && n
        && nv2a_rt_overlap(d->base & 0x07FFFFFFu, d->bytes, lo & 0x07FFFFFFu, n);
}

static int dt_sync_colour(NvrDepth *d, NvrTarget *skip)
{
    int i, any = 0;
    for (i = 0; i < NVR_GHOSTS; i++)
        if (s_ghost[i].im.img && s_ghost[i].gen > d->gen
                && nv2a_rt_overlap(s_ghost[i].addr & 0x07FFFFFFu, s_ghost[i].pitch * s_ghost[i].h,
                                   d->base & 0x07FFFFFFu, d->bytes))
            any = 1;
    if (any)
        ghost_flush_range(d->base, d->base + d->bytes);
    for (i = 0; i < NVR_TARGETS; i++) {
        NvrTarget *rt = &s_rt[i];
        if (rt == skip || !rt->im.img || rt->scratch || !rt->pitch || rt->gen <= d->gen
                || !nv2a_rt_overlap(rt->addr & 0x07FFFFFFu, rt->pitch * rt->h,
                                    d->base & 0x07FFFFFFu, d->bytes))
            continue;
        /* Written back elsewhere (nv2a_rt_seeds_zeta): the seed is made as
         * before from the bytes it read before, without the wait. */
        if (!nv2a_rt_seeds_zeta(rt->addr, d->base))
            s_dt_nosync++;
        else if (rt->dirty && !target_stale(rt))
            nvr_sync_target(rt);
        any = 1;
    }
    return any;
}

static int dt_write_back(NvrDepth *d);

/* d's depths and stencils from the guest bytes, nearest to host size, on
 * the frame's command buffer (no pass open); d ends a depth attachment. */
static void dt_seed_upload(NvrDepth *d)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset() + d->base;
    const int f32 = C->depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    const uint32_t hw = d->im.w, hh = d->im.h;
    size_t n = (size_t)d->w * d->h, hn = (size_t)hw * hh;
    float *z = (float *)malloc(n * sizeof(float));
    uint8_t *st = (uint8_t *)malloc(n), *sd = NULL;
    VkDeviceSize zoff = 0, soff = 0;
    uint32_t *zd = NULL, x, y;
    VkCommandBuffer cb;

    pass_end();
    if (z && st && (zd = (uint32_t *)stage((VkDeviceSize)hn * 5u + 16u, &zoff)) != NULL) {
        soff = zoff + (((VkDeviceSize)hn * 4u + 15u) & ~(VkDeviceSize)15u);
        sd = (uint8_t *)zd + (soff - zoff);
    }
    if (!sd || !(cb = frame_cb())) {
        free(z);
        free(st);
        d->fresh = 1;
        return;
    }
    nv2a_zeta_decode(mem, d->format, d->control0, d->pitch, d->w, d->h, z, st);
    for (y = 0; y < hh; y++) {
        const size_t gy = (size_t)((uint64_t)y * d->h / hh) * d->w;
        for (x = 0; x < hw; x++) {
            const size_t gi = gy + (size_t)((uint64_t)x * d->w / hw), hi = (size_t)y * hw + x;
            float f = d->ez ? nv2a_wbuf_e(z[gi], d->ez_cm) : z[gi];
            if (f32)
                memcpy(&zd[hi], &f, 4);
            else
                zd[hi] = nv2a_depth_d24(f);
            sd[hi] = st[gi];
        }
    }
    free(z);
    free(st);
    {
        VkBufferImageCopy bc[2];
        memset(bc, 0, sizeof bc);
        bc[0].bufferOffset = zoff;
        bc[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        bc[0].imageSubresource.layerCount = 1;
        bc[0].imageExtent.width = hw;
        bc[0].imageExtent.height = hh;
        bc[0].imageExtent.depth = 1;
        bc[1] = bc[0];
        bc[1].bufferOffset = soff;
        bc[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        nvk_image_to(cb, &d->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdCopyBufferToImage(cb, s_frame[s_slot].stage.buf, d->im.img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, bc);
    }
    d->fresh = 0;
    d->gen = ++s_gen;
    s_dt_seeds++;
}

/* d is about to be cleared, depth and stencil: over the whole of it (w x h), the
 * title's writes from before are not to be taken for later ones (dt_stale
 * dropped the new depths). Not for a clear of a part: what the title wrote
 * outside it is still the title's. */
static void dt_cleared(NvrDepth *d, unsigned zmask)
{
    uint32_t b[4];
    if ((zmask & 3u) == 3u && d->bytes
            && nv2a_clear_box(nv2a_pb_gpu_state(), d->w, d->h, b)
            && !b[0] && !b[1] && b[2] == d->w && b[3] == d->h)
        nv2a_rt_own_cleared(&d->own, (const uint8_t *)xbox_GetMemoryOffset(), d->base, d->bytes,
                            1, (uint32_t)s_flips);
}

/* Before d's load (pass_begin, no pass open): a seed due? Not for the
 * pass of a clear of both aspects (s_dt_whole). */
static int s_dt_whole;
static void dt_check(NvrDepth *d, NvrTarget *t)
{
    if (!d->bytes)
        return;
    if (s_dt_whole) {
        d->seed = 0;
        return;
    }
    if (dt_sync_colour(d, t))
        d->seed = 1;
    else if (!d->fresh && !d->seed
             && nv2a_rt_own_stale(&d->own, (const uint8_t *)xbox_GetMemoryOffset(), d->base,
                                  d->bytes, 1, (uint32_t)s_flips)) {
        d->seed = 1;
        s_dt_reseeds++;
    }
    if (d->seed)
        nv2a_rt_own_reset(&d->own, (const uint8_t *)xbox_GetMemoryOffset(), d->base, d->bytes,
                          1, (uint32_t)s_flips);
}

static void dt_drawn(NvrDepth *d)
{
    d->dirty = 1;
    d->drew = s_gen;
    nv2a_rt_own_drawn(&d->own, (uint32_t)s_flips);
}

/* RECOMP_DEBUG=wbuf_earlyz, as nv2a_pb_vulkan.c: the state W-buffers; a
 * depth clear puts d in the mode or out of it, and its value as d stores
 * it; s_wbuf_mode the draw's (0 as before, 1 E from the vertex stage, 2 E
 * per pixel). */
static int s_wbuf_mode;

static int wbuf_state(const struct nv2a_pb_vsh *v)
{
    return (v->control0 & (1u << 16)) && v->clip_max > 0.0f;
}

static float dt_clear_depth(NvrDepth *d, unsigned zmask, float c)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    if (!d)
        return c;
    if (zmask & 1u) {
        d->ez = nv2a_wbuf_earlyz_on() && wbuf_state(v);
        d->ez_cm = v->clip_max;
    }
    return d->ez ? nv2a_wbuf_e(c, d->ez_cm) : c;
}

/* With `drawing`, not the zeta being tested against now (as
 * nv2a_pb_vulkan.c's). */
static int dt_owes(const NvrDepth *d, uint32_t lo, uint32_t n, int drawing)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    if (!d->dirty || !dt_overlaps(d, lo, n))
        return 0;
    return !(drawing && ((d->zeta ^ v->zeta_offset) & 0x07FFFFFFu) == 0
             && (v->depth_enable || v->stencil_enable));
}

/* e's guest bytes and their layout as the state has them (surfsync); its
 * next load takes them, unless they are blank. */
static void dt_layout(NvrDepth *e)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    int i;

    e->zfmt = (g->format >> 4) & 0xF;
    e->base = nv2a_zeta_base(nv2a_pb_dma_resolve(e->zeta));
    e->format = g->format;
    e->control0 = nv2a_pb_vsh_state()->control0;
    e->pitch = g->zeta_pitch ? g->zeta_pitch : g->pitch;
    e->bytes = e->base ? nv2a_zeta_bytes(e->format, e->pitch, e->w, e->h) : 0u;
    if (!nv2a_zeta_span_ok(e->base, e->bytes))
        e->bytes = 0;
    if (e->bytes) {
        for (i = 0; i < (int)(sizeof s_dt / sizeof s_dt[0]); i++)
            if (&s_dt[i] != e && s_dt[i].dirty && dt_overlaps(&s_dt[i], e->base, e->bytes))
                dt_write_back(&s_dt[i]);
        dt_sync_colour(e, NULL);
        e->seed = !nv2a_zeta_blank(mem + e->base, e->bytes);
        nv2a_rt_own_reset(&e->own, mem, e->base, e->bytes, 1, (uint32_t)s_flips);
    }
}

/* d's depths were just written over its guest bytes, inside a draw or a clear
 * into cur (as nv2a_pb_vulkan.c's): the newer pixels of the colour targets
 * and ghosts there still win. */
static void dt_wrote_over(const NvrDepth *d, const NvrTarget *cur)
{
    int i;
    for (i = 0; i < NVR_TARGETS + NVR_GHOSTS; i++) {
        NvrTarget *t = i < NVR_TARGETS ? &s_rt[i] : &s_ghost[i - NVR_TARGETS];
        const int newer = t->drew >= d->drew;
        if (!t->im.img || t->scratch || !t->pitch || !(newer || t == cur)
                || !dt_overlaps(d, t->addr, t->pitch * t->h)
                || !nv2a_rt_seeds_zeta(t->addr, d->base))
            continue;
        target_own_reset(t);
        if (newer)
            t->dirty = 1;
    }
}

/* The zeta surface's depth buffer for a clear or a draw into t, which also says
 * whether its depth is float Z now (the shader's read of it as a texture,
 * zf_enc24). `whole`: for a clear of all it holds. */
static NvrDepth *depth_target(const NvrTarget *t, int whole)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    uint32_t c0 = nv2a_pb_vsh_state()->control0;
    NvrDepth *d = depth_target_get(t->w, t->h);
    if (d && nv2a_zeta_relayout(d->zeta, d->format, d->control0, d->pitch, g->format, c0,
                                g->zeta_pitch ? g->zeta_pitch : g->pitch)) {
        /* The same bytes in another layout (as nv2a_pb_vulkan.c's). */
        const int synced = d->bytes != 0;
        if (s_pass_dt == d)
            pass_end();
        if (whole)
            d->dirty = 0;            /* cleared next: nothing to keep */
        if (dt_write_back(d))
            dt_wrote_over(d, t);
        dt_layout(d);
        if (synced && d->bytes)
            d->fresh = 1;
        if (whole) {                 /* nor to take: no seed for the clear to cover */
            d->fresh = 1;
            d->seed = 0;
            d->gen = s_gen;
        }
    }
    if (d)
        d->zfloat = (nv2a_pb_vsh_state()->control0 & NV2A_CONTROL0_Z_FLOAT) != 0;
    return d;
}

/* The zeta surface's depth buffer for a w x h target: made on first use. */
static NvrDepth *depth_target_get(uint32_t w, uint32_t h)
{
    uint32_t zeta = nv2a_pb_vsh_state()->zeta_offset;
    uint32_t hw, hh;
    NvrDepth *e = NULL, *lru = &s_dt[0];
    int i;

    host_size(w, h, &hw, &hh);
    for (i = 0; i < (int)(sizeof s_dt / sizeof s_dt[0]); i++) {
        NvrDepth *d = &s_dt[i];
        if (d->im.img && d->zeta == zeta && d->w == w && d->h == h) {
            d->last_use = s_tick;
            return d;
        }
        if (!d->im.img && !e)
            e = d;
        if (d->last_use < lru->last_use)
            lru = d;
    }
    if (!e) {
        e = lru;
        pass_end();
        if (e->dirty)
            dt_write_back(e);   /* surfsync: the guest keeps its depth */
        for (i = 0; i < NVR_TARGETS; i++)
            if (s_rt[i].dt == e)
                s_rt[i].dt = NULL;
        view_garbage(e->sview);
        retire_image(&e->im);
        memset(e, 0, sizeof *e);
    }
    if (!nvk_image_new(&e->im, C->depth_format, hw, hh, 1,
                       VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                       | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        memset(e, 0, sizeof *e);
        return NULL;
    }
    {
        VkImageViewCreateInfo vi;
        memset(&vi, 0, sizeof vi);
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = e->im.img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = C->depth_format;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(s_dev, &vi, NULL, &e->sview) != VK_SUCCESS)
            e->sview = VK_NULL_HANDLE;
    }
    e->zeta = zeta;
    e->w = w;
    e->h = h;
    e->fresh = 1;
    e->last_use = s_tick;
    dt_layout(e);
    fprintf(stderr, LOGP "zeta 0x%08X: %ux%u depth buffer\n", zeta, w, h);
    return e;
}

/* A surface with no colour (a shadow map's depth pass): a scratch image to
 * draw into, keyed by the zeta surface. No guest bytes are under it. */
static NvrTarget *surface_depth_only(void)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t w = g->clip_x + g->clip_w, h = g->clip_y + g->clip_h;
    uint32_t key = 0x80000000u | (v->zeta_offset & 0x07FFFFFFu), hw, hh;
    NvrTarget *t, *lru = &s_rt[0];
    int i;

    if (g->color_offset || !v->zeta_offset || !w || !h || w > 4096 || h > 4096)
        return NULL;
    host_size(w, h, &hw, &hh);
    s_tick++;
    for (i = 0; i < NVR_TARGETS; i++) {
        t = &s_rt[i];
        if (t->im.img && t->scratch && t->offset == key && t->w == w && t->h == h) {
            t->last_use = s_tick;
            return t;
        }
        if (!t->im.img || (lru->im.img && t->last_use < lru->last_use))
            lru = t;
    }
    t = lru;
    if (t->im.img) {
        pass_end();
        if (t->dirty)
            nvr_sync_target(t);
        retire_image(&t->im);
    }
    memset(t, 0, sizeof *t);
    if (!nvk_image_new(&t->im, VK_FORMAT_B8G8R8A8_UNORM, hw, hh, 1,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                       | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return NULL;
    t->offset = key;
    t->addr = 0;
    t->w = w;
    t->h = h;
    t->pitch = w * 4u;
    t->bpp = 4;
    t->scratch = 1;
    t->last_use = s_tick;
    return t;
}

/* The image's pixels into the read-back buffer (hw x hh BGRA8, rows packed). */
static const uint8_t *readback(NvrTarget *t)
{
    VkCommandBuffer cb;
    VkDeviceSize n = (VkDeviceSize)t->im.w * t->im.h * 4u;
    VkBufferImageCopy r;

    if (s_rb.size < n) {
        nvk_buffer_free(&s_rb);
        if (!nvk_buffer_new(&s_rb, n, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                            | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            return NULL;
    }
    if (!(cb = frame_cb()))
        return NULL;
    pass_end();
    nvk_image_to(cb, &t->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&r, 0, sizeof r);
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.imageSubresource.layerCount = 1;
    r.imageExtent.width = t->im.w;
    r.imageExtent.height = t->im.h;
    r.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cb, t->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_rb.buf, 1, &r);
    if (!frame_submit(1, "nvr readback"))
        return NULL;
    s_readbacks++;
    return (const uint8_t *)s_rb.map;
}

/* The title rewrote d's bytes since they were its own: they win
 * (target_stale), and the buffer takes them at its next load. */
static int dt_stale(NvrDepth *d)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    if (!nv2a_rt_own_stale(&d->own, mem, d->base, d->bytes, 1, (uint32_t)s_flips))
        return 0;
    d->dirty = 0;
    d->seed = 1;
    nv2a_rt_own_reset(&d->own, mem, d->base, d->bytes, 1, (uint32_t)s_flips);
    return 1;
}

/* surfsync: d's depths and stencils into the guest's zeta bytes as the
 * console keeps them (nv2a_zeta_encode), each guest pixel from the host
 * pixel at its top left: a copy of both aspects, a submit and a wait. */
static int dt_write_back(NvrDepth *d)
{
    const int f32 = C->depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT;
    const uint32_t hw = d->im.w, hh = d->im.h;
    const size_t hn = (size_t)hw * hh, n = (size_t)d->w * d->h;
    VkDeviceSize need = (VkDeviceSize)hn * 5u + 16u, soff = ((VkDeviceSize)hn * 4u + 15u) & ~15ull;
    VkBufferImageCopy bc[2];
    VkCommandBuffer cb;
    const uint8_t *px;
    float *z;
    uint8_t *st;
    uint32_t x, y;

    if (!d->im.img || !d->dirty || !d->bytes)
        return 0;
    if (d->fresh) {
        d->dirty = 0;
        return 0;          /* never loaded: nothing on the card */
    }
    if (dt_stale(d))
        return 0;
    d->dirty = 0;
    if (s_rb.size < need) {
        nvk_buffer_free(&s_rb);
        if (!nvk_buffer_new(&s_rb, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                            | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                            VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            return 0;
    }
    if (!(cb = frame_cb()))
        return 0;
    pass_end();
    nvk_image_to(cb, &d->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(bc, 0, sizeof bc);
    bc[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    bc[0].imageSubresource.layerCount = 1;
    bc[0].imageExtent.width = hw;
    bc[0].imageExtent.height = hh;
    bc[0].imageExtent.depth = 1;
    bc[1] = bc[0];
    bc[1].bufferOffset = soff;
    bc[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    vkCmdCopyImageToBuffer(cb, d->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_rb.buf, 2, bc);
    if (!frame_submit(1, "nvr depth readback"))
        return 0;
    px = (const uint8_t *)s_rb.map;
    z = (float *)malloc(n * sizeof(float));
    st = (uint8_t *)malloc(n);
    if (!z || !st) {
        free(z);
        free(st);
        return 0;
    }
    for (y = 0; y < d->h; y++) {
        const size_t hy = (size_t)((uint64_t)y * hh / d->h) * hw;
        for (x = 0; x < d->w; x++) {
            const size_t hi = hy + (size_t)((uint64_t)x * hw / d->w), gi = (size_t)y * d->w + x;
            uint32_t v;
            memcpy(&v, px + hi * 4u, 4);
            if (f32)
                memcpy(&z[gi], &v, 4);
            else
                z[gi] = (float)(v & 0xFFFFFFu) / 16777215.0f;
            if (d->ez)
                z[gi] = nv2a_wbuf_f(z[gi], d->ez_cm);
            st[gi] = px[soff + hi];
        }
    }
    nv2a_zeta_encode((uint8_t *)xbox_GetMemoryOffset() + d->base, d->format, d->control0,
                     d->pitch, d->w, d->h, z, st);
    free(z);
    free(st);
    s_dt_wbs++;
    nvr_capture_gpu_wrote(d->base, d->bytes);
    nv2a_rt_own_reset(&d->own, (const uint8_t *)xbox_GetMemoryOffset(), d->base, d->bytes, 1,
                      (uint32_t)s_flips);
    return 1;
}

/* Its pixels into guest memory, as the guest keeps them (box-filtered down
 * from render.scale; 16-bit as R5G6B5). */
static void nvr_sync_target(NvrTarget *t)
{
    uint8_t *dst = (uint8_t *)xbox_GetMemoryOffset() + t->addr;
    const uint8_t *px;
    uint32_t y;

    if (t->scratch) {
        t->dirty = 0;
        return;
    }
    if (!t->dirty || !(px = readback(t)))
        return;
    if (t->bpp < 2) {
        t->dirty = 0;
        return;
    }
    {
        /* To guest size in BGRA8, then to the guest's texel and layout. */
        static uint32_t *lin;
        static size_t lin_cap;
        size_t texels = (size_t)t->w * t->h;
        int swizzled = t->swz && !(t->w & (t->w - 1)) && !(t->h & (t->h - 1));
        if (lin_cap < texels) {
            uint32_t *nl = (uint32_t *)realloc(lin, texels * 4u);
            if (!nl)
                return;
            lin = nl;
            lin_cap = texels;
        }
        if (t->im.w != t->w || t->im.h != t->h)
            nv2a_pb_dump_host_px(px, t->im.w, t->im.h);   /* fb_dump_host (BO-385) */
        if (t->im.w == t->w && t->im.h == t->h)
            memcpy(lin, px, texels * 4u);
        else
            nv2a_downscale_area32(px, t->im.w * 4u, t->im.w, t->im.h, (uint8_t *)lin,
                                  t->w * 4u, t->w, t->h);
        if (t->bpp == 2) {
            uint16_t *o = (uint16_t *)lin;   /* in place: each texel shrinks */
            size_t k;
            for (k = 0; k < texels; k++) {
                o[k] = nv2a_px16_pack(t->cfmt, lin[k]);   /* as the surface keeps it */
            }
        }
        if (t->bpp == 4 && t->cfmt >= 0x4 && t->cfmt <= 0x7) {
            size_t k;                        /* the X formats' alpha byte (nv2a_px32_store) */
            for (k = 0; k < texels; k++)
                lin[k] = nv2a_px32_store(t->cfmt, lin[k]);
        }
        if (swizzled) {
            xbox_swizzle_rect(dst, lin, t->w, t->h, t->bpp);
        } else {
            for (y = 0; y < t->h; y++)
                memcpy(dst + (size_t)y * t->pitch, (const uint8_t *)lin + (size_t)y * t->w * t->bpp,
                       (size_t)t->w * t->bpp);
        }
    }
    t->dirty = 0;
    target_own_reset(t);
    nvr_capture_gpu_wrote(t->addr, t->pitch * t->h);
}

/* ---- the backend --------------------------------------------------------- */

static int clear_masked(VkCommandBuffer cb, NvrTarget *t, uint32_t param, const float c[4],
                        const VkRect2D *r);

static void nvr_on_clear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    NvrTarget *t;
    VkCommandBuffer cb;
    uint32_t b[4];
    VkClearAttachment ca;
    VkClearRect cr;

    if (!(param & 0xF0) || !init() || !(t = surface()) || !nv2a_clear_box(g, t->w, t->h, b))
        return;
    if (!(cb = frame_cb()) || !pass_begin(t))
        return;
    memset(&ca, 0, sizeof ca);
    ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    nv2a_clear_rgba(g->format, g->clear_color, ca.clearValue.color.float32);
    memset(&cr, 0, sizeof cr);
    cr.rect.offset.x = (int32_t)host_x(t, b[0]);
    cr.rect.offset.y = (int32_t)host_y(t, b[1]);
    cr.rect.extent.width = host_x(t, b[2]) - host_x(t, b[0]);
    cr.rect.extent.height = host_y(t, b[3]) - host_y(t, b[1]);
    cr.layerCount = 1;
    {   /* A clear is not a zpass sample: the count goes on in a new slot. */
        int counting = s_occ_slot >= 0;
        if (counting)
            occ_pass_end();
        /* Some of R/G/B/A: only those channels (clear_masked). */
        if (nv2a_clear_all_channels(param)
                || !clear_masked(cb, t, param, ca.clearValue.color.float32, &cr.rect))
            vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
        if (counting)
            occ_query_begin();
    }
    t->dirty = 1;
    t->gen = t->drew = ++s_gen;
    nv2a_rt_own_drawn(&t->own, (uint32_t)s_flips);
    s_clears++;
}

static void nvr_on_zclear(uint32_t param)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    NvrTarget *t;
    NvrDepth *d;
    VkClearAttachment ca;
    VkClearRect cr;

    if (!(param & 3u) || !init())
        return;
    if (!(t = surface()) && !(t = surface_depth_only()))
        return;
    if (!(d = depth_target(t, nv2a_zclear_whole(g->format, param))))
        return;
    t->dt = d;
    dt_cleared(d, param);
    s_dt_whole = (param & 3u) == 3u;   /* surfsync: no seed under a whole clear */
    if (!frame_cb() || !pass_begin(t)) {
        s_dt_whole = 0;
        return;
    }
    s_dt_whole = 0;
    s_gen++;
    dt_drawn(d);
    memset(&ca, 0, sizeof ca);
    ca.aspectMask = ((param & 1u) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)
                  | ((param & 2u) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    ca.clearValue.depthStencil.depth = dt_clear_depth(d, param & 3u,
            nv2a_zclear_depth_c0(g->format, v->control0, v->zclear));
    ca.clearValue.depthStencil.stencil = v->zclear & 0xFFu;
    memset(&cr, 0, sizeof cr);
    cr.rect.extent.width = t->im.w < d->im.w ? t->im.w : d->im.w;
    cr.rect.extent.height = t->im.h < d->im.h ? t->im.h : d->im.h;
    cr.layerCount = 1;
    {
        int counting = s_occ_slot >= 0;
        if (counting)
            occ_pass_end();
        vkCmdClearAttachments(s_frame[s_slot].cb, 1, &ca, 1, &cr);
        if (counting)
            occ_query_begin();
    }
}

/* ---- passes --------------------------------------------------------------- */


static void pass_end(void)
{
    if (s_pass_rt) {
        occ_pass_end();
        vkCmdEndRendering(s_frame[s_slot].cb);
        s_pass_rt = NULL;
        s_pass_dt = NULL;
    }
}

static int s_dyn_valid;          /* the dynamic state below is the command buffer's */

/* A rendering pass on t, the open one when it is already t's. */
static int pass_begin(NvrTarget *t)
{
    VkCommandBuffer cb;
    VkRenderingAttachmentInfo att, datt;
    VkRenderingInfo ri;

    if (s_pass_rt == t && s_pass_dt == t->dt)
        return 1;
    pass_end();
    if (t->dt) {
        /* surfsync: the guest bytes newer than the depth image? */
        dt_check(t->dt, t);
        if (t->dt->seed) {
            t->dt->seed = 0;
            dt_seed_upload(t->dt);
        }
    }
    if (!(cb = frame_cb()))
        return 0;
    nvk_image_to(cb, &t->im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    memset(&att, 0, sizeof att);
    att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    att.imageView = t->im.view;
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    memset(&ri, 0, sizeof ri);
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea.extent.width = t->im.w;
    ri.renderArea.extent.height = t->im.h;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &att;
    if (t->dt) {
        NvrDepth *d = t->dt;
        nvk_image_to(cb, &d->im, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        memset(&datt, 0, sizeof datt);
        datt.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        datt.imageView = d->im.view;
        datt.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        datt.loadOp = d->fresh ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        datt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        datt.clearValue.depthStencil.depth = 1.0f;
        datt.clearValue.depthStencil.stencil = 0;
        d->fresh = 0;
        ri.pDepthAttachment = &datt;
        ri.pStencilAttachment = &datt;
        if (d->im.w < ri.renderArea.extent.width)
            ri.renderArea.extent.width = d->im.w;
        if (d->im.h < ri.renderArea.extent.height)
            ri.renderArea.extent.height = d->im.h;
    }
    vkCmdBeginRendering(cb, &ri);
    s_pass_rt = t;
    s_pass_dt = t->dt;
    s_dyn_valid = 0;
    occ_query_begin();
    return 1;
}

/* ---- the draws' device objects ------------------------------------------- */

/* D3D8_GLSL_PSCONSTS: nv2a_ps_consts, then tex_bias, bump-env and the HDR
 * word, std140 (the old backend's VkPsConsts). */
typedef struct {
    struct nv2a_ps_consts b;
    float tex_bias[4];
    float bump_mat[4][4];
    float bump_lum[4][4];
    float hdr[4];
    uint32_t sprite[4];     /* x: a point sprite (d3d8_combiners_glsl.c); w: CONTROL0 CSC (D3D8_GLSL_CSC) */
    float win[8][4];        /* the window clip in host pixels (D3D8_GLSL_WINCLIP) */
    uint32_t win_ctl[4];    /* x its mode (0 off), y the windows; z bit n stage n's
                             * depth image holds float Z, 4 + n its format is a
                             * float depth one (d3d8_combiners_glsl.c zf_*) */
    uint32_t stip[32];      /* the polygon stipple (D3D8_GLSL_STIPPLE, nv2a_stipple_host) */
    float stip_ctl[4];      /* x on, yz guest pixels a host pixel */
    float fog_fn[4];        /* the per-pixel fog (D3D8_GLSL_FOG): bias, multiplier */
    uint32_t fog_fctl[4];   /* on, func, abs, an infinite distance's factor 1 */
} NvrPsConsts;
_Static_assert(sizeof(NvrPsConsts) == 912, "D3D8_GLSL_PSCONSTS is 912 bytes");

#define NVR_VS_C_BYTES (NV2A_VS_MAX_CONSTANTS * 16)
#define NVR_VP_C_BYTES ((uint32_t)sizeof(struct nv2a_vp_consts))
#define NVR_PS_C_BYTES ((uint32_t)sizeof(NvrPsConsts))

/* A pass-through draw's vertex: attributes 0, 3, 4, 9..12. */
#define NVR_PASS_F4 7
static const int s_pass_attr[NVR_PASS_F4] = { 0, 3, 4, 9, 10, 11, 12 };

static const char s_vs_pass_glsl[] =
    "#version 450\n"
    "layout(set = 0, binding = 1, std140) uniform VpC { vec4 c[3]; uvec4 u[2]; vec4 pt; uvec4 pt_ctl; } vp;\n"
    "layout(location = 0) in vec4 a_pos;\n"
    "layout(location = 1) in vec4 a_d0;\n"
    "layout(location = 2) in vec4 a_d1;\n"
    "layout(location = 3) in vec4 a_t0;\n"
    "layout(location = 4) in vec4 a_t1;\n"
    "layout(location = 5) in vec4 a_t2;\n"
    "layout(location = 6) in vec4 a_t3;\n"
    D3D8_GLSL_VS_OUT
    "void main() {\n"
    /* Screen x, y to 1/16 pixel (nv2a_snap16), but not the corners of a
     * line drawn as a quad (pt.w 1, nv2a_lines_expand: its ends are
     * snapped already). */
    "    vec2 p = vp.pt.w != 0.0 ? a_pos.xy : trunc(a_pos.xy * 16.0) / 16.0;\n"
    "    gl_Position = vec4(p * vp.c[0].xy + vp.c[1].xy,\n"
    "                       clamp(a_pos.z * vp.c[0].z + vp.c[0].w, 0.0, 1.0), 1.0);\n"
    "    o_d0 = a_d0; o_d1 = a_d1; o_b0 = a_d0; o_b1 = a_d1;\n"
    "    o_t0 = a_t0; o_t1 = a_t1; o_t2 = a_t2; o_t3 = a_t3;\n"
    /* a line drawn as a quad carries its program's fog distance in w
     * (nv2a_lines_expand); otherwise the factor 1 */
    "    o_fog = vp.pt.w != 0.0 && vp.u[0].x != 0u ? a_pos.w : 1.0;\n"
    "    o_wz = gl_Position.z;\n"
    /* A pre-transformed point: SET_POINT_SIZE at the render scale
     * (nv2a_vp_consts_fill's pt), the hardware's square
     * (D3D8_GLSL_POINT_RULE). */
    D3D8_GLSL_POINT_VS("p", "vp.pt.x")
    "}\n";

#define FS_BASIC_GLSL(fs_in) \
    "#version 450\n" \
    D3D8_GLSL_PSCONSTS \
    fs_in \
    "layout(set = 1, binding = 0) uniform sampler2D tex0;\n" \
    "layout(location = 0) out vec4 o_color;\n" \
    D3D8_GLSL_CSC \
    "void main() {\n" \
    D3D8_GLSL_WINCLIP \
    "    vec4 c = " D3D8_GLSL_D0 ";\n" \
    "    if (pc.tex_mode.x == 4u) {\n" \
    "        c *= clamp(i_t0, 0.0, 1.0);\n" \
    "    } else if (pc.tex_mode.x != 0u) {\n" \
    "        vec2 uv = i_t0.xy;\n" \
    "        if (pc.tex_mode.x == 1u && i_t0.w != 0.0 && i_t0.w != 1.0) uv /= i_t0.w;\n" \
    "        c *= texture(tex0, uv * pc.tex_scale[0].xy + pc.tex_scale[0].zw, pc.tex_bias.x);\n" \
    "    }\n" \
    "    c.rgb = nv_csc(c.rgb);\n" \
    "    if (pc.atest.z != 0u) {\n" \
    "        float ref = uintBitsToFloat(pc.atest.x);\n" \
    "        uint a = uint(clamp(c.a, 0.0, 1.0) * 255.0 + 0.5), r = uint(ref * 255.0 + 0.5);\n" \
    "        bool ok = true;\n" \
    "        uint f = pc.atest.y;\n" \
    "        if      (f == 1u) ok = false;\n" \
    "        else if (f == 2u) ok = a <  r;\n" \
    "        else if (f == 3u) ok = a == r;\n" \
    "        else if (f == 4u) ok = a <= r;\n" \
    "        else if (f == 5u) ok = a >  r;\n" \
    "        else if (f == 6u) ok = a != r;\n" \
    "        else if (f == 7u) ok = a >= r;\n" \
    "        if (!ok) discard;\n" \
    "    }\n" \
    "    o_color = c;\n" \
    "}\n"
static const char s_fs_basic_glsl[] = FS_BASIC_GLSL(D3D8_GLSL_FS_IN);
/* The same with the colours flat (SET_SHADE_MODE FLAT, nv2a_flat_pv). */
static const char s_fs_basic_flat_glsl[] = FS_BASIC_GLSL(D3D8_GLSL_FS_IN_FLAT);
/* Both with SET_CONTROL0 bit 20 clear (nv2a_tex_perspective): screen-linear
 * inputs (D3D8_GLSL_FS_IN_AFFINE), as the combiners' NV2A_RC_AFFINE. */
static const char s_fs_basic_aff_glsl[] = FS_BASIC_GLSL(D3D8_GLSL_FS_IN_AFFINE);
static const char s_fs_basic_aff_flat_glsl[] = FS_BASIC_GLSL(D3D8_GLSL_FS_IN_AFFINE_FLAT);

static VkDescriptorSetLayout s_dsl[2];
static VkPipelineLayout s_playout;
static VkDescriptorPool   s_dpool;
static VkDescriptorSet    s_set1_black;   /* four black stages (slice 2a) */
static struct nvk_image   s_black;
static VkSampler          s_smp_point;
static VkShaderModule     s_vs_pass, s_fs_basic, s_fs_basic_flat;
static VkShaderModule     s_gs_wbuf;     /* nvk_wbuf_gs_glsl, or none */
static int clip_range_on(void);
static VkShaderModule     s_fs_basic_aff, s_fs_basic_aff_flat;
/* The basic fragment shader, smooth or flat: no combiners, MODULATE. */
#define FS_IS_BASIC(m) ((m) == s_fs_basic || (m) == s_fs_basic_flat \
                        || (m) == s_fs_basic_aff || (m) == s_fs_basic_aff_flat)
static VkDeviceSize       s_ub_align = 256;
static uint64_t           s_draws, s_draw_skips[8];
enum { SKIP_NO_IDX, SKIP_NO_VS, SKIP_NO_RT, SKIP_NO_PRIM, SKIP_RING, SKIP_PSO, SKIP_SCISSOR,
       SKIP_MASKED };

static uint32_t fnv32(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint32_t h = 2166136261u;
    while (n--)
        h = (h ^ *b++) * 16777619u;
    return h;
}

static VkShaderModule module_from_glsl(enum nvk_stage stage, const char *src, const char *what)
{
    char err[2048];
    const uint32_t *w;
    size_t n;
    int compiled;
    VkShaderModuleCreateInfo ci;
    VkShaderModule m = VK_NULL_HANDLE;
    static int said;

    if (!nvk_glsl_spirv(stage, src, &w, &n, &compiled, err, sizeof err)) {
        if (said++ < 4)
            fprintf(stderr, LOGP "%s: GLSL compile failed: %s\n", what, err);
        return VK_NULL_HANDLE;
    }
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = n * 4;
    ci.pCode = w;
    if (vkCreateShaderModule(s_dev, &ci, NULL, &m) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return m;
}

static int draw_init(void)
{
    VkDescriptorSetLayoutBinding b[4];
    VkDescriptorSetLayoutCreateInfo li;
    VkPipelineLayoutCreateInfo pl;
    VkDescriptorPoolSize ps[2];
    VkDescriptorPoolCreateInfo pi;
    VkDescriptorSetAllocateInfo ai;
    VkSamplerCreateInfo si;
    int i, f;

    s_ub_align = C->props.limits.minUniformBufferOffsetAlignment;
    if (s_ub_align < 16)
        s_ub_align = 16;
    /* Set 0: the vertex program's constants, nv2a_vp_consts, the fragment
     * constants, each a dynamic uniform buffer. Set 1: four stages. */
    memset(b, 0, sizeof b);
    for (i = 0; i < 3; i++) {
        b[i].binding = (uint32_t)i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        b[i].descriptorCount = 1;
        b[i].stageFlags = i < 2 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        if (i == 1 && C->geom_f64)
            b[i].stageFlags |= VK_SHADER_STAGE_GEOMETRY_BIT;
    }
    memset(&li, 0, sizeof li);
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = 3;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(s_dev, &li, NULL, &s_dsl[0]) != VK_SUCCESS)
        return 0;
    memset(b, 0, sizeof b);
    for (i = 0; i < 4; i++) {
        b[i].binding = (uint32_t)i;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    li.bindingCount = 4;
    if (vkCreateDescriptorSetLayout(s_dev, &li, NULL, &s_dsl[1]) != VK_SUCCESS)
        return 0;
    memset(&pl, 0, sizeof pl);
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 2;
    pl.pSetLayouts = s_dsl;
    if (vkCreatePipelineLayout(s_dev, &pl, NULL, &s_playout) != VK_SUCCESS)
        return 0;
    ps[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    ps[0].descriptorCount = 3 * NVR_FRAMES;
    ps[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    ps[1].descriptorCount = 4;
    memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = NVR_FRAMES + 1;
    pi.poolSizeCount = 2;
    pi.pPoolSizes = ps;
    if (vkCreateDescriptorPool(s_dev, &pi, NULL, &s_dpool) != VK_SUCCESS)
        return 0;
    /* Each frame's rings, and its set 0 over its constants ring. */
    for (f = 0; f < NVR_FRAMES; f++) {
        VkDescriptorBufferInfo bi[3];
        VkWriteDescriptorSet w;
        static const VkBufferUsageFlags use[3] = {
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
            VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT };
        for (i = 0; i < 3; i++)
            if (!nvk_buffer_new(&s_frame[f].ring[i], s_ring_size[i], use[i],
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                return 0;
        memset(&ai, 0, sizeof ai);
        ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        ai.descriptorPool = s_dpool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &s_dsl[0];
        if (vkAllocateDescriptorSets(s_dev, &ai, &s_frame[f].set0) != VK_SUCCESS)
            return 0;
        {
            VkDescriptorPoolSize tp;
            VkDescriptorPoolCreateInfo tpi;
            tp.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            tp.descriptorCount = 4 * 8192;
            memset(&tpi, 0, sizeof tpi);
            tpi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            tpi.maxSets = 8192;
            tpi.poolSizeCount = 1;
            tpi.pPoolSizes = &tp;
            if (vkCreateDescriptorPool(s_dev, &tpi, NULL, &s_frame[f].tpool) != VK_SUCCESS)
                return 0;
        }
        for (i = 0; i < 3; i++) {
            bi[i].buffer = s_frame[f].ring[NVR_RING_UB].buf;
            bi[i].offset = 0;
            bi[i].range = i == 0 ? NVR_VS_C_BYTES : i == 1 ? NVR_VP_C_BYTES : NVR_PS_C_BYTES;
        }
        /* One write each: the bindings' stages differ. */
        for (i = 0; i < 3; i++) {
            memset(&w, 0, sizeof w);
            w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w.dstSet = s_frame[f].set0;
            w.dstBinding = (uint32_t)i;
            w.descriptorCount = 1;
            w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            w.pBufferInfo = &bi[i];
            vkUpdateDescriptorSets(s_dev, 1, &w, 0, NULL);
        }
    }
    /* Slice 2a's textures: one black texel for every stage. */
    if (!nvk_image_new(&s_black, VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 1,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    if (vkCreateSampler(s_dev, &si, NULL, &s_smp_point) != VK_SUCCESS)
        return 0;
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = s_dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s_dsl[1];
    if (vkAllocateDescriptorSets(s_dev, &ai, &s_set1_black) != VK_SUCCESS)
        return 0;
    {
        VkDescriptorImageInfo ii[4];
        VkWriteDescriptorSet w;
        for (i = 0; i < 4; i++) {
            ii[i].sampler = s_smp_point;
            ii[i].imageView = s_black.view;
            ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        memset(&w, 0, sizeof w);
        w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w.dstSet = s_set1_black;
        w.descriptorCount = 4;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = ii;
        vkUpdateDescriptorSets(s_dev, 1, &w, 0, NULL);
    }
    {
        /* The black texel, made readable now (a frame's first command). */
        VkCommandBuffer cb = frame_cb();
        VkClearColorValue zero;
        VkImageSubresourceRange rr;
        if (!cb)
            return 0;
        memset(&zero, 0, sizeof zero);
        /* RECOMP_NVR_WHITE_TEX=1: the stand-in texel white, to see slice 2a's
         * geometry against the old backend's frames. */
        if (getenv("RECOMP_NVR_WHITE_TEX"))
            zero.float32[0] = zero.float32[1] = zero.float32[2] = zero.float32[3] = 1.0f;
        memset(&rr, 0, sizeof rr);
        rr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        rr.levelCount = 1;
        rr.layerCount = 1;
        nvk_image_to(cb, &s_black, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(cb, s_black.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rr);
        nvk_image_to(cb, &s_black, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    s_vs_pass = module_from_glsl(NVK_STAGE_VERTEX, s_vs_pass_glsl, "vs_pass");
    if (nvk_wbuf_gs_glsl(clip_range_on()))
        s_gs_wbuf = module_from_glsl(NVK_STAGE_GEOMETRY, nvk_wbuf_gs_glsl(clip_range_on()), "gs_wbuf");
    s_fs_basic = module_from_glsl(NVK_STAGE_FRAGMENT, s_fs_basic_glsl, "fs_basic");
    s_fs_basic_flat = module_from_glsl(NVK_STAGE_FRAGMENT, s_fs_basic_flat_glsl, "fs_basic_flat");
    s_fs_basic_aff = module_from_glsl(NVK_STAGE_FRAGMENT, s_fs_basic_aff_glsl, "fs_basic_aff");
    s_fs_basic_aff_flat = module_from_glsl(NVK_STAGE_FRAGMENT, s_fs_basic_aff_flat_glsl,
                                           "fs_basic_aff_flat");
    return s_vs_pass && s_fs_basic && s_fs_basic_flat && s_fs_basic_aff && s_fs_basic_aff_flat;
}

/* n bytes of this frame's ring r, aligned; NULL when it is full (the caller
 * submits the frame and asks again). */
static void *ring_take(int r, VkDeviceSize n, VkDeviceSize align, VkDeviceSize *off)
{
    NvrFrame *fr = &s_frame[s_slot];
    VkDeviceSize o = (fr->ring_used[r] + align - 1) & ~(align - 1);
    if (o + n > fr->ring[r].size)
        return NULL;
    fr->ring_used[r] = o + n;
    *off = o;
    return (uint8_t *)fr->ring[r].map + o;
}

/* ---- shaders --------------------------------------------------------------- */

#define NVR_VS_CACHE 512
static struct { uint32_t hash, len; uint16_t inputs; VkShaderModule m; } s_vs[NVR_VS_CACHE];

/* BO-332, as the old backend: depth is clamped, not clipped at the near and far
 * planes, and the vertex programs cull window z outside the title's
 * SET_CLIP_MIN/MAX themselves (D3D8_GLSL_CLIP_RANGE). Off without the device's
 * depthClamp and shaderClipDistance, or with RECOMP_DEBUG=zclamp=0. */
static int clip_range_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_ZCLAMP);
        on = C && C->depth_clamp && !(e && e[0] == '0');
    }
    return on;
}

/* The tables below are shared with the pre-warm thread (see "the saved list"):
 * looked up and filled under this lock, built outside it. */
static pthread_mutex_t s_sh_mu = PTHREAD_MUTEX_INITIALIZER;
static void pc_built(int kind, uint64_t ns);
static void pc_put(uint32_t type, const void *data, uint32_t len);
static uint64_t mono_ns(void);
enum { NVR_PC_VS, NVR_PC_FS, NVR_PC_PSO };

/* Under s_sh_mu: the program's slot, or its free one; -1 when the table is full. */
static int vs_slot(uint32_t hash, uint32_t len)
{
    uint32_t i, slot = hash % NVR_VS_CACHE;
    for (i = 0; i < NVR_VS_CACHE; i++, slot = (slot + 1) % NVR_VS_CACHE)
        if (!s_vs[slot].m || (s_vs[slot].hash == hash && s_vs[slot].len == len))
            return (int)slot;
    return -1;
}

/* The module for `len` slots, built here and entered unless another thread was
 * first. `parsed` and `glsl` (65536) are the caller's. */
static VkShaderModule vs_build(const uint32_t *slots, uint32_t len, uint32_t hash, uint16_t *inputs,
                               NV2AVshProgram *parsed, char *glsl)
{
    VkShaderModule m;
    char what[32];
    int slot;

    d3d8_vsh_parse(slots, (int)len, parsed);
    snprintf(what, sizeof what, "program %08X", hash);
    if (d3d8_vsh_generate_glsl(parsed, D3D8_GLSL_SCREEN_SPACE | nvk_vsh_glsl_flags()
                               | (clip_range_on() ? D3D8_GLSL_CLIP_RANGE : 0u),
                               glsl, 65536) <= 0)
        return VK_NULL_HANDLE;
    if (!(m = module_from_glsl(NVK_STAGE_VERTEX, glsl, what)))
        return VK_NULL_HANDLE;
    pthread_mutex_lock(&s_sh_mu);
    slot = vs_slot(hash, len);
    if (slot < 0 || s_vs[slot].m) {
        VkShaderModule have = slot < 0 ? VK_NULL_HANDLE : s_vs[slot].m;
        if (slot >= 0)
            *inputs = s_vs[slot].inputs;
        pthread_mutex_unlock(&s_sh_mu);
        vkDestroyShaderModule(s_dev, m, NULL);
        return have;
    }
    s_vs[slot].m = m;
    s_vs[slot].hash = hash;
    s_vs[slot].len = len;
    s_vs[slot].inputs = parsed->inputs_read;
    *inputs = parsed->inputs_read;
    pthread_mutex_unlock(&s_sh_mu);
    return m;
}

/* The vertex program's module, made once per program (by its slots' hash). */
static VkShaderModule vs_program(const struct nv2a_pb_vsh *v, uint16_t *inputs)
{
    static NV2AVshProgram parsed;
    static char glsl[65536];
    uint32_t len = 0, hash = nv2a_vsh_program_hash(v, &len);
    uint64_t t0;
    VkShaderModule m;
    int slot;

    if (!len)
        return VK_NULL_HANDLE;
    pthread_mutex_lock(&s_sh_mu);
    slot = vs_slot(hash, len);
    if (slot >= 0 && s_vs[slot].m) {
        *inputs = s_vs[slot].inputs;
        m = s_vs[slot].m;
        pthread_mutex_unlock(&s_sh_mu);
        return m;
    }
    pthread_mutex_unlock(&s_sh_mu);
    if (slot < 0)
        return VK_NULL_HANDLE;          /* full: not drawn (the old backend's
                                         * cache is the measure of how many) */
    t0 = mono_ns();
    m = vs_build(&v->prog[v->start][0], len, hash, inputs, &parsed, glsl);
    if (m) {
        pc_built(NVR_PC_VS, mono_ns() - t0);
        pc_put(NVR_PC_VS, &v->prog[v->start][0], len * 16u);
    }
    return m;
}

static struct nv2a_stage s_stage[4];
static int stage_vol(const struct nv2a_stage *t);

static void build_stages(void)
{
    const uint32_t *regs = nv2a_pb_tex_regs();
    const uint8_t *sets = nv2a_pb_tex_regs_set();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    int n;
    for (n = 0; n < 4; n++) {
        nv2a_stage_decode(n, &regs[(0x40u * n) / 4], &sets[(0x40u * n) / 4], v->shader_set,
                          v->shader_prog, nv2a_pb_dma_resolve,
                          NV2A_STAGE_P8_PALETTE | NV2A_STAGE_PITCH_LINEAR | NV2A_STAGE_MIPS,
                          &s_stage[n]);
        if (s_stage[n].mode == 5)
            s_stage[n].mode = 0;
    }
}

/* A shadow buffer we drew, when the stage reads its bytes as depth. */
static NvrDepth *dt_for_texture(const struct nv2a_stage *t)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    int i;

    if (!t->offset || !nv2a_tex_depth_kind(t->color))
        return NULL;
    for (i = 0; i < (int)(sizeof s_dt / sizeof s_dt[0]); i++) {
        NvrDepth *d = &s_dt[i];
        if (!d->im.img || !d->sview || ((d->zeta ^ t->offset) & 0x07FFFFFFu) || d->ez)
            continue;
        if (((d->zeta ^ v->zeta_offset) & 0x07FFFFFFu) == 0
                && (v->depth_enable || v->stencil_enable))
            return NULL;
        return d;
    }
    return NULL;
}

/* A depth buffer read as A8R8G8B8 bytes (Z24S8), unless a colour target over
 * the same bytes was drawn later. */
static NvrDepth *dt_for_zcolor(const struct nv2a_stage *t)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    uint32_t off = t->offset & 0x07FFFFFFu;
    int i, j;

    if (!off || (t->color != 0x12 && t->color != 0x1E && t->color != 0x35))
        return NULL;   /* nv2a_zcolor_kind */
    for (i = 0; i < (int)(sizeof s_dt / sizeof s_dt[0]); i++) {
        NvrDepth *d = &s_dt[i];
        if (!d->im.img || !d->sview || d->zfmt != 2 || (d->zeta & 0x07FFFFFFu) != off
                || !nv2a_zcolor_kind(t->color, t->width, t->pitch, d->w) || d->ez)
            continue;
        if (((d->zeta ^ v->zeta_offset) & 0x07FFFFFFu) == 0
                && (v->depth_enable || v->stencil_enable))
            return NULL;
        for (j = 0; j < NVR_TARGETS; j++)
            if (s_rt[j].im.img && (s_rt[j].offset & 0x07FFFFFFu) == off && s_rt[j].gen > d->gen)
                return NULL;
        return d;
    }
    return NULL;
}

#define NVR_FS_CACHE 512
static struct { uint32_t key[41], h; VkShaderModule m; int valid; } s_fs[NVR_FS_CACHE];

/* What the saved list holds for a fragment shader: its key and its state. */
typedef struct { uint32_t key[41]; NV2ACombinerState st; } NvrFsDisk;

/* Under s_sh_mu: the key's slot, or its free one; -1 when the table is full. */
static int fs_slot(const uint32_t *key, uint32_t h)
{
    uint32_t i, slot = h % NVR_FS_CACHE;
    for (i = 0; i < NVR_FS_CACHE; i++, slot = (slot + 1) % NVR_FS_CACHE)
        if (!s_fs[slot].valid || !memcmp(s_fs[slot].key, key, 41 * 4))
            return (int)slot;
    return -1;
}

/* The module for a combiner state, built here and entered unless another
 * thread was first. `glsl` (65536) is the caller's. */
static VkShaderModule fs_build(const uint32_t *key, uint32_t h, const NV2ACombinerState *st, char *glsl)
{
    VkShaderModule m;
    char what[32];
    int slot;

    snprintf(what, sizeof what, "combiners %08X", h);
    if (d3d8_combiners_generate_glsl(st, glsl, 65536) <= 0)
        return VK_NULL_HANDLE;
    if (!(m = module_from_glsl(NVK_STAGE_FRAGMENT, glsl, what)))
        return VK_NULL_HANDLE;
    pthread_mutex_lock(&s_sh_mu);
    slot = fs_slot(key, h);
    if (slot < 0 || s_fs[slot].valid) {
        VkShaderModule have = slot < 0 ? VK_NULL_HANDLE : s_fs[slot].m;
        pthread_mutex_unlock(&s_sh_mu);
        vkDestroyShaderModule(s_dev, m, NULL);
        return have;
    }
    memcpy(s_fs[slot].key, key, 41 * 4);
    s_fs[slot].h = h;
    s_fs[slot].m = m;
    s_fs[slot].valid = 1;
    pthread_mutex_unlock(&s_sh_mu);
    return m;
}

/* The draw's fragment module: the combiners the registers program, or the
 * basic one. As the old backend's fs_select, less what slice 2a lacks
 * (cube maps, shadow maps, HDR, the debug views). */
/* A fragment key says all of the state: registers, then what stages and clips do. */
static void fs_state_from_key(const uint32_t *key, NV2ACombinerState *st)
{
    int n;

    memset(st, 0, sizeof *st);
    d3d8_combiners_from_regs(key, key + 8, key + 16, key + 24, key[32], key[33], key[34], key[35], st);
    st->fog_input = 1;
    for (n = 0; n < 4; n++) {
        st->tex_signed[n] = (uint8_t)(((key[36] >> (4 * n)) & 0xFu)
                    | (((key[36] >> (16 + 2 * n)) & 1u) ? NV2A_RC_TEX_INSET : 0u)
                    | (((key[36] >> (17 + 2 * n)) & 1u) ? NV2A_RC_TEX_BORDER_P : 0u)
                    | (((key[36] >> (24 + 2 * n)) & 1u) ? NV2A_RC_TEX_MIN_LIN : 0u)
                    | (((key[36] >> (25 + 2 * n)) & 1u) ? NV2A_RC_TEX_MIN_MIP : 0u));
        st->clip_mode[n] = (uint8_t)((key[38] >> (4 * n)) & 0xFu);
        st->tex_shadow[n] = (uint8_t)(key[40] >> (8 * n));
        st->dot_map[n] = n ? (uint8_t)((key[37] >> (4 * (n - 1))) & 0xFu) : 0;
    }
    st->alpha_kill = (uint8_t)(key[38] >> 16);
    st->wbuffer = (uint8_t)(key[39] >> 16);
    st->tex_border = (uint8_t)(key[39] >> 24);
    st->input_tex[2] = (uint8_t)((key[37] >> 16) & 0xFu);
    st->input_tex[3] = (uint8_t)((key[37] >> 20) & 0xFu);
}

static VkShaderModule fs_select(const struct nv2a_pb_vsh *v)
{
    static char glsl[65536];
    NV2ACombinerState st;
    uint32_t key[41], modes = 0, signs = 0, shadows = 0, borders = 0, h;
    uint64_t t0;
    VkShaderModule m;
    int fslot;
    int n, wbuf, dm;

    if (!(v->rc_set && (v->rc_ctl & 0xFF))) {
        if (!nv2a_tex_perspective(v->control0))
            return nv2a_flat_pv(v) ? s_fs_basic_aff_flat : s_fs_basic_aff;
        return nv2a_flat_pv(v) ? s_fs_basic_flat : s_fs_basic;
    }
    for (n = 0; n < 4; n++) {
        uint32_t m = (uint32_t)s_stage[n].mode;
        if (s_stage[n].raw_mode == 5)
            m = 5;
        else if (m == 3 && s_stage[n].cube)
            m = 3;
        else if (m == 3)
            m = NV2A_TEXMODE_CUBE_2D;   /* CUBEMAP with a 2D texture (xemu #1622) */
        else if ((m == 6 || m == 7) && n > 0)
            ;
        else if ((s_stage[n].raw_mode == 15 || s_stage[n].raw_mode == 16) && n > 0)
            m = (uint32_t)s_stage[n].raw_mode;
        else if (s_stage[n].raw_mode == 17 && (n == 1 || n == 2))
            m = 17;
        else if (s_stage[n].raw_mode == 9 && n >= 2)
            m = 9;
        else if ((dm = nv2a_stage_dot_mode(&s_stage[n], n, stage_vol(&s_stage[n]))) >= 0)
            m = (uint32_t)dm;   /* BRDF, DOT_ZW, the reflect and STR modes */
        else if (stage_vol(&s_stage[n]))
            m = 2;          /* PROJECT3D of a volume: a sampler3D (vol_bind) */
        else if (m && m != 4)
            m = 1;
        modes |= m << (5 * n);
        /* Every sampled stage, cube maps and volumes too: their images are
         * uploaded offset (cube_bind, vol_bind) as the 2D ones. */
        if (m == 1 || m == 2 || m == 3 || m == 6 || m == 7 || m == 9 || m == 15 || m == 16
                || (m >= NV2A_TEXMODE_DOT_RFLCT_DIFF && m <= NV2A_TEXMODE_DOT_STR_CUBE)
                || m == NV2A_TEXMODE_DOT_RFLCT_SPEC_CONST
                || m == NV2A_TEXMODE_CUBE_2D || m >= NV2A_TEXMODE_DOT_RFLCT_DIFF_2D)
            signs |= (uint32_t)nv2a_tex_signed_mask(s_stage[n].filter) << (4 * n);
        if (m == 1 || m == 2 || m == 3 || m == 6 || m == 7 || m == 9 || m == 15 || m == 16
                || (m >= NV2A_TEXMODE_DOT_RFLCT_DIFF && m <= NV2A_TEXMODE_DOT_STR_CUBE)
                || m == NV2A_TEXMODE_DOT_RFLCT_SPEC_CONST || m >= NV2A_TEXMODE_CUBE_2D) {
            /* The border colour (tex_border; a volume's p in signs bit
             * 17 + 2n), on every sampled stage; a texture's own border
             * texels (bit 16 + 2n, NV2A_RC_TEX_INSET) where it is sampled
             * as 2D or 3D (a cube's faces are cropped: cube_bind). */
            uint32_t bb = nv2a_stage_border_bits(&s_stage[n]);
            borders |= (bb & 3u) << (2 * n);
            if ((bb & 8u) && (m == 2 || m == 13))
                signs |= 1u << (17 + 2 * n);
            if (s_stage[n].inset_w && !nv2a_stage_cube_bound(&s_stage[n], n))
                signs |= 1u << (16 + 2 * n);
            /* A cube map's MIN filter, for the zero direction (bit 24 + 2n
             * tent, 25 + 2n mips: NV2A_RC_TEX_MIN_LIN / _MIP). */
            if (m == 3 && nv2a_stage_cube_bound(&s_stage[n], n)) {
                if (nv2a_tex_filter_linear(s_stage[n].filter, 0))
                    signs |= 1u << (24 + 2 * n);
                if (nv2a_tex_filter_mip(s_stage[n].filter) && s_stage[n].levels > 1)
                    signs |= 1u << (25 + 2 * n);
            }
        }
        if (m == 1 && (s_stage[n].raw_mode == 1 || s_stage[n].raw_mode == 2)) {
            int kind = nv2a_tex_depth_kind(s_stage[n].color);
            if (kind)
                shadows |= (uint32_t)(kind | ((v->shadow_func & 7u) << 2)
                                      | (s_stage[n].raw_mode == 2 ? 0x20u : 0u)
                                      | (dt_for_texture(&s_stage[n]) ? 0x40u : 0u)) << (8 * n);
            else if (s_stage[n].raw_mode == 1 && dt_for_zcolor(&s_stage[n]))
                shadows |= (0x80u | 0x40u | 2u
                            | (nv2a_tex_filter_linear(s_stage[n].filter, 1) ? 0x04u : 0u)
                            | (s_stage[n].color == 0x35 ? 0x08u : 0u)) << (8 * n);
        }
    }
    memcpy(key, v->rc_cicw, 32);
    memcpy(key + 8, v->rc_aicw, 32);
    memcpy(key + 16, v->rc_cocw, 32);
    memcpy(key + 24, v->rc_aocw, 32);
    key[32] = v->rc_ctl;
    key[33] = v->rc_fcw0;
    key[34] = v->rc_fcw1;
    key[35] = modes;
    key[36] = signs;
    key[37] = v->shader_ctl & 0x00FF0FFFu;
    key[38] = v->clip_plane_mode
            | (nv2a_alpha_kill_mask(s_stage, nv2a_pb_gpu_state()->flips) << 16);
    wbuf = (v->control0 & (1u << 16)) && v->clip_max > 0.0f ? NV2A_RC_WBUFFER : 0;
    if (nv2a_flat_pv(v))
        wbuf |= NV2A_RC_FLAT;           /* the colours flat (D3D8_GLSL_FS_IN_FLAT) */
    if (!nv2a_tex_perspective(v->control0))
        wbuf |= NV2A_RC_AFFINE;         /* screen-linear inputs (D3D8_GLSL_FS_IN_AFFINE) */
    if (s_wbuf_mode && (wbuf & NV2A_RC_WBUFFER))   /* wbuf_earlyz: E, not w */
        wbuf = (wbuf & ~NV2A_RC_WBUFFER) | (s_wbuf_mode == 2 ? NV2A_RC_WBUF_E : 0u);
    key[39] = (uint32_t)wbuf << 16 | borders << 24;
    key[40] = shadows;
    h = fnv32(key, sizeof key);
    pthread_mutex_lock(&s_sh_mu);
    fslot = fs_slot(key, h);
    if (fslot < 0 || s_fs[fslot].valid) {
        VkShaderModule have = fslot < 0 ? VK_NULL_HANDLE : s_fs[fslot].m;
        pthread_mutex_unlock(&s_sh_mu);
        return have;
    }
    pthread_mutex_unlock(&s_sh_mu);
    fs_state_from_key(key, &st);
    t0 = mono_ns();
    m = fs_build(key, h, &st, glsl);
    if (m) {
        NvrFsDisk dk;
        pc_built(NVR_PC_FS, mono_ns() - t0);
        memset(&dk, 0, sizeof dk);
        memcpy(dk.key, key, sizeof key);
        dk.st = st;
        pc_put(NVR_PC_FS, &dk, sizeof dk);
    }
    return m;
}

/* ---- pipelines -------------------------------------------------------------- */

typedef struct {
    uint64_t vs, fs;
    uint32_t nf4, topo, wmask, depth;   /* topo: nv2a_topology, bits 8-9 the
                                         * polygon mode (NV2A_POLY_*), TOPO_GS */
    uint32_t blend[4];          /* enable, src, dst, VkBlendOp */
} NvrPsoKey;

#define TOPO_GS 0x400u          /* with s_gs_wbuf (nv2a_pb_vsh.wbuf_tri_offset 2) */

static VkPipelineCache s_pcache;
#define NVR_PSO_CACHE 2048
static struct { NvrPsoKey k; VkPipeline p; } s_pso[NVR_PSO_CACHE];

static VkBlendOp blend_op(uint32_t eq)
{
    switch (eq) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B:
    case 0xF005: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default:     return VK_BLEND_OP_ADD;
    }
}

static VkBlendFactor blend_factor(uint32_t gl, int alpha)
{
    static const VkBlendFactor map[NV2A_BF_UNKNOWN + 1] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE,
        VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE,
    };
    uint32_t bf = nv2a_blend_from_gl(gl);
    return map[alpha ? nv2a_blend_for_alpha(bf) : bf];
}

static VkPipeline pipeline_new(const NvrPsoKey *k)
{
    VkPipelineShaderStageCreateInfo ss[3];
    VkVertexInputBindingDescription vb;
    VkVertexInputAttributeDescription va[NV2A_VS_MAX_INPUTS];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfo pr;
    VkGraphicsPipelineCreateInfo gp;
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipeline p = VK_NULL_HANDLE;
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    };
    uint32_t i;

    memset(ss, 0, sizeof ss);
    ss[0].sType = ss[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ss[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    ss[0].module = (VkShaderModule)(uintptr_t)k->vs;
    ss[0].pName = "main";
    ss[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    ss[1].module = (VkShaderModule)(uintptr_t)k->fs;
    ss[1].pName = "main";
    ss[2] = ss[0];
    ss[2].stage = VK_SHADER_STAGE_GEOMETRY_BIT;
    ss[2].module = s_gs_wbuf;
    if ((k->topo & TOPO_GS) && !s_gs_wbuf)
        return VK_NULL_HANDLE;          /* a saved one, from a device that had it */
    memset(&vb, 0, sizeof vb);
    vb.stride = k->nf4 * 16u;
    for (i = 0; i < k->nf4; i++) {
        va[i].location = i;
        va[i].binding = 0;
        va[i].format = VK_FORMAT_R32G32B32A32_SFLOAT;
        va[i].offset = i * 16u;
    }
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = k->nf4 ? 1 : 0;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = k->nf4;
    vi.pVertexAttributeDescriptions = va;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = (k->topo & 0xFFu) == NV2A_TOPO_POINTS ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                : (k->topo & 0xFFu) == NV2A_TOPO_LINES ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    /* SET_FRONT/BACK_POLYGON_MODE (nv2a_poly_plan), where the device can. */
    rs.polygonMode = !C->fill_non_solid ? VK_POLYGON_MODE_FILL
                   : ((k->topo >> 8) & 3u) == NV2A_POLY_LINE ? VK_POLYGON_MODE_LINE
                   : ((k->topo >> 8) & 3u) == NV2A_POLY_POINT ? VK_POLYGON_MODE_POINT
                   : VK_POLYGON_MODE_FILL;
    rs.depthClampEnable = clip_range_on() ? VK_TRUE : VK_FALSE;   /* BO-332 */
    rs.lineWidth = 1.0f;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    memset(&cba, 0, sizeof cba);
    cba.blendEnable = (k->blend[0] & 1u) ? VK_TRUE : VK_FALSE;
    if (k->blend[0] & 1u) {
        cba.srcColorBlendFactor = blend_factor(k->blend[1], 0);
        cba.dstColorBlendFactor = blend_factor(k->blend[2], 0);
        cba.srcAlphaBlendFactor = blend_factor(k->blend[1], 1);
        cba.dstAlphaBlendFactor = blend_factor(k->blend[2], 1);
        cba.colorBlendOp = (VkBlendOp)k->blend[3];
        cba.alphaBlendOp = (VkBlendOp)k->blend[3];
    }
    cba.colorWriteMask = ((k->wmask & 0x00FF0000u) ? 0 : VK_COLOR_COMPONENT_R_BIT)
                       | ((k->wmask & 0x0000FF00u) ? 0 : VK_COLOR_COMPONENT_G_BIT)
                       | ((k->wmask & 0x000000FFu) ? 0 : VK_COLOR_COMPONENT_B_BIT)
                       | ((k->wmask & 0xFF000000u) ? 0 : VK_COLOR_COMPONENT_A_BIT);
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    /* SET_LOGIC_OP (nv2a_blend_key0): it replaces blending, as Vulkan's
     * does. Without the logicOp feature the draw is a plain copy. */
    if ((k->blend[0] & 2u) && C->logic_op) {
        cb.logicOpEnable = VK_TRUE;
        cb.logicOp = (VkLogicOp)((k->blend[0] >> 4) & 0xFu);
    }
    memset(&dy, 0, sizeof dy);
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = (uint32_t)(sizeof dyn / sizeof dyn[0]);
    dy.pDynamicStates = dyn;
    memset(&pr, 0, sizeof pr);
    pr.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    pr.colorAttachmentCount = 1;
    pr.pColorAttachmentFormats = &cf;
    pr.depthAttachmentFormat = k->depth ? C->depth_format : VK_FORMAT_UNDEFINED;
    pr.stencilAttachmentFormat = k->depth ? C->depth_format : VK_FORMAT_UNDEFINED;
    memset(&gp, 0, sizeof gp);
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.pNext = &pr;
    gp.stageCount = (k->topo & TOPO_GS) ? 3 : 2;
    gp.pStages = ss;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &dy;
    gp.layout = s_playout;
    if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &gp, NULL, &p) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return p;
}

/* Under s_sh_mu: the key's slot, or its free one; -1 when the table is full. */
static int pso_slot(const NvrPsoKey *k)
{
    uint32_t i, slot = fnv32(k, sizeof *k) % NVR_PSO_CACHE;
    for (i = 0; i < NVR_PSO_CACHE; i++, slot = (slot + 1) % NVR_PSO_CACHE)
        if (!s_pso[slot].p || !memcmp(&s_pso[slot].k, k, sizeof *k))
            return (int)slot;
    return -1;
}

/* The pipeline for a key, built here and entered unless another thread was first. */
static VkPipeline pso_build(const NvrPsoKey *k)
{
    VkPipeline p = pipeline_new(k);
    int slot;

    if (!p)
        return VK_NULL_HANDLE;
    pthread_mutex_lock(&s_sh_mu);
    slot = pso_slot(k);
    if (slot < 0 || s_pso[slot].p) {
        VkPipeline have = slot < 0 ? VK_NULL_HANDLE : s_pso[slot].p;
        pthread_mutex_unlock(&s_sh_mu);
        vkDestroyPipeline(s_dev, p, NULL);
        return have;
    }
    s_pso[slot].k = *k;
    s_pso[slot].p = p;
    pthread_mutex_unlock(&s_sh_mu);
    return p;
}

/* A pipeline as the saved list holds it: its shaders by what they are, not by
 * this run's handles. fs_h 0: the basic fragment shader. */
typedef struct {
    uint32_t vs_hash, vs_len, fs_h, pad;
    uint32_t nf4, topo, wmask, depth;
    uint32_t blend[4];
} NvrPsoDisk;

static int pso_disk(const NvrPsoKey *k, NvrPsoDisk *d)
{
    int i, found = k->vs == (uint64_t)(uintptr_t)s_vs_pass;

    memset(d, 0, sizeof *d);        /* vs_len 0: the pass-through vertex shader */
    pthread_mutex_lock(&s_sh_mu);
    for (i = 0; i < NVR_VS_CACHE && !found; i++)
        if (s_vs[i].m && (uint64_t)(uintptr_t)s_vs[i].m == k->vs) {
            d->vs_hash = s_vs[i].hash;
            d->vs_len = s_vs[i].len;
            found = 1;
        }
    if (found && (k->fs == (uint64_t)(uintptr_t)s_fs_basic_flat
                  || k->fs == (uint64_t)(uintptr_t)s_fs_basic_aff
                  || k->fs == (uint64_t)(uintptr_t)s_fs_basic_aff_flat))
        found = 0;                      /* no saved form: built at start */
    else if (found && k->fs != (uint64_t)(uintptr_t)s_fs_basic) {
        found = 0;
        for (i = 0; i < NVR_FS_CACHE && !found; i++)
            if (s_fs[i].valid && (uint64_t)(uintptr_t)s_fs[i].m == k->fs) {
                d->fs_h = s_fs[i].h;
                found = 1;
            }
    }
    pthread_mutex_unlock(&s_sh_mu);
    d->nf4 = k->nf4;
    d->topo = k->topo;
    d->wmask = k->wmask;
    d->depth = k->depth;
    memcpy(d->blend, k->blend, sizeof d->blend);
    return found;
}

/* ---- the saved list ---------------------------------------------------------
 *
 * Xbox shaders are only known once the title sends them, so a first playthrough
 * compiles them mid-frame. What was built is remembered as keys (nv2a_pcache.h),
 * and the next start builds them on a thread of its own before the title asks,
 * so a driver update doesn't bring the stutter back; the driver's pipeline cache
 * is saved beside it and makes that quick. Draw-time builds are counted, which is
 * the first-run stutter measured. */
static nv2a_pcache *s_pcf;
static char s_blob_path[1100];
static uint32_t s_pso_new;           /* built since the blob was last saved */
static uint32_t s_blob_n;            /* of them, those the save under way writes */
static int s_blob_saving;
static uint64_t s_built_n[3], s_built_ns[3], s_built_max[3], s_warm_n[3], s_warm_ms;

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void pc_built(int kind, uint64_t ns)
{
    s_built_n[kind]++;
    s_built_ns[kind] += ns;
    if (ns > s_built_max[kind])
        s_built_max[kind] = ns;
    if (kind == NVR_PC_PSO)
        __atomic_fetch_add(&s_pso_new, 1, __ATOMIC_RELAXED);
}

static void pc_put(uint32_t type, const void *data, uint32_t len)
{
    if (s_pcf)
        nv2a_pcache_put(s_pcf, type, data, len);
}

struct nvr_blob_hdr {
    char     magic[8];
    uint32_t vendor, device, driver, len;
    uint64_t fnv;
};

static void blob_load(void)
{
    VkPipelineCacheCreateInfo ci;
    struct nvr_blob_hdr h;
    void *data = NULL;
    FILE *f;
    int bad = 0;

    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    if (s_blob_path[0] && (f = fopen(s_blob_path, "rb")) != NULL) {
        if (fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, "NVRPCB1", 8)
                && h.vendor == C->props.vendorID && h.device == C->props.deviceID
                && h.driver == C->props.driverVersion && (data = malloc(h.len)) != NULL
                && fread(data, 1, h.len, f) == h.len
                && nv2a_fnv64(data, h.len, NV2A_FNV64_INIT) == h.fnv) {
            ci.initialDataSize = h.len;
            ci.pInitialData = data;
        } else {
            bad = 1;
        }
        fclose(f);
        if (bad) {
            fprintf(stderr, LOGP "pipeline cache: %s is damaged or another driver's: removed\n",
                    s_blob_path);
            remove(s_blob_path);
        }
    }
    if (vkCreatePipelineCache(s_dev, &ci, NULL, &s_pcache) != VK_SUCCESS)
        s_pcache = VK_NULL_HANDLE;
    fprintf(stderr, LOGP "pipeline cache: %zu bytes from disk\n", ci.initialDataSize);
    free(data);
}

static void *blob_save_main(void *arg)
{
    size_t n = 0;
    char tmp[1110];
    void *data;
    int ok = 0;
    (void)arg;

    if (vkGetPipelineCacheData(s_dev, s_pcache, &n, NULL) == VK_SUCCESS && n
            && (data = malloc(n)) != NULL) {
        if (vkGetPipelineCacheData(s_dev, s_pcache, &n, data) == VK_SUCCESS) {
            struct nvr_blob_hdr h;
            FILE *f;
            memset(&h, 0, sizeof h);
            memcpy(h.magic, "NVRPCB1", 8);
            h.vendor = C->props.vendorID;
            h.device = C->props.deviceID;
            h.driver = C->props.driverVersion;
            h.len = (uint32_t)n;
            h.fnv = nv2a_fnv64(data, n, NV2A_FNV64_INIT);
            snprintf(tmp, sizeof tmp, "%s.tmp", s_blob_path);
            if ((f = fopen(tmp, "wb")) != NULL) {
                ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(data, 1, n, f) == n;
                ok = fclose(f) == 0 && ok && nv2a_replace_file(tmp, s_blob_path);
                if (!ok)
                    remove(tmp);
            }
        }
        free(data);
    }
    if (!ok)                            /* still to be saved */
        __atomic_fetch_add(&s_pso_new, s_blob_n, __ATOMIC_RELAXED);
    __atomic_store_n(&s_blob_saving, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* In the background: reading the blob out can take a while. */
static void blob_save(int wait)
{
    pthread_t th;

    if (!s_pcache || !s_blob_path[0] || !__atomic_load_n(&s_pso_new, __ATOMIC_ACQUIRE)
            || __atomic_exchange_n(&s_blob_saving, 1, __ATOMIC_ACQ_REL))
        return;
    s_blob_n = __atomic_exchange_n(&s_pso_new, 0, __ATOMIC_ACQ_REL);
    if (wait || pthread_create(&th, NULL, blob_save_main, NULL) != 0)
        blob_save_main(NULL);
    else
        pthread_detach(th);
}

static const char *s_pre_list, *s_pre_xbe;
static int s_pre_rc;
static int s_warm_stop, s_warm_running, s_warm_finished;
static unsigned s_warm_done, s_warm_total;
static pthread_t s_warm_th;

/* Builds everything on the list. A draw that gets there first just wins. */
static void *prewarm_main(void *arg)
{
    static NV2AVshProgram parsed;
    static char glsl[65536];
    uint64_t t0 = mono_ns();
    size_t n = nv2a_pcache_count(s_pcf), i;
    int pass;

    (void)arg;
    nv2a_pcache_lower_priority();
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < n && !__atomic_load_n(&s_warm_stop, __ATOMIC_ACQUIRE); i++) {
            uint32_t type, len;
            const void *d;
            if (!nv2a_pcache_get(s_pcf, i, &type, &d, &len))
                break;
            if ((pass == 0) == (type != NVR_PC_PSO))
                __atomic_fetch_add(&s_warm_done, 1, __ATOMIC_RELAXED);
            if (pass == 0 && type == NVR_PC_VS && len >= 16 && len % 16 == 0
                    && len <= NV2A_VSH_SLOTS * 16u) {
                uint32_t hash = 2166136261u, k;
                uint16_t in = 0;
                for (k = 0; k < len / 4u; k++)      /* nv2a_vsh_program_hash */
                    hash = (hash ^ ((const uint32_t *)d)[k]) * 16777619u;
                if (vs_build((const uint32_t *)d, len / 16u, hash, &in, &parsed, glsl))
                    s_warm_n[NVR_PC_VS]++;
            } else if (pass == 0 && type == NVR_PC_FS && len == sizeof(NvrFsDisk)) {
                static NvrFsDisk dk;
                memcpy(&dk, d, sizeof dk);
                if (fs_build(dk.key, fnv32(dk.key, sizeof dk.key), &dk.st, glsl))
                    s_warm_n[NVR_PC_FS]++;
            } else if (pass == 1 && type == NVR_PC_PSO && len == sizeof(NvrPsoDisk)) {
                NvrPsoDisk dk;
                NvrPsoKey k;
                int j, ok = 1;
                memcpy(&dk, d, sizeof dk);
                memset(&k, 0, sizeof k);
                pthread_mutex_lock(&s_sh_mu);
                j = dk.vs_len ? vs_slot(dk.vs_hash, dk.vs_len) : -1;
                if (!dk.vs_len)
                    k.vs = (uint64_t)(uintptr_t)s_vs_pass;
                else if (j >= 0 && s_vs[j].m)
                    k.vs = (uint64_t)(uintptr_t)s_vs[j].m;
                else
                    ok = 0;
                if (!dk.fs_h) {
                    k.fs = (uint64_t)(uintptr_t)s_fs_basic;
                } else {
                    k.fs = 0;
                    for (j = 0; j < NVR_FS_CACHE; j++)
                        if (s_fs[j].valid && s_fs[j].h == dk.fs_h)
                            k.fs = (uint64_t)(uintptr_t)s_fs[j].m;
                    ok = ok && k.fs;
                }
                pthread_mutex_unlock(&s_sh_mu);
                if (!ok)
                    continue;
                k.nf4 = dk.nf4;
                k.topo = dk.topo;
                k.wmask = dk.wmask;
                k.depth = dk.depth;
                memcpy(k.blend, dk.blend, sizeof k.blend);
                if (pso_build(&k))
                    s_warm_n[NVR_PC_PSO]++;
            }
        }
    }
    s_warm_ms = (mono_ns() - t0) / 1000000u;
    fprintf(stderr, LOGP "pre-warm: %llu vertex, %llu fragment, %llu pipelines from the list in"
            " %llu ms\n", (unsigned long long)s_warm_n[0], (unsigned long long)s_warm_n[1],
            (unsigned long long)s_warm_n[2], (unsigned long long)s_warm_ms);
    __atomic_fetch_add(&s_pso_new, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s_warm_finished, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* ---- a shipped list: where the shaders are in the player's own executable ----
 *
 * Repositories and releases hold no compiled shaders and no game code. A list
 * (tools/nvr_replay/list_make.py) names each word of a vertex program and each
 * combiner register by its offset in one exact XBE, with a hash of the result, and
 * adds the state around them, so the player's machine reads the words from their own
 * copy and builds them on their GPU. Another XBE, or a word that doesn't check, is
 * skipped: those shaders just build during play.
 *
 * File, little endian: "NVRPTR1" with its NUL, u32 xbe size, u64 fnv64 of the xbe, u32 counts of
 * vertex, fragment and pipeline records. Vertex: u32 slots, u64 fnv64 of the slots,
 * u32 offset[slots * 4], 0xFFFFFFFF for a zero word. Fragment: u64 fnv64 of the 35
 * registers, u32 offset[35], u32 state[6] (key[35..40]). Pipeline: an NvrPsoDisk. */
#define NVR_LIST_ZERO 0xFFFFFFFFu

static uint8_t *file_read(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = NULL;
    long sz;

    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (sz = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0
            && (b = (uint8_t *)malloc((size_t)sz)) != NULL) {
        if (fread(b, 1, (size_t)sz, f) == (size_t)sz) {
            *n = (size_t)sz;
        } else {
            free(b);
            b = NULL;
        }
    }
    fclose(f);
    return b;
}

static int word_at(const uint8_t *xbe, size_t xn, uint32_t off, uint32_t *w)
{
    if (off == NVR_LIST_ZERO) {
        *w = 0;
        return 1;
    }
    if ((size_t)off + 4 > xn)
        return 0;
    memcpy(w, xbe + off, 4);
    return 1;
}

/* The list's records into the key list. How many it holds and how many checked in *got. */
static int list_apply(const char *list, const char *xbe_path, unsigned *got)
{
    size_t ln = 0, xn = 0, at = 28;
    uint8_t *l = file_read(list, &ln), *x = file_read(xbe_path, &xn);
    uint32_t nv = 0, nf = 0, np = 0, xs = 0, i;
    uint64_t xh = 0;
    unsigned ok = 0, bad = 0;
    int rc = -1;

#define TAKE(p, sz) do { if (at + (sz) > ln) goto out; memcpy((p), l + at, (sz)); at += (sz); } while (0)
    if (!l || !x || ln < 28 || memcmp(l, "NVRPTR1", 8)) {
        fprintf(stderr, LOGP "shader list: can't read %s or %s\n", list, xbe_path);
        goto out;
    }
    memcpy(&xs, l + 8, 4);
    memcpy(&xh, l + 12, 8);
    memcpy(&nv, l + 20, 4);
    memcpy(&nf, l + 24, 4);
    at = 28;
    TAKE(&np, 4);
    if (xs != xn || xh != nv2a_fnv64(x, xn, NV2A_FNV64_INIT)) {
        fprintf(stderr, LOGP "shader list: %s isn't for this executable; shaders build during play\n", list);
        rc = -2;
        goto out;
    }
    for (i = 0; i < nv; i++) {
        static uint32_t w[NV2A_VSH_SLOTS * 4];
        uint32_t slots = 0, k, off, good = 1;
        uint64_t h = 0;
        TAKE(&slots, 4);
        TAKE(&h, 8);
        if (!slots || slots > NV2A_VSH_SLOTS)
            goto out;
        for (k = 0; k < slots * 4; k++) {
            TAKE(&off, 4);
            if (!word_at(x, xn, off, &w[k]))
                good = 0;
        }
        if (good && nv2a_fnv64(w, slots * 16u, NV2A_FNV64_INIT) == h) {
            pc_put(NVR_PC_VS, w, slots * 16u);
            ok++;
        } else {
            bad++;
        }
    }
    for (i = 0; i < nf; i++) {
        NvrFsDisk dk;
        uint32_t k, off, good = 1;
        uint64_t h = 0;
        memset(&dk, 0, sizeof dk);
        TAKE(&h, 8);
        for (k = 0; k < 35; k++) {
            TAKE(&off, 4);
            if (!word_at(x, xn, off, &dk.key[k]))
                good = 0;
        }
        TAKE(&dk.key[35], 6 * 4);
        if (good && nv2a_fnv64(dk.key, 35 * 4, NV2A_FNV64_INIT) == h) {
            fs_state_from_key(dk.key, &dk.st);
            pc_put(NVR_PC_FS, &dk, sizeof dk);
            ok++;
        } else {
            bad++;
        }
    }
    for (i = 0; i < np; i++) {
        NvrPsoDisk dk;
        TAKE(&dk, sizeof dk);
        pc_put(NVR_PC_PSO, &dk, sizeof dk);
        ok++;
    }
#undef TAKE
    fprintf(stderr, LOGP "shader list: %u records from %s, %u didn't check\n", ok, list, bad);
    if (got)
        *got = ok;
    rc = 0;
out:
    free(l);
    free(x);
    return rc;
}

/* The way out (nvk_backend_quiesce): no thread in Vulkan when the driver's own
 * exit runs, and the cache on disk. The pre-warm ends at its next pipeline;
 * 0 when that takes longer than timeout_ms. Any number of times. */
static int nvr_quiesce(int timeout_ms)
{
    uint64_t end = mono_ns() + (uint64_t)timeout_ms * 1000000ull;
    struct timespec ts = { 0, 1000000 };

    __atomic_store_n(&s_warm_stop, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&s_warm_running, __ATOMIC_ACQUIRE)
           && !__atomic_load_n(&s_warm_finished, __ATOMIC_ACQUIRE)) {
        if (mono_ns() >= end) {
            fprintf(stderr, LOGP "the pre-warm still runs after %d ms\n", timeout_ms);
            return 0;
        }
        nanosleep(&ts, NULL);
    }
    if (__atomic_exchange_n(&s_warm_running, 0, __ATOMIC_ACQ_REL))
        pthread_join(s_warm_th, NULL);
    while (__atomic_load_n(&s_blob_saving, __ATOMIC_ACQUIRE)) {
        if (mono_ns() >= end)
            return 0;
        nanosleep(&ts, NULL);
    }
    blob_save(1);
    return 1;
}

static void quiesce_or_save(int timeout_ms)
{
    if (!nvr_quiesce(timeout_ms))
        blob_save(1);
}

/* The window's way out, before the process's exit takes the driver down. */
static void nvr_quit_hook(int stage)
{
    if (stage == RECOMP_QUIT_SETTLE)
        __atomic_store_n(&s_warm_stop, 1, __ATOMIC_RELEASE);
#if !defined(__ANDROID__)               /* there the teardown asks itself, in its own time */
    else if (stage == RECOMP_QUIT_HELPERS)
        quiesce_or_save(2500);
#endif
}

static void pc_stop(void)
{
    quiesce_or_save(5000);
}

/* After draw_init: the driver's cache, the list and its thread. */
static void pc_start(void)
{
    char dir[1024], path[1100], msg[256], ver[160];

    if (!nvk_cache_dir(dir, sizeof dir)) {
        fprintf(stderr, LOGP "no disk cache for pipelines\n");
        blob_load();
        return;
    }
    snprintf(s_blob_path, sizeof s_blob_path, "%s/nvr_pipeline_%04X_%04X.bin", dir,
             C->props.vendorID, C->props.deviceID);
    blob_load();
    snprintf(path, sizeof path, "%s/nvr_pipelines.bin", dir);
    /* What the keys mean, not the build: a rebuild keeps the list. */
    snprintf(ver, sizeof ver, "nvr pipelines 1; NvrPsoDisk %zu; NvrFsDisk %zu; vsh slots %d",
             sizeof(NvrPsoDisk), sizeof(NvrFsDisk), (int)NV2A_VSH_SLOTS);
    s_pcf = nv2a_pcache_open(path, ver, msg, sizeof msg);
    fprintf(stderr, LOGP "pipeline list: %s: %s\n", path, msg);
    {
        const char *l = s_pre_list ? s_pre_list : getenv("RECOMP_NVR_SHADER_LIST");
        const char *x = s_pre_xbe ? s_pre_xbe : getenv("RECOMP_NVR_SHADER_XBE");
        if (s_pcf && l && *l && x && *x) {
            s_pre_rc = list_apply(l, x, NULL);
            /* What was put is only read back at open. */
            nv2a_pcache_close(s_pcf);
            s_pcf = nv2a_pcache_open(path, ver, msg, sizeof msg);
        }
    }
    s_warm_total = s_pcf ? (unsigned)nv2a_pcache_count(s_pcf) : 0;
    if (s_warm_total && pthread_create(&s_warm_th, NULL, prewarm_main, NULL) == 0)
        s_warm_running = 1;
    nvk_set_backend_quiesce(nvr_quiesce);
    recomp_quit_hook_add(nvr_quit_hook);
    atexit(pc_stop);
}

static int draw_init_all(void)
{
    if (!draw_init())
        return 0;
    pc_start();
    return 1;
}

static VkPipeline pipeline(VkShaderModule vs, VkShaderModule fs, uint32_t nf4,
                           enum nv2a_topology topo, int pmode)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    NvrPsoKey k;
    uint64_t t0;
    VkPipeline p;
    int slot;

    memset(&k, 0, sizeof k);
    k.vs = (uint64_t)(uintptr_t)vs;
    k.fs = (uint64_t)(uintptr_t)fs;
    k.nf4 = nf4;
    k.topo = (uint32_t)topo | ((uint32_t)pmode << 8);
    /* topo is after nv2a_prim_to_list_pv: strips, fans, quads and polygons are
     * TRIANGLES too */
    if (s_gs_wbuf && topo == NV2A_TOPO_TRIANGLES && nv2a_pb_vsh_state()->wbuf_tri_offset == 2)
        k.topo |= TOPO_GS;
    k.wmask = nv2a_color_keep_for_surface(g->color_keep, g->format);
    k.depth = s_pass_dt ? 1u : 0u;
    k.blend[0] = nv2a_blend_key0(g->blend_enable, g->logic_op_enable, g->logic_op);
    k.blend[1] = (k.blend[0] & 1u) ? nv2a_blend_gl_for_draw(g->blend_sfactor, g->format, g->blend_equation) : 0u;
    k.blend[2] = (k.blend[0] & 1u) ? nv2a_blend_gl_for_draw(g->blend_dfactor, g->format, g->blend_equation) : 0u;
    k.blend[3] = (k.blend[0] & 1u) ? (uint32_t)blend_op(g->blend_equation) : 0u;
    pthread_mutex_lock(&s_sh_mu);
    slot = pso_slot(&k);
    if (slot < 0 || s_pso[slot].p) {
        VkPipeline have = slot < 0 ? VK_NULL_HANDLE : s_pso[slot].p;
        pthread_mutex_unlock(&s_sh_mu);
        return have;
    }
    pthread_mutex_unlock(&s_sh_mu);
    t0 = mono_ns();
    p = pso_build(&k);
    if (p) {
        NvrPsoDisk dk;
        pc_built(NVR_PC_PSO, mono_ns() - t0);
        if (pso_disk(&k, &dk))
            pc_put(NVR_PC_PSO, &dk, sizeof dk);
    }
    return p;
}

/* ---- textures ------------------------------------------------------------- */

/* An image the GPU may still read: freed when this frame's slot comes round. */
static void retire_image(struct nvk_image *im)
{
    NvrFrame *fr = retire_slot();
    if (!im->img)
        return;
    if (fr->ngarbage == fr->garbage_cap) {
        int cap = fr->garbage_cap ? fr->garbage_cap * 2 : 64;
        struct nvk_image *g = (struct nvk_image *)realloc(fr->garbage, (size_t)cap * sizeof *g);
        if (!g) {
            frame_submit(1, "nvr retire");
            nvk_image_free(im);
            memset(im, 0, sizeof *im);
            return;
        }
        fr->garbage = g;
        fr->garbage_cap = cap;
    }
    fr->garbage[fr->ngarbage++] = *im;
    memset(im, 0, sizeof *im);
}

#define NVR_TEX 1024
typedef struct {
    uint32_t offset, color, w, h, pitch, levels, palette, pal_len;
    uint8_t  sgn, cut;          /* the signed-channel XOR and mip cut-out applied */
    uint64_t hash;              /* of its bytes (and palette) at the upload */
    uint32_t checked;           /* the flip its hash was last checked at */
    uint32_t rep;               /* nv2a_texrep_apply's generation; 0: nothing replaced */
    uint32_t up_scale;          /* its image is this many times the title's size; 0: the same */
    uint8_t  bc;                /* its image is the guest's DXT as BC1/2/3 (tex_bc_want) */
    uint8_t  young;             /* uploaded since its last bind: hashed again at the next */
    uint64_t last_use;
    struct nvk_image im;
} NvrTex;
static NvrTex   s_tex[NVR_TEX];
static uint32_t *s_texels;
static size_t   s_texels_cap;
static uint64_t s_tex_uploads, s_tex_syncs, s_rtt_binds, s_vtx_syncs, s_blit_drops;
static uint32_t s_bind_scale;   /* the up_scale of the texture tex_bind last returned */

static uint64_t tex_hash(const uint8_t *mem, const struct nv2a_stage *t, uint32_t bytes)
{
    uint64_t h = nv2a_tex_hash(mem + t->offset, bytes, NV2A_TEX_HASH_SEED);
    if (t->color == NV2A_TEX_P8)
        h ^= nv2a_tex_hash(mem + t->palette, t->pal_len * 4u, NV2A_TEX_HASH_SEED) * 31u;
    return h;
}

/* Guest DXT1/3/5 as BC1/2/3 (RECOMP_DEBUG=tex_bc), as the Vulkan backend's
 * tex_upload_bc: the guest's blocks copied as they are, its levels one
 * after another in whole blocks. Only when nothing here needs the texels: no
 * replacement (nv2a_texrep), no alpha-test levels, no signed channels. */
static VkFormat dxt_bc_format(uint32_t color)
{
    return color == 0x0C ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK
         : color == 0x0E ? VK_FORMAT_BC2_UNORM_BLOCK
         : color == 0x0F ? VK_FORMAT_BC3_UNORM_BLOCK : VK_FORMAT_UNDEFINED;
}

static int tex_bc_want(const struct nv2a_stage *t, uint8_t sgn, uint32_t cut)
{
    const char *e;
    if (dxt_bc_format(t->color) == VK_FORMAT_UNDEFINED || sgn || cut || !C->bc_dxt)
        return 0;
    e = recomp_env(RENV_TEX_BC);
    return !(e && *e == '0') && !nv2a_texrep_candidate(t->color, t->width, t->height);
}

static int tex_upload_bc(const struct nv2a_stage *t, NvrTex *e)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bb = d3d8_format_dxt_block_bytes(t->color), l;
    VkBufferImageCopy r[16];
    VkDeviceSize off;
    VkCommandBuffer cb;
    uint8_t *p;
    size_t n = 0, at = 0;

    for (l = 0; l < t->levels && l < 16; l++) {
        uint32_t w = nv2a_tex_level_dim(t->width, l), h = nv2a_tex_level_dim(t->height, l);
        n += (size_t)((w + 3u) / 4u) * ((h + 3u) / 4u) * bb;
    }
    pass_end();
    if (!frame_cb() || !(p = stage((VkDeviceSize)n, &off)) || !(cb = frame_cb()))
        return 0;
    memcpy(p, mem + t->offset, n);
    if (!nvk_image_new(&e->im, dxt_bc_format(t->color), t->width, t->height, t->levels,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    memset(r, 0, sizeof r);
    for (l = 0; l < t->levels && l < 16; l++) {
        uint32_t w = nv2a_tex_level_dim(t->width, l), h = nv2a_tex_level_dim(t->height, l);
        r[l].bufferOffset = off + at;
        r[l].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r[l].imageSubresource.mipLevel = l;
        r[l].imageSubresource.layerCount = 1;
        r[l].imageExtent.width = w;
        r[l].imageExtent.height = h;
        r[l].imageExtent.depth = 1;
        at += (size_t)((w + 3u) / 4u) * ((h + 3u) / 4u) * bb;
    }
    nvk_image_to(cb, &e->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cb, s_frame[s_slot].stage.buf, e->im.img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, l, r);
    nvk_image_to(cb, &e->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    e->bc = 1;
    s_tex_uploads++;
    return 1;
}

/* Texels of every level into a new image (stage, copy, readable). */
static int tex_upload(const struct nv2a_stage *t, uint8_t sgn, uint32_t cut, NvrTex *e)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    size_t n = nv2a_tex_texels(t->width, t->height, t->levels);
    const uint32_t *pal = NULL;
    VkBufferImageCopy r[16];
    VkDeviceSize off;
    VkCommandBuffer cb;
    uint8_t *p;
    uint32_t l, iw = t->width, ih = t->height, levels = t->levels;
    size_t at = 0;

    if (tex_bc_want(t, sgn, cut) && tex_upload_bc(t, e))
        return 1;
    if (e->im.img) {           /* a BC image made, its copy not: decoded instead */
        retire_image(&e->im);
        e->bc = 0;
    }
    if (n > s_texels_cap) {
        uint32_t *q = (uint32_t *)realloc(s_texels, n * 4);
        if (!q)
            return 0;
        s_texels = q;
        s_texels_cap = n;
    }
    if (t->color == NV2A_TEX_P8)
        pal = (const uint32_t *)(mem + t->palette);
    nv2a_tex_decode(mem + t->offset, t->color, t->width, t->height, t->pitch, t->levels,
                    pal, pal ? t->pal_len : 0, s_texels);
    e->rep = nv2a_texrep_apply(mem + t->offset, t->color, t->width, t->height, t->pitch,
                               t->levels, s_texels);
    /* A registered picture that also comes larger (nv2a_texrep_hires): that
     * one, with its levels down to the title's size, so a prompt drawn at
     * twice the size stays sharp at a higher render scale. */
    if (e->rep) {
        unsigned hf = 0;
        const uint32_t *hi = nv2a_texrep_hires(mem + t->offset, t->color, t->width, t->height,
                                               t->pitch, &hf);
        if (hi && hf >= 2 && hf <= 4) {
            uint32_t hl = hf == 4 ? 3u : 2u;
            size_t hn = nv2a_tex_texels(t->width * hf, t->height * hf, hl);
            uint32_t *q = hn > s_texels_cap ? (uint32_t *)realloc(s_texels, hn * 4) : s_texels;
            if (q) {
                static int said;
                if (hn > s_texels_cap) {
                    s_texels = q;
                    s_texels_cap = hn;
                }
                memcpy(s_texels, hi, (size_t)t->width * hf * t->height * hf * 4);
                iw = t->width * hf;
                ih = t->height * hf;
                levels = hl;
                n = hn;
                nv2a_texscale_mips(s_texels, iw, ih, levels);
                e->up_scale = hf;
                if (said++ < 8)
                    fprintf(stderr, LOGP "texrep: %ux%u texture at 0x%08X uploaded from its"
                            " x%u picture\n", t->width, t->height, t->offset, hf);
            }
        }
    }
    if (!e->up_scale) (void)nv2a_texmip_apply(mem + t->offset, t->color, t->width, t->height, t->pitch,
                            t->levels, cut, s_texels);
    if (sgn && !e->up_scale) {
        uint32_t x = nv2a_tex_signed_xor(sgn);
        size_t i;
        for (i = 0; i < n; i++)
            s_texels[i] ^= x;
    }
    pass_end();
    if (!frame_cb() || !(p = stage((VkDeviceSize)n * 4u, &off)) || !(cb = frame_cb()))
        return 0;
    memcpy(p, s_texels, n * 4u);
    if (!nvk_image_new(&e->im, VK_FORMAT_B8G8R8A8_UNORM, iw, ih, levels,
                       VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                       VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    memset(r, 0, sizeof r);
    for (l = 0; l < levels && l < 16; l++) {
        uint32_t w = nv2a_tex_level_dim(iw, l), h = nv2a_tex_level_dim(ih, l);
        r[l].bufferOffset = off + at * 4u;
        r[l].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r[l].imageSubresource.mipLevel = l;
        r[l].imageSubresource.layerCount = 1;
        r[l].imageExtent.width = w;
        r[l].imageExtent.height = h;
        r[l].imageExtent.depth = 1;
        at += (size_t)w * h;
    }
    nvk_image_to(cb, &e->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cb, s_frame[s_slot].stage.buf, e->im.img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, l, r);
    nvk_image_to(cb, &e->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s_tex_uploads++;
    return 1;
}

/* What is owed to guest memory over a range, written oldest first
 * (nv2a_owed_sort): ghosts, depth buffers and colour targets can share bytes.
 * Whether the title rewrote one's is asked of all of them before any is
 * written, which would look like that to the next. */
enum { OWED_GHOST, OWED_DEPTH, OWED_COLOUR };
#define NVR_DEPTHS ((int)(sizeof s_dt / sizeof s_dt[0]))
#define OWED_MAX (NVR_GHOSTS + sizeof s_dt / sizeof s_dt[0] + NVR_TARGETS)

static int owe(struct nv2a_owed *owed, int no, int kind, int i, uint64_t at)
{
    owed[no].at = at;
    owed[no].kind = kind;
    owed[no].i = i;
    return no + 1;
}

/* The ghosts and (surfsync: depth read as bytes) the depth buffers. */
static int owed_under(struct nv2a_owed *owed, uint32_t lo, uint32_t n, int drawing)
{
    int i, no = 0;
    for (i = 0; i < NVR_GHOSTS; i++) {
        NvrTarget *g = &s_ghost[i];
        uint32_t glo = g->addr & 0x07FFFFFFu;
        if (g->im.img && lo < glo + g->pitch * g->h && glo < lo + n && !target_stale(g))
            no = owe(owed, no, OWED_GHOST, i, g->drew);
    }
    for (i = 0; i < NVR_DEPTHS; i++)
        if (dt_owes(&s_dt[i], lo, n, drawing) && (s_dt[i].fresh || !dt_stale(&s_dt[i])))
            no = owe(owed, no, OWED_DEPTH, i, s_dt[i].drew);
    return no;
}

/* Returns the colour targets written. */
static uint32_t owed_write(struct nv2a_owed *owed, int no)
{
    uint32_t synced = 0;
    int k;
    nv2a_owed_sort(owed, no);
    for (k = 0; k < no; k++) {
        if (owed[k].kind == OWED_GHOST) {
            ghost_flush(&s_ghost[owed[k].i]);
        } else if (owed[k].kind == OWED_DEPTH) {
            dt_write_back(&s_dt[owed[k].i]);
        } else {
            nvr_sync_target(&s_rt[owed[k].i]);
            synced++;
        }
    }
    return synced;
}

/* The GPU is about to read guest bytes lo .. lo + n (a texture, a vertex
 * array): what this backend holds newer over them goes there first -- a
 * ghost, a depth buffer (read as bytes), a colour target drawn since its
 * last write-back. `keep` (the draw's own target) is synced but never
 * dropped as stale. `drawing`: for a draw (dt_owes). Returns the colour
 * targets written back. */
static uint32_t guest_read_sync(uint32_t lo, uint32_t n, NvrTarget *keep, int drawing)
{
    struct nv2a_owed owed[OWED_MAX];
    uint32_t hi = lo + n;
    int i, no;

    if (!n)
        return 0;
    no = owed_under(owed, lo, n, drawing);
    for (i = 0; i < NVR_TARGETS; i++) {
        NvrTarget *rt = &s_rt[i];
        uint32_t rlo = rt->addr & 0x07FFFFFFu;
        if (rt->im.img && !rt->scratch && rt->dirty && lo < rlo + rt->pitch * rt->h && rlo < hi
                && (rt == keep || !target_stale(rt)))
            no = owe(owed, no, OWED_COLOUR, i, rt->drew);
    }
    return owed_write(owed, no);
}

/* When a cached texture's bytes are hashed again: once a flip, and again
 * after the 2D engine has copied into guest memory (nv2a_pb_blit_generation),
 * so a picture a title builds by copies is seen the frame it is built in. */
static uint32_t tex_check_stamp(void)
{
    static uint32_t flips = ~0u, blits = ~0u, stamp;
    uint32_t f = nv2a_pb_gpu_state()->flips, b = nv2a_pb_blit_generation();
    if (f != flips || b != blits) {
        flips = f;
        blits = b;
        stamp++;
    }
    return stamp;
}

/* The stage's texture as an image view: cached by where and how it is laid
 * out, its bytes hashed again once a flip. A target drawn over those bytes
 * since its last write-back is written back first. */
#define NVR_TEX_HINTS 4096
static uint16_t s_tex_hint[NVR_TEX_HINTS];
#define TEX_MATCH(c) ((c)->im.img && (c)->offset == t->offset && (c)->color == t->color \
                      && (c)->w == t->width && (c)->h == t->height && (c)->pitch == t->pitch \
                      && (c)->levels == t->levels && (c)->palette == t->palette \
                      && (c)->pal_len == t->pal_len && (c)->sgn == sgn)

static VkImageView tex_bind(const struct nv2a_stage *t, uint8_t sgn, uint32_t cut)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bytes = 0, i, lo, hk, synced;
    NvrTex *e = NULL, *victim = &s_tex[0];
    uint64_t h;

    s_bind_scale = 0;
    if (t->valid && (uint64_t)t->width * t->height <= (1u << 24))
        bytes = nv2a_tex_extent(t->color, t->width, t->height, t->pitch, t->levels);
    if (!bytes)
        return s_black.view;
    lo = t->offset & 0x07FFFFFFu;
    synced = guest_read_sync(lo, bytes, NULL, 1);
    s_tex_syncs += synced;
    /* The entry this key found last before the walk: a bind is several a
     * draw, a million draws a minute. */
    hk = ((t->offset >> 4) ^ (t->offset >> 12) ^ t->color ^ ((uint32_t)sgn << 7)) & (NVR_TEX_HINTS - 1);
    if (s_tex_hint[hk] && TEX_MATCH(&s_tex[s_tex_hint[hk] - 1]))
        e = &s_tex[s_tex_hint[hk] - 1];
    for (i = 0; !e && i < NVR_TEX; i++) {
        NvrTex *c = &s_tex[i];
        if (TEX_MATCH(c)) {
            e = c;
            break;
        }
        if (!c->im.img || (victim->im.img && c->last_use < victim->last_use))
            victim = c;
    }
    s_tex_hint[hk] = (uint16_t)((e ? e : victim) - s_tex + 1);
    if (e) {
        /* Levels made for an alpha test are made once, for the first test
         * that binds it; a title fading its reference would remake them
         * every step. */
        int stale;
        if (e->cut)
            cut = e->cut;
        stale = e->cut != cut || (e->rep && e->rep != nv2a_texrep_generation())
             || e->bc != (uint8_t)tex_bc_want(t, sgn, cut);   /* tex_bc switched */
        e->last_use = s_tick;
        /* Hashed again once a flip or 2D blit (tex_check_stamp); and at the
         * first bind after an upload, so a texture the title is still
         * filling when it is first drawn -- Fable rewrote a 512x512 one
         * between two batches of the frame that made it (Xrecomp ba4917c4,
         * MIT) -- is seen the same frame, at one hash more per upload; and
         * after a target over its bytes was written back just now. */
        if (e->checked == tex_check_stamp() && !stale && !e->young && !synced) {
            s_bind_scale = e->up_scale;
            return e->im.view;
        }
        e->checked = tex_check_stamp();
        e->young = 0;
        h = tex_hash(mem, t, bytes);
        if (h == e->hash && !stale) {
            s_bind_scale = e->up_scale;
            return e->im.view;
        }
        retire_image(&e->im);
    } else {
        e = victim;
        retire_image(&e->im);
        h = tex_hash(mem, t, bytes);
    }
    memset(e, 0, sizeof *e);
    if (!tex_upload(t, sgn, cut, e)) {
        memset(e, 0, sizeof *e);
        return s_black.view;
    }
    e->offset = t->offset;
    e->color = t->color;
    e->w = t->width;
    e->h = t->height;
    e->pitch = t->pitch;
    e->levels = t->levels;
    e->palette = t->palette;
    e->pal_len = t->pal_len;
    e->sgn = sgn;
    e->cut = (uint8_t)cut;
    e->hash = h;
    e->checked = tex_check_stamp();
    e->young = 1;
    e->last_use = s_tick;
    s_bind_scale = e->up_scale;
    return e->im.view;
}

/* ---- targets sampled in place ---------------------------------------------- */

static struct nvk_image s_self;       /* a copy of the target being drawn */
static VkImageView      s_self_gb;
static VkImageView      s_self_opaque;   /* alpha 1 (X8R8G8B8) */
static VkImageView      s_self_ord[3];   /* its order_view ones */

static VkImageView view_swizzled(VkImage img, VkFormat fmt, VkComponentSwizzle r, VkComponentSwizzle g,
                                 VkComponentSwizzle b, VkComponentSwizzle a)
{
    VkImageViewCreateInfo vi;
    VkImageView v = VK_NULL_HANDLE;
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.components.r = r;
    vi.components.g = g;
    vi.components.b = b;
    vi.components.a = a;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(s_dev, &vi, NULL, &v) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return v;
}

/* im read as the 32-bit format of nv2a_tex_order's `order`, kept in v. */
static VkImageView order_view(const struct nvk_image *im, VkImageView v[3], int order,
                              const uint8_t *from)
{
    static const VkComponentSwizzle c[4] = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G,
                                             VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_A };
    if (!v[order - 1])
        v[order - 1] = view_swizzled(im->img, im->format, c[from[0]], c[from[1]], c[from[2]],
                                     c[from[3]]);
    return v[order - 1];
}

/* Its image readable by a shader: outside any pass. */
static void to_sampled(struct nvk_image *im)
{
    VkCommandBuffer cb;
    if (im->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        return;
    pass_end();
    if ((cb = frame_cb()) != VK_NULL_HANDLE)
        nvk_image_to(cb, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

/* ---- volume textures: vol_bind in the Vulkan backend ------------------------
 *
 * A stage whose program samples PROJECT3D a texture of DIMENSIONALITY 3: a 3D
 * image of its levels, decoded from guest memory (nv2a_tex_decode_volume),
 * sampled by the combiners' sampler3D. Cached by layout, re-hashed when
 * tex_check_stamp moves; a change makes a new image. */
#define NVR_VOLS 16
typedef struct {
    uint32_t offset, color, w, h, d, levels, palette, checked;
    uint32_t sgn;               /* nv2a_tex_signed_mask the texels carry */
    uint64_t hash, last_use;
    struct nvk_image im;
} NvrVol;
static NvrVol s_vol[NVR_VOLS];
static struct nvk_image s_black_vol;

static int stage_vol(const struct nv2a_stage *t)
{
    return t->mode && (t->raw_mode == 2 || t->raw_mode == 13) && t->dims == 3 && !t->cube
        && nv2a_tex_size_from_format(t->color) && !nv2a_tex_depth_kind(t->color);
}

/* Every level of texels (packed, nv2a_tex_volume_texels) into im. */
static int vol_upload(struct nvk_image *im, uint32_t w, uint32_t h, uint32_t d,
                      uint32_t levels, const uint32_t *px)
{
    VkBufferImageCopy r[16];
    VkDeviceSize off;
    VkCommandBuffer cb;
    size_t n = nv2a_tex_volume_texels(w, h, d, levels), at = 0;
    uint8_t *p;
    uint32_t l;

    pass_end();
    if (!frame_cb() || !(p = stage((VkDeviceSize)n * 4u, &off)) || !(cb = frame_cb()))
        return 0;
    memcpy(p, px, n * 4u);
    memset(r, 0, sizeof r);
    for (l = 0; l < levels && l < 16; l++) {
        uint32_t lw = nv2a_tex_level_dim(w, l), lh = nv2a_tex_level_dim(h, l);
        uint32_t ld = nv2a_tex_level_dim(d, l);
        r[l].bufferOffset = off + at * 4u;
        r[l].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r[l].imageSubresource.mipLevel = l;
        r[l].imageSubresource.layerCount = 1;
        r[l].imageExtent.width = lw;
        r[l].imageExtent.height = lh;
        r[l].imageExtent.depth = ld;
        at += (size_t)lw * lh * ld;
    }
    nvk_image_to(cb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cb, s_frame[s_slot].stage.buf, im->img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, l, r);
    nvk_image_to(cb, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 1;
}

static VkImageView black_vol(void)
{
    if (!s_black_vol.img) {
        static const uint32_t px = 0xFF000000u;
        if (!nvk_image_new_3d(&s_black_vol, VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 1, 1,
                              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return s_black.view;        /* a 2D view: invalid there, but never NULL */
        if (!vol_upload(&s_black_vol, 1, 1, 1, 1, &px))
            return s_black.view;
    }
    return s_black_vol.view;
}

static VkImageView vol_bind(const struct nv2a_stage *t, uint8_t sgn)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint32_t *pal = t->color == NV2A_TEX_P8 ? (const uint32_t *)(mem + t->palette) : NULL;
    uint32_t w = t->width, h = t->height, d = t->depth, levels = t->levels, bytes, i;
    NvrVol *e = NULL, *victim = &s_vol[0];
    size_t n = nv2a_tex_volume_texels(w, h, d, levels);
    uint64_t hh;

    bytes = nv2a_tex_volume_extent(t->color, w, h, d, levels);
    if (!bytes || n > (1u << 24))
        return black_vol();
    for (i = 0; i < NVR_VOLS; i++) {
        NvrVol *c = &s_vol[i];
        if (c->im.img && c->offset == t->offset && c->color == t->color && c->w == w
                && c->h == h && c->d == d && c->levels == levels && c->palette == t->palette
                && c->sgn == sgn) {
            e = c;
            break;
        }
        if (!c->im.img || (victim->im.img && c->last_use < victim->last_use))
            victim = c;
    }
    if (e && e->checked == tex_check_stamp()) {
        e->last_use = s_tick;
        return e->im.view;
    }
    hh = tex_hash(mem, t, bytes);
    if (e) {
        e->checked = tex_check_stamp();
        e->last_use = s_tick;
        if (hh == e->hash)
            return e->im.view;
        retire_image(&e->im);
    } else {
        e = victim;
        retire_image(&e->im);
    }
    memset(e, 0, sizeof *e);
    if (n > s_texels_cap) {
        uint32_t *q = (uint32_t *)realloc(s_texels, n * 4);
        if (!q)
            return black_vol();
        s_texels = q;
        s_texels_cap = n;
    }
    nv2a_tex_decode_volume(mem + t->offset, t->color, w, h, d, levels, pal,
                           pal ? t->pal_len : 0, s_texels);
    if (sgn) {                  /* signed channels offset by 128, as tex_upload */
        uint32_t x = nv2a_tex_signed_xor(sgn);
        size_t i2;
        for (i2 = 0; i2 < n; i2++)
            s_texels[i2] ^= x;
    }
    if (!nvk_image_new_3d(&e->im, VK_FORMAT_B8G8R8A8_UNORM, w, h, d, levels,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return black_vol();
    if (!vol_upload(&e->im, w, h, d, levels, s_texels)) {
        retire_image(&e->im);
        memset(e, 0, sizeof *e);
        return black_vol();
    }
    e->offset = t->offset;
    e->color = t->color;
    e->w = w;
    e->h = h;
    e->d = d;
    e->levels = levels;
    e->palette = t->palette;
    e->sgn = sgn;
    e->hash = hh;
    e->checked = tex_check_stamp();
    e->last_use = s_tick;
    s_tex_uploads++;
    return e->im.view;
}

/* ---- cube maps: cube_bind in the old backend -------------------------------
 *
 * The six faces sit face_stride apart. A face this renderer drew is copied
 * from its target whenever it was drawn since the last copy; the others decode
 * from guest memory, re-checked once a flip; a change makes a new cube, so a
 * frame in flight keeps the one it used. */
#define NVR_CUBES 8
typedef struct {
    uint32_t offset, color, width, levels, side;    /* side: host face size */
    uint32_t sgn;               /* nv2a_tex_signed_mask the decoded faces carry */
    uint32_t checked, used;
    uint64_t hash;
    uint64_t face_gen[6];
    struct nvk_image im;
} NvrCube;
static NvrCube s_cube[NVR_CUBES];
static uint32_t s_cube_clock;
static struct nvk_image s_black_cube;

static int cube_face_upload(struct nvk_image *im, uint32_t face, uint32_t level, uint32_t w,
                            const void *px)
{
    VkBufferImageCopy r;
    VkDeviceSize off;
    VkCommandBuffer cb;
    uint8_t *p;

    if (!(p = stage((VkDeviceSize)w * w * 4u, &off)) || !(cb = frame_cb()))
        return 0;
    memcpy(p, px, (size_t)w * w * 4u);
    if (im->layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
        nvk_image_to(cb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&r, 0, sizeof r);
    r.bufferOffset = off;
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.imageSubresource.mipLevel = level;
    r.imageSubresource.baseArrayLayer = face;
    r.imageSubresource.layerCount = 1;
    r.imageExtent.width = w;
    r.imageExtent.height = w;
    r.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cb, s_frame[s_slot].stage.buf, im->img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    return 1;
}

static VkImageView black_cube(void)
{
    if (!s_black_cube.img) {
        static const uint32_t px = 0xFF000000u;
        uint32_t f;
        pass_end();
        if (!nvk_image_new_cube(&s_black_cube, VK_FORMAT_B8G8R8A8_UNORM, 1, 1,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return s_black.view;        /* a 2D view: invalid there, but never NULL */
        for (f = 0; f < 6; f++)
            cube_face_upload(&s_black_cube, f, 0, 1, &px);
        if (frame_cb())
            nvk_image_to(frame_cb(), &s_black_cube, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    return s_black_cube.view;
}

static NvrTarget *cube_face_rt(uint32_t addr, uint32_t w)
{
    int i;
    for (i = 0; i < NVR_TARGETS; i++) {
        NvrTarget *rt = &s_rt[i];
        if (!rt->im.img || rt->scratch || ((rt->addr ^ addr) & 0x07FFFFFFu)
                || rt->w < w || rt->h < w || target_stale(rt))
            continue;
        return rt;
    }
    return NULL;
}

static VkImageView cube_bind(const struct nv2a_stage *t, uint8_t sgn)
{
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint32_t *pal = t->color == NV2A_TEX_P8 ? (const uint32_t *)(mem + t->palette) : NULL;
    NvrTarget *frt[6];
    /* w: the faces as stored; fw: as sampled (a face with its own border,
     * nv2a_inset_dim, is cropped to its centre, one level). */
    uint32_t w = t->width, fw = t->inset_w ? t->inset_w : t->width, side = fw;
    uint32_t levels, stride, bytes, f, l;
    NvrCube *e = NULL, *victim = &s_cube[0];
    VkCommandBuffer cb;
    int any = 0, all = 1, fresh = 0, ncopy = 0, i;

    if (!w || t->width != t->height || (uint64_t)w * w * 6u > (1u << 24))
        return black_cube();
    stride = nv2a_tex_face_stride(t->color, w, w, t->pitch, t->fmt_levels);
    bytes = nv2a_tex_extent(t->color, w, w, t->pitch, t->levels);
    if (!bytes)
        return black_cube();
    for (f = 0; f < 6; f++) {
        frt[f] = cube_face_rt(t->offset + f * stride, w);
        if (frt[f]) {
            any = 1;
            side = (uint32_t)((uint64_t)fw * frt[f]->im.w / frt[f]->w);
        } else {
            all = 0;
        }
    }
    levels = any || t->inset_w ? 1u : t->levels;
    for (i = 0; i < NVR_CUBES; i++) {
        NvrCube *c = &s_cube[i];
        if (c->im.img && c->offset == t->offset && c->color == t->color
                && c->width == w && c->levels == levels && c->sgn == sgn) {
            e = c;
            break;
        }
        if (!c->im.img || (victim->im.img && c->used < victim->used))
            victim = c;
    }
    if (!e) {
        e = victim;
        retire_image(&e->im);
        memset(e, 0, sizeof *e);
        e->offset = t->offset;
        e->color = t->color;
        e->width = w;
        e->levels = levels;
        e->sgn = sgn;
        fresh = 1;
    }
    if (e->side != side)
        fresh = 1;
    if (!all && (fresh || e->checked != tex_check_stamp())) {
        uint64_t h = NV2A_TEX_HASH_SEED;
        for (f = 0; f < 6; f++)
            if (!frt[f])
                h = h * 31u + nv2a_tex_hash(mem + t->offset + f * stride, bytes,
                                            NV2A_TEX_HASH_SEED);
        if (pal)
            h ^= nv2a_tex_hash(mem + t->palette, t->pal_len * 4u, NV2A_TEX_HASH_SEED) * 31u;
        e->checked = tex_check_stamp();
        if (h != e->hash)
            fresh = 1;
        e->hash = h;
    }
    if (fresh) {
        size_t n = nv2a_tex_texels(w, w, levels);
        int uploaded = 0;

        pass_end();
        retire_image(&e->im);
        memset(&e->im, 0, sizeof e->im);
        e->side = side;
        memset(e->face_gen, 0, sizeof e->face_gen);
        if (!nvk_image_new_cube(&e->im, VK_FORMAT_B8G8R8A8_UNORM, side, levels,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return black_cube();
        if (n > s_texels_cap) {
            uint32_t *q = (uint32_t *)realloc(s_texels, n * 4);
            if (!q)
                return black_cube();
            s_texels = q;
            s_texels_cap = n;
        }
        for (f = 0; f < 6; f++) {
            const uint32_t *src = s_texels;
            if (frt[f])
                continue;
            nv2a_tex_decode(mem + t->offset + f * stride, t->color, w, w, t->pitch,
                            levels, pal, pal ? t->pal_len : 0, s_texels);
            if (sgn) {          /* signed channels offset by 128, as tex_upload */
                uint32_t x = nv2a_tex_signed_xor(sgn);
                size_t i2;
                for (i2 = 0; i2 < n; i2++)
                    s_texels[i2] ^= x;
            }
            if (t->inset_w) {   /* its own border (nv2a_inset_dim): the centre */
                uint32_t y2;
                for (y2 = 0; y2 < fw; y2++)
                    memmove(s_texels + (size_t)y2 * fw, s_texels + (size_t)(y2 + 4u) * w + 4u,
                            (size_t)fw * 4u);
            }
            if (side != fw) {   /* beside drawn faces at render.scale: upscaled */
                uint8_t *up = (uint8_t *)malloc((size_t)side * side * 4u);
                if (up) {
                    nv2a_resample_nearest32((const uint8_t *)s_texels, fw * 4u, fw, fw, up,
                                            side * 4u, side, side);
                    uploaded |= cube_face_upload(&e->im, f, 0, side, up);
                    free(up);
                }
                continue;
            }
            for (l = 0; l < levels; l++) {
                uint32_t lw = nv2a_tex_level_dim(fw, l);
                uploaded |= cube_face_upload(&e->im, f, l, lw, src);
                src += (size_t)lw * lw;
            }
        }
        if (!uploaded && (cb = frame_cb()) != VK_NULL_HANDLE) {
            /* All faces drawn: a face never copied reads black. */
            VkClearColorValue z;
            VkImageSubresourceRange r;
            memset(&z, 0, sizeof z);
            z.float32[3] = 1.0f;
            memset(&r, 0, sizeof r);
            r.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            r.levelCount = VK_REMAINING_MIP_LEVELS;
            r.layerCount = VK_REMAINING_ARRAY_LAYERS;
            nvk_image_to(cb, &e->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdClearColorImage(cb, e->im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
        }
    }
    for (f = 0; f < 6; f++)
        if (frt[f] && frt[f]->gen != e->face_gen[f])
            ncopy++;
    if (ncopy) {
        pass_end();
        if ((cb = frame_cb()) != VK_NULL_HANDLE) {
            nvk_image_to(cb, &e->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            for (f = 0; f < 6; f++) {
                VkImageCopy ic;
                if (!frt[f] || frt[f]->gen == e->face_gen[f])
                    continue;
                nvk_image_to(cb, &frt[f]->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                memset(&ic, 0, sizeof ic);
                ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ic.srcSubresource.layerCount = 1;
                ic.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                ic.dstSubresource.baseArrayLayer = f;
                ic.dstSubresource.layerCount = 1;
                ic.extent.width = side;
                ic.extent.height = side;
                ic.extent.depth = 1;
                vkCmdCopyImage(cb, frt[f]->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               e->im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
                e->face_gen[f] = frt[f]->gen;
            }
        }
    }
    if (e->im.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        pass_end();
        if ((cb = frame_cb()) != VK_NULL_HANDLE)
            nvk_image_to(cb, &e->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    e->used = ++s_cube_clock;
    return e->im.view;
}

/* The stage's texture when its bytes and layout are a target's: the target's
 * image (rt_texture in the old backend). 16-bit R5G6B5 and X8 through a view
 * with alpha 1, G8B8 through one that reads it as the console stores it, the
 * target being drawn through a copy. NULL: tex_bind's decode. */
static NvrTarget *rt_texture(const struct nv2a_stage *st, NvrTarget *cur, VkImageView *view,
                             uint32_t *sw, uint32_t *sh)
{
    NvrTarget *self = NULL;
    uint32_t twin = nv2a_tex_linear_twin(st->color);
    const uint8_t *from = NULL;
    int i, r565 = twin == 0x11, x8 = twin == 0x1E, g8b8 = twin == 0x17;
    int order = nv2a_tex_order(twin, &from);

    if (!st->offset || d3d8_format_dxt_block_bytes(st->color) || nv2a_tex_depth_kind(st->color))
        return NULL;
    if (!g8b8 && !r565 && nv2a_tex_texel_bytes(twin) != 4)
        return NULL;
    for (i = 0; i < NVR_TARGETS; i++) {
        NvrTarget *t = &s_rt[i];
        if (!t->im.img || t->scratch || ((t->addr ^ st->offset) & 0x07FFFFFFu))
            continue;
        if (g8b8) {
            if (t->cfmt != 0xA || t->pitch / t->w != 2u || t->w != st->width || t->h != st->height
                    || (d3d8_format_is_swizzled(st->color) != 0) != (t->swz != 0)
                    || (!t->swz && st->pitch != t->pitch))
                return NULL;
        } else if (r565) {
            if (t->pitch / t->w != 2u || t->w != st->width || t->h != st->height
                    || (st->color == 0x11 ? t->swz || st->pitch != t->pitch : !t->swz))
                continue;
        } else if (t->bpp == 2 || (order && (t->cfmt == 0x6 || t->cfmt == 0x7))) {
            /* Two 16-bit pixels are one 32-bit texel: through guest memory. So
             * is X1A7R8G8B8 in another order, whose alpha the image keeps whole. */
            continue;
        }
        if (target_stale(t)) {
            if (g8b8)
                return NULL;
            continue;
        }
        if (!g8b8 && !r565 && (d3d8_format_is_swizzled(st->color) != 0) != (t->swz != 0))
            return NULL;
        if (t == cur) {
            if (r565)
                continue;
            self = t;
            break;
        }
        if (g8b8) {
            if (!t->gb)
                t->gb = view_swizzled(t->im.img, t->im.format, VK_COMPONENT_SWIZZLE_B,
                                      VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                                      VK_COMPONENT_SWIZZLE_G);
            if (!t->gb)
                return NULL;
            *view = t->gb;
        } else if (r565 || x8) {
            if (!t->opaque)
                t->opaque = view_swizzled(t->im.img, t->im.format, VK_COMPONENT_SWIZZLE_IDENTITY,
                                          VK_COMPONENT_SWIZZLE_IDENTITY,
                                          VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE);
            if (!t->opaque)
                return NULL;
            *view = t->opaque;
        } else if (order) {
            *view = order_view(&t->im, t->ord, order, from);
            if (!*view)
                return NULL;
        } else {
            *view = t->im.view;
        }
        to_sampled(&t->im);
        *sw = t->w;
        *sh = t->h;
        return t;
    }
    if (!self)
        return NULL;
    /* Sampled while drawn into: a copy of it. */
    if (!s_self.img || s_self.w != self->im.w || s_self.h != self->im.h) {
        view_garbage(s_self_gb);
        view_garbage(s_self_opaque);
        s_self_gb = s_self_opaque = VK_NULL_HANDLE;
        views_drop(s_self_ord, 3);
        retire_image(&s_self);
        if (!nvk_image_new(&s_self, self->im.format, self->im.w, self->im.h, 1,
                           VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT)) {
            memset(&s_self, 0, sizeof s_self);
            return NULL;
        }
    }
    {
        VkImageCopy ic;
        VkCommandBuffer cb;
        pass_end();
        if (!(cb = frame_cb()))
            return NULL;
        nvk_image_to(cb, &self->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        nvk_image_to(cb, &s_self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&ic, 0, sizeof ic);
        ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.srcSubresource.layerCount = 1;
        ic.dstSubresource = ic.srcSubresource;
        ic.extent.width = self->im.w;
        ic.extent.height = self->im.h;
        ic.extent.depth = 1;
        vkCmdCopyImage(cb, self->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_self.img,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
        nvk_image_to(cb, &s_self, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    *view = s_self.view;
    if (g8b8) {
        if (!s_self_gb)
            s_self_gb = view_swizzled(s_self.img, s_self.format, VK_COMPONENT_SWIZZLE_B,
                                      VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                                      VK_COMPONENT_SWIZZLE_G);
        if (!s_self_gb)
            return NULL;
        *view = s_self_gb;
    } else if (x8) {
        if (!s_self_opaque)
            s_self_opaque = view_swizzled(s_self.img, s_self.format, VK_COMPONENT_SWIZZLE_IDENTITY,
                                          VK_COMPONENT_SWIZZLE_IDENTITY,
                                          VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE);
        if (!s_self_opaque)
            return NULL;
        *view = s_self_opaque;
    } else if (order) {
        *view = order_view(&s_self, s_self_ord, order, from);
        if (!*view)
            return NULL;
    }
    *sw = self->w;
    *sh = self->h;
    return self;
}

/* ---- BO-178: reductions read a title-size copy, as the old backend ---------
 *
 * A draw that reads a scaled target into a smaller one (nv2a_rt_reduce_draw)
 * samples its area average at its guest size: one full-screen triangle into
 * src->gim, made again only when src was drawn since. */
static const char s_vs_reduce_glsl[] =
    "#version 450\n"
    "void main() {\n"
    "    vec2 t = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "    gl_Position = vec4(t * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
/* q.xy host texels per guest texel, a part-covered one counted by its share;
 * q.z: alpha reads 1. */
static const char s_fs_reduce_glsl[] =
    "#version 450\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(push_constant) uniform Q { vec4 q; } pq;\n"
    "layout(location = 0) out vec4 o_color;\n"
    "void main() {\n"
    "    vec2 r = pq.q.xy, p0 = floor(gl_FragCoord.xy) * r, p1 = p0 + r;\n"
    "    ivec2 a = ivec2(floor(p0)), b = ivec2(ceil(p1)) - 1;\n"
    "    vec4 sum = vec4(0.0);\n"
    "    float ws = 0.0;\n"
    "    for (int y = a.y; y <= b.y; y++) {\n"
    "        float wy = min(p1.y, float(y + 1)) - max(p0.y, float(y));\n"
    "        for (int x = a.x; x <= b.x; x++) {\n"
    "            float w = wy * (min(p1.x, float(x + 1)) - max(p0.x, float(x)));\n"
    "            sum += texelFetch(src, ivec2(x, y), 0) * w;\n"
    "            ws += w;\n"
    "        }\n"
    "    }\n"
    "    sum = ws > 0.0 ? sum / ws : vec4(0.0);\n"
    "    if (pq.q.z != 0.0) sum.a = 1.0;\n"
    "    o_color = sum;\n"
    "}\n";
static VkDescriptorSet texture_set(const VkImageView view[4], const VkSampler smp[4]);
static VkPipelineLayout s_reduce_layout;
static VkPipeline       s_reduce_pso;
static uint64_t         s_reduce_binds, s_reduce_made;

static int reduce_pipeline(void)
{
    static int failed;
    VkShaderModule vs, fs;
    VkPipelineLayoutCreateInfo pl;
    VkPushConstantRange pcr;
    VkPipelineShaderStageCreateInfo ss[2];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfo pr;
    VkGraphicsPipelineCreateInfo gp;
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };

    if (s_reduce_pso || failed)
        return s_reduce_pso != VK_NULL_HANDLE;
    failed = 1;
    vs = module_from_glsl(NVK_STAGE_VERTEX, s_vs_reduce_glsl, "vs_reduce");
    fs = module_from_glsl(NVK_STAGE_FRAGMENT, s_fs_reduce_glsl, "fs_reduce");
    if (!vs || !fs)
        return 0;
    memset(&pcr, 0, sizeof pcr);
    pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.size = 16;
    memset(&pl, 0, sizeof pl);
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &s_dsl[1];
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(s_dev, &pl, NULL, &s_reduce_layout) != VK_SUCCESS)
        return 0;
    memset(ss, 0, sizeof ss);
    ss[0].sType = ss[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ss[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    ss[0].module = vs;
    ss[0].pName = "main";
    ss[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    ss[1].module = fs;
    ss[1].pName = "main";
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    memset(&cba, 0, sizeof cba);
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT
                       | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    memset(&dy, 0, sizeof dy);
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    memset(&pr, 0, sizeof pr);
    pr.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    pr.colorAttachmentCount = 1;
    pr.pColorAttachmentFormats = &cf;
    memset(&gp, 0, sizeof gp);
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.pNext = &pr;
    gp.stageCount = 2;
    gp.pStages = ss;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &dy;
    gp.layout = s_reduce_layout;
    if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &gp, NULL, &s_reduce_pso) != VK_SUCCESS)
        s_reduce_pso = VK_NULL_HANDLE;
    vkDestroyShaderModule(s_dev, vs, NULL);
    vkDestroyShaderModule(s_dev, fs, NULL);
    failed = s_reduce_pso == VK_NULL_HANDLE;
    return !failed;
}

/* ---- A clear of some colour channels (CLEAR_SURFACE R/G/B/A) ---------------
 *
 * vkCmdClearAttachments clears every channel; a CLEAR_SURFACE with some of
 * R/G/B/A clears only those [verified: xemu pgraph/vk/draw.c, a full-screen
 * triangle with the bits as its colour write mask and the clear colour as
 * the blend constant; gl/draw.c glColorMask]. The same here, in the open
 * pass: the fragment is 1, blended by CONSTANT_COLOR/ALPHA against ZERO.
 * The draws' layout and dynamic states (pipeline_new), so their descriptor
 * sets stay bound and s_dyn_valid has them set again. One pipeline per mask
 * and depth attachment, made on first use. */
static const char s_fs_one_glsl[] =
    "#version 450\n"
    "layout(location = 0) out vec4 o_color;\n"
    "void main() { o_color = vec4(1.0); }\n";
static VkPipeline s_clrm_pso[2][16];
static uint64_t   s_masked_clears;

static VkPipeline clear_masked_pipeline(unsigned depth, unsigned wmask)
{
    static int failed;
    VkShaderModule vs, fs;
    VkPipelineShaderStageCreateInfo ss[2];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineDepthStencilStateCreateInfo ds;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkPipelineDynamicStateCreateInfo dy;
    VkPipelineRenderingCreateInfo pr;
    VkGraphicsPipelineCreateInfo gp;
    VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
    VkPipeline p = VK_NULL_HANDLE;
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    };

    if (s_clrm_pso[depth][wmask] || failed)
        return s_clrm_pso[depth][wmask];
    vs = module_from_glsl(NVK_STAGE_VERTEX, s_vs_reduce_glsl, "vs_clear");
    fs = module_from_glsl(NVK_STAGE_FRAGMENT, s_fs_one_glsl, "fs_clear");
    if (!vs || !fs)
        goto out;
    memset(ss, 0, sizeof ss);
    ss[0].sType = ss[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ss[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    ss[0].module = vs;
    ss[0].pName = "main";
    ss[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    ss[1].module = fs;
    ss[1].pName = "main";
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&ds, 0, sizeof ds);
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    memset(&cba, 0, sizeof cba);
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = wmask;
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    memset(&dy, 0, sizeof dy);
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = (uint32_t)(sizeof dyn / sizeof dyn[0]);
    dy.pDynamicStates = dyn;
    memset(&pr, 0, sizeof pr);
    pr.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    pr.colorAttachmentCount = 1;
    pr.pColorAttachmentFormats = &cf;
    pr.depthAttachmentFormat = depth ? C->depth_format : VK_FORMAT_UNDEFINED;
    pr.stencilAttachmentFormat = depth ? C->depth_format : VK_FORMAT_UNDEFINED;
    memset(&gp, 0, sizeof gp);
    gp.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gp.pNext = &pr;
    gp.stageCount = 2;
    gp.pStages = ss;
    gp.pVertexInputState = &vi;
    gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp;
    gp.pRasterizationState = &rs;
    gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds;
    gp.pColorBlendState = &cb;
    gp.pDynamicState = &dy;
    gp.layout = s_playout;
    if (vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &gp, NULL, &p) != VK_SUCCESS)
        p = VK_NULL_HANDLE;
out:
    if (vs)
        vkDestroyShaderModule(s_dev, vs, NULL);
    if (fs)
        vkDestroyShaderModule(s_dev, fs, NULL);
    if (!p) {
        failed = 1;
        fprintf(stderr, LOGP "masked clear pipeline failed: such clears clear every channel\n");
    }
    s_clrm_pso[depth][wmask] = p;
    return p;
}

/* Clear the channels of CLEAR_SURFACE `param` in host rect r of t (the open
 * pass's target) to c, on cb. 0: no pipeline (the caller clears every
 * channel, as before). */
static int clear_masked(VkCommandBuffer cb, NvrTarget *t, uint32_t param, const float c[4],
                        const VkRect2D *r)
{
    unsigned wm = ((param & 0x10u) ? VK_COLOR_COMPONENT_R_BIT : 0)
                | ((param & 0x20u) ? VK_COLOR_COMPONENT_G_BIT : 0)
                | ((param & 0x40u) ? VK_COLOR_COMPONENT_B_BIT : 0)
                | ((param & 0x80u) ? VK_COLOR_COMPONENT_A_BIT : 0);
    VkPipeline p = clear_masked_pipeline(s_pass_dt ? 1u : 0u, wm);
    VkViewport vpt;

    if (!p)
        return 0;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    memset(&vpt, 0, sizeof vpt);
    vpt.width = (float)t->im.w;
    vpt.height = (float)t->im.h;
    vpt.maxDepth = 1.0f;
    vkCmdSetViewport(cb, 0, 1, &vpt);
    vkCmdSetScissor(cb, 0, 1, r);
    vkCmdSetBlendConstants(cb, c);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    vkCmdSetDepthBias(cb, 0.0f, 0.0f, 0.0f);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP,
                      VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFFu);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdDraw(cb, 3, 1, 0, 0);
    s_dyn_valid = 0;            /* another pipeline and its dynamic state bound */
    s_masked_clears++;
    {
        static int said;
        if (!said++)
            fprintf(stderr, LOGP "clear of some colour channels (0x%02X): drawn with a"
                            " write mask\n", param & 0xF0u);
    }
    return 1;
}

static VkImageView rt_reduced(NvrTarget *src, int opaque, VkSampler smp)
{
    VkRenderingAttachmentInfo ca;
    VkRenderingInfo ri;
    VkImageView v[4];
    VkSampler sm[4];
    VkDescriptorSet set;
    VkCommandBuffer cb;
    VkViewport vpt;
    VkRect2D sc;
    float q[4];
    int k;

    if (!reduce_pipeline())
        return VK_NULL_HANDLE;
    if (src->gim.img && (src->gim.w != src->w || src->gim.h != src->h)) {
        view_garbage(src->ggb);
        src->ggb = VK_NULL_HANDLE;
        retire_image(&src->gim);                    /* grown since */
    }
    if (src->gim.img && src->ggen == src->gen && src->gopaque == opaque)
        return src->gim.view;
    if (!src->gim.img
            && !nvk_image_new(&src->gim, VK_FORMAT_B8G8R8A8_UNORM, src->w, src->h, 1,
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT)) {
        memset(&src->gim, 0, sizeof src->gim);
        return VK_NULL_HANDLE;
    }
    for (k = 0; k < 4; k++) {
        v[k] = k ? s_black.view : src->im.view;
        sm[k] = smp;
    }
    to_sampled(&src->im);
    if (!(set = texture_set(v, sm)) || !(cb = frame_cb()))
        return VK_NULL_HANDLE;
    pass_end();
    nvk_image_to(cb, &src->gim, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    memset(&ca, 0, sizeof ca);
    ca.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    ca.imageView = src->gim.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    memset(&ri, 0, sizeof ri);
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea.extent.width = src->w;
    ri.renderArea.extent.height = src->h;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_reduce_pso);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_reduce_layout, 0, 1, &set, 0, NULL);
    q[0] = (float)src->im.w / (float)src->w;
    q[1] = (float)src->im.h / (float)src->h;
    q[2] = opaque ? 1.0f : 0.0f;
    q[3] = 0.0f;
    vkCmdPushConstants(cb, s_reduce_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, q);
    memset(&vpt, 0, sizeof vpt);
    vpt.width = (float)src->w;
    vpt.height = (float)src->h;
    vpt.maxDepth = 1.0f;
    vkCmdSetViewport(cb, 0, 1, &vpt);
    memset(&sc, 0, sizeof sc);
    sc.extent.width = src->w;
    sc.extent.height = src->h;
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    nvk_image_to(cb, &src->gim, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    s_dyn_valid = 0;            /* another pipeline, viewport and scissor bound */
    src->ggen = src->gen;
    src->gopaque = opaque;
    s_reduce_made++;
    return src->gim.view;
}

#define NVR_SMP 512                 /* past it a sampler is made each time: room for every
                                     * filter, address, LOD and anisotropy a title mixes */
static struct { uint64_t key; VkSampler s; } s_smp[NVR_SMP];
static int s_smp_n;

static VkSamplerAddressMode address_mode(uint32_t m)
{
    switch (m) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

/* A tent-filtered stage's coordinate nudged for the host's rounding of the
 * weights (nv2a_tent_shift), in the offset the fragment shaders add; w, h the
 * size its coordinates are over. */
static void tent_nudge(const struct nv2a_stage *t, uint32_t w, uint32_t h, float scale[4])
{
    if (nv2a_stage_tent(t)) {
        scale[2] += nv2a_tent_shift(w);
        scale[3] += nv2a_tent_shift(h);
    }
}

/* The stage's sampler, as the old backend makes it (filters, wrap, mips and
 * their LOD clamps, the host's anisotropy). */
static VkSampler sampler(const struct nv2a_stage *t, uint32_t scale)
{
    VkSamplerCreateInfo sc;
    VkSampler st;
    uint32_t u = t->addr_u & 0xF, v = t->addr_v & 0xF;
    uint32_t p = t->dims == 3 ? t->addr_p & 0xF : 0;   /* r: a volume's */
    int mn = nv2a_tex_filter_linear(t->filter, 0), mg = nv2a_tex_filter_linear(t->filter, 1);
    int mip = t->levels > 1 ? nv2a_tex_filter_mip(t->filter) : 0, aniso, i;
    uint64_t key;

    /* A larger picture has levels down to the title's size, blended between. */
    if (scale)
        mip = 2;
    /* The title's anisotropy, or RECOMP_GFX_ANISO's (nv2a_stage_aniso). */
    aniso = !scale && C->max_aniso > 1.0f ? (int)nv2a_stage_aniso(t, mip && mn) : 1;
    if (aniso > 1 && (float)aniso > C->max_aniso)
        aniso = (int)C->max_aniso;
    key = u | v << 4 | (uint64_t)mn << 8 | (uint64_t)mg << 9 | (uint64_t)mip << 10;
    if (mip)
        key |= (uint64_t)t->lod_min << 25 | (uint64_t)t->lod_max << 29;
    key |= (uint64_t)aniso << 33;
    key |= (uint64_t)scale << 40;
    key |= (uint64_t)p << 48;
    for (i = 0; i < s_smp_n; i++)
        if (s_smp[i].key == key)
            return s_smp[i].s;
    memset(&sc, 0, sizeof sc);
    sc.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sc.anisotropyEnable = aniso > 1 ? VK_TRUE : VK_FALSE;
    sc.maxAnisotropy = aniso > 1 ? (float)aniso : 1.0f;
    sc.minFilter = mn ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sc.magFilter = mg ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    sc.mipmapMode = mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sc.addressModeU = address_mode(u);
    sc.addressModeV = address_mode(v);
    sc.addressModeW = address_mode(p);
    sc.minLod = scale ? 0.0f : mip ? (float)t->lod_min : 0.0f;
    sc.maxLod = scale ? (scale == 4 ? 2.0f : 1.0f) : mip ? (float)t->lod_max : 0.25f;
    if (vkCreateSampler(s_dev, &sc, NULL, &st) != VK_SUCCESS)
        return s_smp_point;
    if (s_smp_n == NVR_SMP)
        return st;                     /* past the cache: kept, not reused */
    s_smp[s_smp_n].key = key;
    s_smp[s_smp_n].s = st;
    s_smp_n++;
    return st;
}

/* Set 1 for these views and samplers, from this frame's pool; the last one
 * again when nothing changed. */
static VkDescriptorSet texture_set(const VkImageView view[4], const VkSampler smp[4])
{
    static VkImageView lv[4];
    static VkSampler ls[4];
    static VkDescriptorSet last;
    static int last_slot = -1;
    VkDescriptorSetAllocateInfo ai;
    VkDescriptorImageInfo ii[4];
    VkWriteDescriptorSet w;
    VkDescriptorSet set;
    int i;

    /* The slot's recording first: frame_cb resets its pool when it begins,
     * so a set allocated before that (straight after a write-back submitted
     * the frame) was freed by the next frame_cb and bound invalid
     * (VUID-vkCmdBindDescriptorSets-pDescriptorSets-06563, DS2 on an RTX 4070). */
    if (!frame_cb())
        return VK_NULL_HANDLE;
    if (last && last_slot == s_slot && s_frame_id_set == s_frame_id
            && !memcmp(lv, view, sizeof lv) && !memcmp(ls, smp, sizeof ls))
        return last;
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorPool = s_frame[s_slot].tpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s_dsl[1];
    if (vkAllocateDescriptorSets(s_dev, &ai, &set) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    for (i = 0; i < 4; i++) {
        ii[i].sampler = smp[i];
        ii[i].imageView = view[i];
        ii[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    memset(&w, 0, sizeof w);
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = set;
    w.descriptorCount = 4;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = ii;
    vkUpdateDescriptorSets(s_dev, 1, &w, 0, NULL);
    memcpy(lv, view, sizeof lv);
    memcpy(ls, smp, sizeof ls);
    last = set;
    last_slot = s_slot;
    s_frame_id_set = s_frame_id;
    return set;
}

/* nv2a_hud_squeeze: as the old backend's (a title's HUD in a wider picture). */
#define HUD_MAXV 1024
static int hud_squeeze(const struct nv2a_pb_draw *d, const int *slot, int nf4, uint32_t lo,
                       uint32_t count, const float (*inl)[4], const uint32_t *idx, uint32_t nidx,
                       int topo, float *vf)
{
    static float buf[HUD_MAXV * 16 * 4];
    static int par[HUD_MAXV];
    static float bx0[HUD_MAXV], bx1[HUD_MAXV], by0[HUD_MAXV], by1[HUD_MAXV];
    static unsigned char big[HUD_MAXV];
    uint32_t hash, vhash, vlen = 0, i, j;
    float k;
    int s0 = -1, merged;

    if (!d->program || !nv2a_hud_squeeze_get(&hash, &k))
        return 0;
    vhash = nv2a_vsh_program_hash(nv2a_pb_vsh_state(), &vlen);
    if (vhash != hash)
        return 0;
    for (i = 0; i < (uint32_t)nf4; i++)
        if (slot[i] == 0)
            s0 = (int)i;
    if (s0 < 0 || count > HUD_MAXV || nf4 > 16)
        return 0;
    nv2a_vtx_gather(d, slot, nf4, lo, count, inl, (const uint8_t *)xbox_GetMemoryOffset(), buf);
#define X(v) buf[((v) * (uint32_t)nf4 + (uint32_t)s0) * 4]
#define Y(v) buf[((v) * (uint32_t)nf4 + (uint32_t)s0) * 4 + 1]
    for (i = 0; i < count; i++)
        par[i] = (int)i;
    {
        /* Union-find over the corners the triangles share. */
#define ROOT(x) ({ int r_ = (x); while (par[r_] != r_) r_ = par[r_] = par[par[r_]]; r_; })
        if (topo == NV2A_TOPO_TRIANGLES)
            for (i = 0; i + 2 < nidx; i += 3) {
                int a = ROOT((int)idx[i]), b = ROOT((int)idx[i + 1]), c = ROOT((int)idx[i + 2]);
                par[b] = a;
                par[c] = a;
            }
        for (i = 0; i < count; i++) {
            bx0[i] = by0[i] = 1e30f;
            bx1[i] = by1[i] = -1e30f;
        }
        for (i = 0; i < count; i++) {
            int r = ROOT((int)i);
            if (X(i) < bx0[r]) bx0[r] = X(i);
            if (X(i) > bx1[r]) bx1[r] = X(i);
            if (Y(i) < by0[r]) by0[r] = Y(i);
            if (Y(i) > by1[r]) by1[r] = Y(i);
        }
        /* Small pieces a little apart (a glyph's spacing, a tag over its
         * bar) are one element: 2% of the width across, 1% down. */
        for (i = 0; i < count; i++)
            big[i] = par[i] == (int)i && bx1[i] - bx0[i] > 0.3f;
        do {
            merged = 0;
            for (i = 0; i < count; i++) {
                if (par[i] != (int)i || big[i])
                    continue;
                for (j = i + 1; j < count; j++) {
                    if (par[j] != (int)j || big[j])
                        continue;
                    if (bx0[j] > bx1[i] + 0.02f || bx0[i] > bx1[j] + 0.02f
                            || by0[j] > by1[i] + 0.01f || by0[i] > by1[j] + 0.01f)
                        continue;
                    par[j] = (int)i;
                    if (bx0[j] < bx0[i]) bx0[i] = bx0[j];
                    if (bx1[j] > bx1[i]) bx1[i] = bx1[j];
                    if (by0[j] < by0[i]) by0[i] = by0[j];
                    if (by1[j] > by1[i]) by1[i] = by1[j];
                    merged = 1;
                }
            }
        } while (merged);
        for (i = 0; i < count; i++) {
            int r = ROOT((int)i);
            float m = (bx0[r] + bx1[r]) * 0.5f;
            if (bx1[r] - bx0[r] < 0.9f)
                X(i) = m + (X(i) - m) * k;
        }
#undef ROOT
    }
#undef X
#undef Y
    memcpy(vf, buf, (size_t)count * (size_t)nf4 * 16u);
    return 1;
}

/* ---- the draw --------------------------------------------------------------- */

static int draw_scissor(const struct nv2a_pb_gpu *g, const NvrTarget *t, VkRect2D *sr)
{
    uint32_t dr[4], x0, y0, x1, y1;

    if (!nv2a_draw_rect(g, dr))     /* the surface clip and the window clip's box */
        return 0;
    x0 = dr[0]; y0 = dr[1]; x1 = dr[2]; y1 = dr[3];

    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    if (x0 >= x1 || y0 >= y1)
        return 0;
    sr->offset.x = (int32_t)host_x(t, x0);
    sr->offset.y = (int32_t)host_y(t, y0);
    sr->extent.width = host_x(t, x1) - (uint32_t)sr->offset.x;
    sr->extent.height = host_y(t, y1) - (uint32_t)sr->offset.y;
    return 1;
}

/* The draw's pass open on t, with every image the draw samples (im: each
 * stage's, or NULL) readable when it runs. The texture loop takes each to
 * shader read as it binds it, but what follows can move one out again: a
 * later stage's bind that writes a target back (a texture decoded from the
 * bytes a target drew) and the pass's own surfsync (pass_begin -> dt_check
 * -> dt_sync_colour: a colour target under the depth buffer written back)
 * leave it in TRANSFER_SRC_OPTIMAL, and the draw sampled it there
 * (VUID-vkCmdDraw-None-09600, then VUID-VkImageMemoryBarrier2-oldLayout-01197
 * at the next barrier on it; the old backend's in Mercenaries, c1e02752)
 * [verified: nv2a_backend_smoke vklayout]. Taken back to shader read, the
 * pass opened again (its surfsync has nothing more to write back). A depth
 * buffer the draw samples is not attached while it does. 0: no pass. */
static uint64_t s_relayouts;
static int pass_begin_sampling(NvrTarget *t, NvrDepth *sampled_dt, struct nvk_image *const im[4])
{
    NvrDepth *keep = t->dt;
    int tries, k, began, moved;
    for (tries = 0;; tries++) {
        if (sampled_dt)
            t->dt = NULL;
        began = pass_begin(t);
        t->dt = keep;
        if (!began)
            return 0;
        if (tries == 2)
            return 1;
        for (k = moved = 0; k < 4; k++)
            if (im[k] && im[k]->img && im[k]->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                to_sampled(im[k]);
                moved = 1;
            }
        if (!moved)
            return 1;
        if (!s_relayouts++)
            fprintf(stderr, LOGP "a sampled target was written back after its bind:"
                    " taken back to shader read before the draw\n");
    }
}

static void nvr_on_draw(const struct nv2a_pb_draw *d)
{
    int wide = 0;                 /* BO-385: a line list drawn as quads (vs_pass) */
    NvrDepth *sampled_dt;
    struct nvk_image *samp_im[4] = { NULL, NULL, NULL, NULL };   /* pass_begin_sampling */
    uint64_t serial;
    float host_bias;
    static uint32_t *idx;
    static uint32_t idx_cap;
    const struct nv2a_pb_gpu *g = nv2a_pb_gpu_state();
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    enum nv2a_topology topo;
    NvrTarget *t;
    VkShaderModule vmod, fmod;
    VkPipeline pso;
    VkCommandBuffer cb;
    struct nv2a_vp_consts vc;
    NvrPsConsts pc;
    VkDeviceSize vb_off, ib_off, uo[3] = { 0, 0, 0 }, vbytes;
    uint32_t lo = 0xFFFF, hi = 0, count, nidx, i, k, nf4 = 0, dyn_off[3];
    int slot[NV2A_VS_MAX_INPUTS], cull = 0, cull_all = 0, tries;
    struct nv2a_poly_plan pm;           /* polygon line and point modes */
    int pm_how = 0;
    int use_s = nv2a_stencil_used(v->stencil_enable, v->stencil_func, v->stencil_wmask,
                                  v->stencil_op)
             && ((g->format >> 4) & 0xF) == 2;
    int use_z = v->depth_enable || use_s;
    float *vf = NULL;
    uint32_t *ip = NULL;
    VkRect2D sr;
    VkDescriptorSet tset;
    VkImageView view[4];      /* the draw's textures, kept to retake tset */
    VkSampler smp[4];

    if (!init())
        return;
    if (g->color_keep == 0xFFFFFFFFu && !(v->depth_enable && v->depth_mask) && !use_s
            && !s_occ_q) {
        s_draw_skips[SKIP_MASKED]++;
        return;
    }
    if (!d->idx_count) {
        s_draw_skips[SKIP_NO_IDX]++;
        return;
    }
    if (d->program) {
        uint16_t in = 0;
        vmod = vs_program(v, &in);
        if (!vmod) {
            s_draw_skips[SKIP_NO_VS]++;
            return;
        }
        for (i = 0; i < NV2A_VS_MAX_INPUTS; i++)
            if (in & (1u << i))
                slot[nf4++] = (int)i;
    } else {
        vmod = s_vs_pass;
        for (k = 0; k < NVR_PASS_F4; k++)
            slot[nf4++] = s_pass_attr[k];
    }
    if (!(t = surface()) && !(t = surface_depth_only())) {
        s_draw_skips[SKIP_NO_RT]++;
        return;
    }
    build_stages();
    memset(&pc, 0, sizeof pc);
    nv2a_ps_consts_fill(v, s_stage, &pc.b);
    /* A cut-out draw takes no negative host bias: a finer level than the
     * pixel's own makes its edge shimmer. */
    host_bias = nv2a_host_lod_bias();
    if (host_bias < 0.0f && (nv2a_texmip_mode() & NV2A_TEXMIP_BIAS)
            && nv2a_texmip_cut_ref(v->atest_enable, v->atest_func, v->atest_ref))
        host_bias = 0.0f;
    for (k = 0; k < 4; k++) {
        const struct nv2a_stage *st = &s_stage[k];
        float b = st->levels > 1 && nv2a_tex_filter_mip(st->filter)
                ? nv2a_tex_lod_bias(st->filter) + host_bias : 0.0f;
        pc.tex_bias[k] = b > 15.99f ? 15.99f : b < -16.0f ? -16.0f : b;
    }
    {
        const uint32_t *tr = nv2a_pb_tex_regs();
        for (k = 0; k < 4; k++) {
            const uint32_t *r = &tr[(0x40u * k + 0x28u) / 4];
            /* The method's words are 00, 01, 11, 10 (xemu pgraph.c
             * SET_TEXTURE_SET_BUMP_ENV_MAT's swizzle into NV_PGRAPH_BUMPMAT*);
             * the shaders take 00, 01, 10, 11, as xemu's psh.c uploads bumpMat
             * (takedawn's BO-332, as the old backend). */
            memcpy(&pc.bump_mat[k][0], &r[0], 4);
            memcpy(&pc.bump_mat[k][1], &r[1], 4);
            memcpy(&pc.bump_mat[k][2], &r[3], 4);
            memcpy(&pc.bump_mat[k][3], &r[2], 4);
            memcpy(&pc.bump_lum[k][0], &r[4], 4);
            memcpy(&pc.bump_lum[k][1], &r[5], 4);
            /* the border colour's bits and its filter (tex_border) */
            memcpy(&pc.bump_lum[k][2], &s_stage[k].border, 4);
            pc.bump_lum[k][3] = (nv2a_stage_border_bits(&s_stage[k]) & 4u) ? 1.0f : 0.0f;
        }
        /* DOT_RFLCT_SPEC_CONST's eye, in stage 3's unused bump matrix
         * (d3d8_combiners_parse.h). */
        if (s_stage[3].raw_mode == 18)
            memcpy(pc.bump_mat[3], v->eye_vec, sizeof v->eye_vec);
        /* A texture's own border texels (NV2A_RC_TEX_INSET): the coordinate
         * into the stored image, logical / stored size and 4 / stored size;
         * a volume's r in bump_lum's x, y (unused by a volume). */
        for (k = 0; k < 4; k++) {
            const struct nv2a_stage *t = &s_stage[k];
            if (!t->inset_w || !t->width || !t->height)
                continue;
            pc.b.tex_scale[k][0] = (float)t->inset_w / (float)t->width;
            pc.b.tex_scale[k][1] = (float)t->inset_h / (float)t->height;
            pc.b.tex_scale[k][2] = 4.0f / (float)t->width;
            pc.b.tex_scale[k][3] = 4.0f / (float)t->height;
            if (t->dims == 3 && t->depth) {
                pc.bump_lum[k][0] = (float)t->inset_d / (float)t->depth;
                pc.bump_lum[k][1] = 4.0f / (float)t->depth;
            }
        }
        /* DOT_ZW's depth (d3d8_combiners_glsl.c, nv2a_dotzw_depth): zmax and
         * whether the zeta is fixed point, in the stage's unused bump matrix. */
        for (k = 2; k < 4; k++)
            if (s_stage[k].raw_mode == 10) {
                pc.bump_mat[k][0] = nv2a_zmax_c0(nv2a_pb_gpu_state()->format, v->control0);
                pc.bump_mat[k][1] = (v->control0 & NV2A_CONTROL0_Z_FLOAT) ? 0.0f : 1.0f;
            }
    }
    pc.hdr[0] = 1.0f;
    /* RECOMP_DEBUG=wbuf_earlyz: how this draw's depth goes into a buffer
     * that stores E (dt_clear_depth); before fs_select, which keys on it. */
    s_wbuf_mode = 0;
    if (use_z && v->depth_enable && nv2a_wbuf_earlyz_asked()) {
        NvrDepth *dz = depth_target(t, 0);
        if (dz && dz->ez) {
            if (wbuf_state(v))
                s_wbuf_mode = v->poly_offset ? 2 : 1;
            else
                nv2a_wbuf_earlyz_latch("a plain-z depth draw");
        }
    }
    fmod = fs_select(v);
    if (!fmod) {
        s_draw_skips[SKIP_PSO]++;
        return;
    }
    nv2a_idx_range(d->idx, d->idx_count, &lo, &hi);
    count = hi - lo + 1;
    {
        /* Vertex arrays over memory drawn into on the card (a target or a
         * depth buffer): written back before the gather reads them. */
        uint32_t rlo[NV2A_VS_MAX_INPUTS], rn[NV2A_VS_MAX_INPUTS];
        int r, nr = nv2a_vtx_ranges(d, slot, (int)nf4, lo, count, rlo, rn);
        for (r = 0; r < nr; r++)
            s_vtx_syncs += guest_read_sync(rlo[r], rn[r], t, 1);
    }
    if (d->idx_count * 6u > idx_cap) {   /* nv2a_poly_outline's room */
        uint32_t *grown = (uint32_t *)realloc(idx, (size_t)d->idx_count * 24u);
        if (!grown)
            return;
        idx = grown;
        idx_cap = d->idx_count * 6u;
    }
    /* Flat shading: each primitive's provoking vertex first, Vulkan's
     * default convention, the fragment shader reading the colours flat. */
    nidx = nv2a_prim_to_list_pv(d->prim, d->idx, d->idx_count, lo, idx, &topo,
                                nv2a_flat_pv(v));
    if (!nidx) {
        s_draw_skips[SKIP_NO_PRIM]++;
        return;
    }
    if (v->cull_enable) {
        if (v->cull_face == 0x405)      cull = 1;
        else if (v->cull_face == 0x404) cull = 2;
        else if (v->cull_face == 0x408) cull_all = 1;
    }
    /* Polygon line and point modes (nv2a_poly_plan): the outline as a line
     * or point list when both faces take one mode (culled by facing worked
     * out on the CPU),
     * else VkPolygonMode by facing, front faces first. */
    pm_how = topo == NV2A_TOPO_TRIANGLES
           ? nv2a_poly_plan(v, d->prim, cull, C->fill_non_solid, &pm) : 0;
    if (pm_how == 1) {
        nidx = nv2a_poly_outline(d, v, &pm, lo, hi - lo + 1,
                                 (const uint8_t *)xbox_GetMemoryOffset(), idx);
        topo = pm.points ? NV2A_TOPO_POINTS : NV2A_TOPO_LINES;
        pm_how = 0;
        if (!nidx)
            return;                     /* every edge flagged off */
    } else if (pm_how == 2) {
        cull = pm.cull;
    }
    /* BO-385, as the old backend: a line one guest pixel wide at any render
     * scale, as two triangles a segment through vs_pass (nv2a_lines_expand). */
    if (nv2a_wide_lines_fog(v, topo, t->w, t->im.w)) {
        wide = 1;
        vmod = s_vs_pass;
        nf4 = NV2A_WL_F4;
        topo = NV2A_TOPO_TRIANGLES;
        count = 2u * nidx;            /* four corners a segment */
        cull = 0;
    }
    if (cull_all && topo == NV2A_TOPO_TRIANGLES)
        return;
    nv2a_vp_consts_fill(v, g->format, t->w, t->h, &vc);
    vc.pt[2] = (float)t->im.w / (float)t->w;                /* point sizes are guest pixels */
    vc.pt[3] = wide ? 1.0f : 0.0f;             /* vs_pass: corners not snapped */
    /* The fog function, per pixel (D3D8_GLSL_FOG): a program's o_fog is the
     * fog distance; vs_pass's is the factor. */
    memcpy(pc.fog_fn, &vc.c[8], sizeof pc.fog_fn);
    memcpy(pc.fog_fctl, vc.u, sizeof pc.fog_fctl);
    if (vmod == s_vs_pass && !(wide && d->program))   /* a program's line: the distance */
        pc.fog_fctl[0] = 0;
    pc.sprite[0] = topo == NV2A_TOPO_POINTS && v->point_smooth_en;   /* xemu psh.c */
    /* SET_LIGHT_TWO_SIDE_ENABLE: back faces take oB0/oB1 (D3D8_GLSL_D0) */
    pc.sprite[1] = topo == NV2A_TOPO_TRIANGLES && !wide && v->two_side;
    /* A point list: the hardware's square (D3D8_GLSL_POINT_RULE), the host
     * point drawn larger (D3D8_GLSL_POINT_VS, pt_ctl.y bit 1). */
    pc.sprite[2] = 0u;
    /* CONTROL0's colour-space conversion after the final combiner (D3D8_GLSL_CSC) */
    pc.sprite[3] = (uint32_t)nv2a_csc_mode(v->control0);
    if (topo == NV2A_TOPO_POINTS) {
        uint32_t fx, fy;
        nv2a_aa_factor(g->format, &fx, &fy);
        pc.sprite[2] = 1u | (fx & 15u) << 4 | (fy & 15u) << 8;
        vc.pt_ctl[1] |= 2u;
    }
    {   /* what the scissor leaves of the window clip (draw_scissor) */
        struct nv2a_win_clip wc;
        nv2a_win_clip(g, &wc);
        nv2a_win_clip_host(&wc, t->w, t->h, t->im.w, t->im.h, pc.win, pc.win_ctl);
    }
    nv2a_stipple_host(v, topo == NV2A_TOPO_TRIANGLES && !wide, t->w, t->h, t->im.w, t->im.h,
                      pc.stip, pc.stip_ctl);
    if (s_wbuf_mode) {
        /* wbuf_earlyz: the vertex stage's E (spec_ctl.w 2), B / clip max for
         * the fragment stage's (NV2A_RC_WBUF_E). */
        vc.u[7] = 2u;
        pc.stip_ctl[3] = NV2A_WBUF_B / v->clip_max;
    }
    for (k = 0; k < 4; k++)         /* float depth texture formats (zf_dec24) */
        if (s_stage[k].mode && nv2a_tex_depth_float(s_stage[k].color))
            pc.win_ctl[2] |= 16u << k;
    if (!(use_z && v->zeta_offset) && v->clip_max > nv2a_zmax_c0(g->format, v->control0)) {
        vc.c[2] = 1.0f / v->clip_max;
        vc.c[3] = v->poly_offset ? v->poly_bias / v->clip_max : 0.0f;
    }
    if (!draw_scissor(g, t, &sr)) {
        s_draw_skips[SKIP_SCISSOR]++;
        return;
    }
    if (!frame_cb())
        return;
    if (use_z) {
        NvrDepth *dz = depth_target(t, 0);
        if (dz)
            t->dt = dz;
    }
    /* The depth buffer this draw samples: not attached while it does. */
    sampled_dt = NULL;
    {
        /* Textures first: an upload or a write-back is outside a pass, and a
         * write-back submits the frame, so nothing of the draw is placed in
         * this frame's rings yet. The basic fragment shader has no signed
         * channels. */
        uint32_t cut = 0;
        for (k = 0; k < 4; k++) {
            const struct nv2a_stage *st = &s_stage[k];
            uint8_t sgn = !FS_IS_BASIC(fmod) ? nv2a_tex_signed_mask(st->filter) : 0;
            view[k] = s_black.view;
            smp[k] = sampler(st, 0);
            if (!st->mode || st->mode == 4)
                continue;
            if (nv2a_stage_cube_bound(st, k)) {
                if (!FS_IS_BASIC(fmod))
                    view[k] = cube_bind(st, sgn);
                continue;
            }
            if (!FS_IS_BASIC(fmod) && stage_vol(st)) {   /* sampler3D (fs_select's mode 2) */
                view[k] = vol_bind(st, sgn);
                continue;
            }
            cut = 0;
            if ((nv2a_texmip_mode() & NV2A_TEXMIP_LEVELS) && st->levels > 1
                    && nv2a_tex_filter_mip(st->filter) && !sgn)
                cut = nv2a_texmip_cut_ref(v->atest_enable, v->atest_func, v->atest_ref);
            if (!FS_IS_BASIC(fmod) && dt_for_texture(st) != NULL) {
                NvrDepth *sd = dt_for_texture(st);
                to_sampled(&sd->im);
                samp_im[k] = &sd->im;
                if (sd->zfloat)
                    pc.win_ctl[2] |= 1u << k;
                view[k] = sd->sview;
                if (sd == t->dt)
                    sampled_dt = sd;
                continue;
            }
            if (!FS_IS_BASIC(fmod) && st->raw_mode == 1 && dt_for_zcolor(st) != NULL) {
                NvrDepth *sd = dt_for_zcolor(st);
                to_sampled(&sd->im);
                samp_im[k] = &sd->im;
                if (sd->zfloat)
                    pc.win_ctl[2] |= 1u << k;
                view[k] = sd->sview;
                if (sd == t->dt)
                    sampled_dt = sd;
                pc.b.tex_scale[k][0] = 1.0f / (float)sd->w;
                pc.b.tex_scale[k][1] = 1.0f / (float)sd->h;
                if (st->color == 0x35) {     /* Y16: 2w texels, .zw the size */
                    pc.b.tex_scale[k][0] = 0.5f / (float)sd->w;
                    pc.b.tex_scale[k][2] = 2.0f * (float)sd->w;
                    pc.b.tex_scale[k][3] = (float)sd->h;
                }
                continue;
            }
            {
                uint32_t sw, sh;
                NvrTarget *src;
                if ((st->mode == 3 || !sgn) && (src = rt_texture(st, t, &view[k], &sw, &sh)) != NULL) {
                    samp_im[k] = src == t ? &s_self : &src->im;
                    /* BO-178: a reduction reads the title-size copy; the
                     * coordinates below are the same for it. */
                    if (src->im.img && src != t
                            && (view[k] == src->im.view || view[k] == src->opaque || view[k] == src->gb)
                            && nv2a_rt_reduce_draw(src->sfmt, src->w, src->h, src->im.w, src->im.h,
                                                   t->w, t->h)
                            && nv2a_rt_reduce_on(nv2a_pb_gpu_state()->flips)) {
                        VkImageView gv = rt_reduced(src, view[k] == src->opaque, smp[k]);
                        if (gv && view[k] == src->gb) {     /* read as gb reads im */
                            if (!src->ggb)
                                src->ggb = view_swizzled(src->gim.img, src->gim.format,
                                                         VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G,
                                                         VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G);
                            gv = src->ggb;
                        }
                        if (gv) {
                            view[k] = gv;
                            samp_im[k] = &src->gim;
                            s_reduce_binds++;
                        }
                    }
                    if (!nv2a_tex_size_from_format(st->color)) {
                        pc.b.tex_scale[k][0] = 1.0f / (float)sw;
                        pc.b.tex_scale[k][1] = 1.0f / (float)sh;
                    }
                    if (src->im.w == src->w && src->im.h == src->h)
                        tent_nudge(st, sw, sh, pc.b.tex_scale[k]);
                    s_rtt_binds++;
                    continue;
                }
            }
            view[k] = tex_bind(st, sgn, cut);
            if (s_bind_scale)
                smp[k] = sampler(st, s_bind_scale);
            else
                tent_nudge(st, st->width, st->height, pc.b.tex_scale[k]);
        }
        /* The pass before the rings too: its surfsync may write a target
         * back, which submits the frame (the rings and the texture set are
         * then the next slot's). */
        if (!pass_begin_sampling(t, sampled_dt, samp_im))
            return;
        tset = texture_set(view, smp);
        if (!tset) {
            s_draw_skips[SKIP_PSO]++;
            return;
        }
    }
    vbytes = (VkDeviceSize)count * nf4 * 16u;
    if (vbytes < 16)
        vbytes = 16;
    for (tries = 0; tries < 2; tries++) {
        void *u0 = NULL, *u1, *u2;
        vf = (float *)ring_take(NVR_RING_VB, vbytes, 16, &vb_off);
        ip = vf ? (uint32_t *)ring_take(NVR_RING_IB, (VkDeviceSize)(wide ? 3u * nidx : nidx) * 4u, 16,
                                        &ib_off) : NULL;
        if (ip && d->program && !wide && !(u0 = ring_take(NVR_RING_UB, NVR_VS_C_BYTES, s_ub_align, &uo[0])))
            ip = NULL;
        u1 = ip ? ring_take(NVR_RING_UB, NVR_VP_C_BYTES, s_ub_align, &uo[1]) : NULL;
        u2 = u1 ? ring_take(NVR_RING_UB, NVR_PS_C_BYTES, s_ub_align, &uo[2]) : NULL;
        if (vf && ip && u1 && u2) {
            if (u0)
                memcpy(u0, v->c, NVR_VS_C_BYTES);
            memcpy(u1, &vc, NVR_VP_C_BYTES);
            memcpy(u2, &pc, NVR_PS_C_BYTES);
            break;
        }
        vf = NULL;
        /* A ring is full: this frame's commands go, the next frame's rings.
         * The texture set too: it came from the submitted slot's pool, which
         * is reset when that slot comes round again, while this draw's
         * commands in the new slot may still be running. */
        if (tries || !frame_submit(0, "nvr ring full") || !frame_cb())
            break;
        if (!(tset = texture_set(view, smp))) {
            vf = NULL;
            break;
        }
    }
    if (!vf) {
        s_draw_skips[SKIP_RING]++;
        return;
    }
    if (wide) {
        nidx = nv2a_lines_expand(d, v, idx, nidx, lo, hi - lo + 1,
                                 (const uint8_t *)xbox_GetMemoryOffset(), vf, ip);
        if (!nidx) {
            s_draw_skips[SKIP_NO_PRIM]++;
            return;
        }
    } else {
        if (!hud_squeeze(d, slot, (int)nf4, lo, count, v->inl, idx, nidx, (int)topo, vf))
            nv2a_vtx_gather(d, slot, (int)nf4, lo, count, v->inl,
                            (const uint8_t *)xbox_GetMemoryOffset(), vf);
        memcpy(ip, idx, (size_t)nidx * 4u);
    }
    /* Again, after a ring's submit ended it; nothing more is written back,
     * so nothing submits (else the rings above were the last slot's). */
    serial = s_next_serial;
    if (!pass_begin_sampling(t, sampled_dt, samp_im))
        return;
    if (s_next_serial != serial) {
        s_draw_skips[SKIP_RING]++;
        return;
    }
    cb = s_frame[s_slot].cb;
    if (!(pso = pipeline(vmod, fmod, nf4, topo, pm_how == 2 ? pm.mode : NV2A_POLY_FILL))) {
        s_draw_skips[SKIP_PSO]++;
        return;
    }
    {
        VkViewport vp;
        float bf[4];
        int dummy = 0;
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pso);
        vp.x = 0.0f;
        vp.y = (float)t->im.h;
        vp.width = (float)t->im.w;
        vp.height = -(float)t->im.h;
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sr);
        vkCmdSetFrontFace(cb, v->front_face != 0x900 ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                     : VK_FRONT_FACE_CLOCKWISE);
        vkCmdSetCullMode(cb, cull == 1 ? VK_CULL_MODE_BACK_BIT
                           : cull == 2 ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_NONE);
        (void)nv2a_blend_constant(g->blend_enable, g->blend_sfactor, g->blend_dfactor,
                                  g->blend_color, bf, &dummy);
        vkCmdSetBlendConstants(cb, bf);
        {
            /* Only with an attachment and when enabled; the compare and op
             * codes are in VkCompareOp / VkStencilOp order. Polygon offset: the
             * constant part is in the vertex stage, the slope part per host
             * pixel, so times render.scale. Not on top of a W-buffered
             * triangle's own slope, which is in its vertices. */
            int z = s_pass_dt && use_z && v->depth_enable;
            int st = s_pass_dt && use_s;
            float slope = (s_pass_dt && use_z && v->poly_offset && !v->wbuf_tri_offset)
                        ? v->poly_factor * slope_scale() : 0.0f;
            vkCmdSetDepthTestEnable(cb, z ? VK_TRUE : VK_FALSE);
            vkCmdSetDepthWriteEnable(cb, z && v->depth_mask ? VK_TRUE : VK_FALSE);
            vkCmdSetDepthCompareOp(cb, !z ? VK_COMPARE_OP_ALWAYS : s_wbuf_mode
                                   ? (VkCompareOp)nv2a_cmp_reverse(nv2a_cmp_from_gl(v->depth_func))
                                   : (VkCompareOp)nv2a_cmp_from_gl(v->depth_func));
            vkCmdSetStencilTestEnable(cb, st ? VK_TRUE : VK_FALSE);
            vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK,
                              (VkStencilOp)nv2a_stencil_op_from_gl(v->stencil_op[0]),
                              (VkStencilOp)nv2a_stencil_op_from_gl(v->stencil_op[2]),
                              (VkStencilOp)nv2a_stencil_op_from_gl(v->stencil_op[1]),
                              (VkCompareOp)(v->stencil_func & 7u));
            vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, v->stencil_rmask & 0xFFu);
            vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, v->stencil_wmask & 0xFFu);
            vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK,
                                     st ? (v->stencil_ref & 0xFFu) : 0u);
            vkCmdSetDepthBiasEnable(cb, slope != 0.0f ? VK_TRUE : VK_FALSE);
            vkCmdSetDepthBias(cb, 0.0f, 0.0f, slope);
        }
    }
    dyn_off[0] = (uint32_t)uo[0];
    dyn_off[1] = (uint32_t)uo[1];
    dyn_off[2] = (uint32_t)uo[2];
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 0, 1,
                            &s_frame[s_slot].set0, 3, dyn_off);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s_playout, 1, 1,
                            &tset, 0, NULL);
    vkCmdBindVertexBuffers(cb, 0, 1, &s_frame[s_slot].ring[NVR_RING_VB].buf, &vb_off);
    vkCmdBindIndexBuffer(cb, s_frame[s_slot].ring[NVR_RING_IB].buf, ib_off,
                         VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cb, nidx, 1, 0, 0, 0);
    if (pm_how == 2 && pm.second >= 0) {
        /* The back faces in their own polygon mode. */
        VkPipeline p2 = pipeline(vmod, fmod, nf4, topo, pm.second);
        if (p2) {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p2);
            vkCmdSetCullMode(cb, VK_CULL_MODE_FRONT_BIT);
            vkCmdDrawIndexed(cb, nidx, 1, 0, 0, 0);
        }
    }
    t->dirty = 1;
    nv2a_rt_own_drawn(&t->own, (uint32_t)s_flips);
    t->gen = ++s_gen;
    if (nv2a_color_keep_for_surface(g->color_keep, g->format) != 0xFFFFFFFFu)
        t->drew = t->gen;
    if (t->dt && use_z
            && ((v->depth_enable && v->depth_mask)
                || nv2a_stencil_writes(use_s, v->stencil_wmask, v->stencil_op))) {
        t->dt->gen = t->gen;
        dt_drawn(t->dt);
    }
    s_draws++;
}

/* ---- visibility tests: the shared tracker (nv2a_occ) with occlusion queries --
 *
 * A query is one per render pass a stretch spans. Slots are reset from the host
 * and go back once the submit that used them is done. */
#define NVR_VIS_SLOTS  8192
#define NVR_OCC_QSLOTS 16
#define NVR_OCC_POOL   (NV2A_OCC_PENDING * 2 + NV2A_OCC_SEG)

typedef struct NvrOccQuery {
    int      slot[NVR_OCC_QSLOTS];
    uint64_t serial[NVR_OCC_QSLOTS];   /* the submit it is recorded in */
    int      n, ovf;
    struct NvrOccQuery *next;          /* free list */
} NvrOccQuery;

static VkQueryPool   s_vkq;
static int           s_qprecise;
static NvrOccQuery   s_qpool[NVR_OCC_POOL], *s_qfree;
static int           s_qmade;
static unsigned char s_vis_used[NVR_VIS_SLOTS];
static int           s_vis_next;
static int           s_retire[NVR_VIS_SLOTS];
static uint64_t      s_retire_serial[NVR_VIS_SLOTS];
static int           s_nretire;
static struct nv2a_occ s_occ;
static uint64_t      s_report_defer_ns, s_occ_ovf;

static uint64_t now_ns_(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The newest submit known done: everything before one still running. */
static uint64_t serial_done(void)
{
    uint64_t done = s_next_serial - 1;
    int f;
    for (f = 0; f < NVR_FRAMES; f++) {
        NvrFrame *fr = &s_frame[f];
        if (fr->busy && fr->serial && fr->serial <= done
                && vkWaitForFences(s_dev, 1, &fr->fence, VK_TRUE, 0) != VK_SUCCESS)
            done = fr->serial - 1;
    }
    return done;
}

static int vis_alloc(void)
{
    int i, k;
    for (k = 0; k < NVR_VIS_SLOTS; k++) {
        i = (s_vis_next + k) % NVR_VIS_SLOTS;
        if (!s_vis_used[i]) {
            s_vis_used[i] = 1;
            s_vis_next = (i + 1) % NVR_VIS_SLOTS;
            vkResetQueryPool(s_dev, s_vkq, (uint32_t)i, 1);
            return i;
        }
    }
    return -1;
}

static void occ_query_begin(void)
{
    NvrOccQuery *q = s_occ_q;
    int i;
    if (!q || !s_pass_rt || s_occ_slot >= 0)
        return;
    if (q->n >= NVR_OCC_QSLOTS || (i = vis_alloc()) < 0) {
        q->ovf = 1;
        s_occ_ovf++;
        return;
    }
    q->slot[q->n] = i;
    q->serial[q->n] = s_next_serial;
    q->n++;
    vkCmdBeginQuery(s_frame[s_slot].cb, s_vkq, (uint32_t)i,
                    s_qprecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    s_occ_slot = i;
}

static void occ_pass_end(void)
{
    if (s_occ_slot >= 0 && s_pass_rt)
        vkCmdEndQuery(s_frame[s_slot].cb, s_vkq, (uint32_t)s_occ_slot);
    s_occ_slot = -1;
}

static uint64_t occ_now_us(void *ctx)
{
    (void)ctx;
    return now_ns_() / 1000u;
}

static void *occ_get(void *ctx)
{
    NvrOccQuery *q;
    (void)ctx;
    if (s_qfree) {
        q = s_qfree;
        s_qfree = q->next;
    } else if (s_qmade < NVR_OCC_POOL) {
        q = &s_qpool[s_qmade++];
    } else {
        return NULL;
    }
    q->n = 0;
    q->ovf = 0;
    return q;
}

static void occ_put(void *ctx, void *qv)
{
    NvrOccQuery *q = (NvrOccQuery *)qv;
    uint64_t done = serial_done();
    int i;
    (void)ctx;
    if (!q)
        return;
    if (q == s_occ_q) {
        occ_pass_end();
        s_occ_q = NULL;
    }
    for (i = 0; i < q->n; i++) {
        if (q->serial[i] <= done) {
            s_vis_used[q->slot[i]] = 0;
        } else {
            s_retire[s_nretire] = q->slot[i];
            s_retire_serial[s_nretire++] = q->serial[i];
        }
    }
    q->n = 0;
    q->next = s_qfree;
    s_qfree = q;
}

static void occ_begin(void *ctx, void *qv)
{
    (void)ctx;
    occ_pass_end();
    s_occ_q = (NvrOccQuery *)qv;
    occ_query_begin();
}

static void occ_end(void *ctx, void *qv)
{
    (void)ctx;
    if (s_occ_q == (NvrOccQuery *)qv) {
        occ_pass_end();
        s_occ_q = NULL;
    }
}

static int occ_result(void *ctx, void *qv, int flush_gpu, uint64_t *count)
{
    NvrOccQuery *q = (NvrOccQuery *)qv;
    uint64_t sum = 0;
    int i;
    (void)ctx;
    for (i = 0; i < q->n; i++) {
        if (q->serial[i] == s_next_serial) {     /* not submitted yet */
            if (!flush_gpu)
                return 0;
            frame_submit(0, "nvr occlusion");
        }
    }
    /* Submitted: the query pool says which counts are there. */
    for (i = 0; i < q->n; i++) {
        uint64_t v = 0;
        if (vkGetQueryPoolResults(s_dev, s_vkq, (uint32_t)q->slot[i], 1, sizeof v, &v, sizeof v,
                                  VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return 0;
        sum += v;
    }
    *count = q->ovf ? NV2A_OCC_VISIBLE : sum;
    return 1;
}

static const struct nv2a_occ_ops s_occ_ops = {
    occ_get, occ_put, occ_begin, occ_end, occ_result, occ_now_us, NULL
};

static int occ_ready_on(void)
{
    if (!s_ready || !s_vkq)
        return 0;
    if (!s_occ.ops) {
        nv2a_occ_init(&s_occ, &s_occ_ops, (uint8_t *)xbox_GetMemoryOffset());
        nv2a_occ_set_scale_x2(&s_occ, nv2a_host_render_scale_x2());
    }
    return 1;
}

static void occ_after_wait(void)
{
    uint64_t done = serial_done();
    int i = 0;
    while (i < s_nretire) {
        if (s_retire_serial[i] <= done) {
            s_vis_used[s_retire[i]] = 0;
            s_retire[i] = s_retire[--s_nretire];
            s_retire_serial[i] = s_retire_serial[s_nretire];
        } else {
            i++;
        }
    }
}

static void nvr_on_zpass(int enable)
{
    if (occ_ready_on())
        nv2a_occ_zpass(&s_occ, enable);
}

static void nvr_on_zpass_clear(void)
{
    if (occ_ready_on())
        nv2a_occ_zpass_clear(&s_occ);
}

/* The open pass isn't ended for a report: its counts go with the next submit,
 * at the latest half a frame on (on_poll), if the title seems to wait. */
static int nvr_on_report(uint32_t va)
{
    if (!occ_ready_on())
        return 0;
    nv2a_occ_report(&s_occ, va, 0);
    if (s_rec && !s_report_defer) {
        s_report_defer = 1;
        s_report_defer_ns = now_ns_();
    }
    return 1;
}

static void nvr_on_poll(void)
{
    if (!s_occ.npend && !s_nretire)
        return;
    if (s_report_defer && now_ns_() - s_report_defer_ns > 8000000ull)
        frame_submit(0, "nvr report");
    occ_after_wait();
    if (s_occ.npend)
        nv2a_occ_poll(&s_occ, !s_report_defer);
}

static void occ_init(void)
{
    VkPhysicalDeviceVulkan12Features f12;
    VkPhysicalDeviceFeatures2 f2;
    memset(&f12, 0, sizeof f12);
    f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    memset(&f2, 0, sizeof f2);
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &f12;
    vkGetPhysicalDeviceFeatures2(C->phys, &f2);
    s_qprecise = f2.features.occlusionQueryPrecise ? 1 : 0;
    if (f12.hostQueryReset) {
        VkQueryPoolCreateInfo qi;
        memset(&qi, 0, sizeof qi);
        qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qi.queryType = VK_QUERY_TYPE_OCCLUSION;
        qi.queryCount = NVR_VIS_SLOTS;
        if (vkCreateQueryPool(s_dev, &qi, NULL, &s_vkq) != VK_SUCCESS)
            s_vkq = VK_NULL_HANDLE;
    }
}

/* ---- flip ---------------------------------------------------------------- */

/* The target a flip shows: the one at its offset, grown when the display's
 * mode is larger (a title that clips every draw to the TV-safe area made it
 * from its clip). */
static NvrTarget *present_target(uint32_t surface_offset)
{
    const struct nv2a_pb_present *p = nv2a_pb_present_state();
    int i;

    if (!surface_offset)
        return NULL;
    for (i = 0; i < NVR_TARGETS; i++) {
        NvrTarget *t = &s_rt[i];
        if (t->im.img && !t->scratch && t->offset == surface_offset
                && (!p->offset || (t->w >= p->w && t->h >= p->h)))
            return t;
    }
    for (i = 0; p->offset && i < NVR_TARGETS; i++) {
        NvrTarget *t = &s_rt[i];
        if (t->im.img && !t->scratch && t->offset == surface_offset && t->pitch == p->pitch
                && t->w <= p->w && t->h <= p->h) {
            uint32_t pitch = t->pitch, bpp = t->bpp, cfmt = t->cfmt;
            int swz = t->swz;
            pass_end();
            if (t->dirty)
                nvr_sync_target(t);
            target_free(t);
            return target_make(surface_offset, p->w, p->h, pitch, bpp, swz, cfmt);
        }
    }
    return NULL;
}

/* Target sizes the title reads with the CPU (RECOMP_GPU_CPU_READS), written
 * back at every flip. */
static void cpu_reads_sync(void)
{
    static int n = -1;
    static uint32_t size[8][2];
    int i, k;

    if (n < 0) {
        n = nv2a_cpu_read_sizes(size, 8);
    }
    for (i = 0; i < NVR_GHOSTS && n > 0; i++) {
        NvrTarget *g = &s_ghost[i];
        for (k = 0; g->im.img && k < n; k++)
            if (g->w == size[k][0] && g->h == size[k][1]) {
                ghost_flush(g);
                break;
            }
    }
    for (i = 0; i < NVR_TARGETS && n > 0; i++) {
        NvrTarget *t = &s_rt[i];
        if (!t->im.img || t->scratch || !t->dirty || t->swz)
            continue;
        for (k = 0; k < n; k++)
            if (t->w == size[k][0] && t->h == size[k][1]) {
                nvr_sync_target(t);
                break;
            }
    }
}

/* The frame into the window's back slot on the GPU, in this frame's command
 * buffer; published once submitted, so the present that shows it comes after
 * it on the queue. */
static int present_to_slot(NvrTarget *t, uint32_t hcw, uint32_t hch)
{
    struct nvk_image *slot = (struct nvk_image *)xbox_FramebufferWindowBackTexture(hcw, hch);
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkImageCopy ic;

    if (!slot)
        return 0;
    if (slot->format == t->im.format) {
        pass_end();
        cb = frame_cb();
    }
    if (!cb) {
        xbox_FramebufferWindowDropTexture();
        return 0;
    }
    nvk_image_to(cb, &t->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    /* GENERAL to GENERAL: after the last present that read it. */
    nvk_image_barrier(cb, slot->img, VK_IMAGE_ASPECT_COLOR_BIT,
                      slot->layout == VK_IMAGE_LAYOUT_UNDEFINED
                      ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                      VK_IMAGE_LAYOUT_GENERAL);
    slot->layout = VK_IMAGE_LAYOUT_GENERAL;
    memset(&ic, 0, sizeof ic);
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.extent.width = hcw;
    ic.extent.height = hch;
    ic.extent.depth = 1;
    vkCmdCopyImage(cb, t->im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   slot->img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    gpu_time_end(cb);
    frame_submit(0, "nvr flip");
    xbox_FramebufferWindowPublishTexture();
    return 1;
}

static void nvr_on_flip(uint32_t surface_offset, uint32_t pitch)
{
    uint32_t addr = surface_offset ? nv2a_pb_dma_resolve(surface_offset) : 0;
    uint32_t hcw = 0, hch = 0;
    const uint8_t *hpx = NULL;
    NvrTarget *t = NULL;
    int win = 0, layer = 0;

    if (s_ready) {
        cpu_reads_sync();
        t = present_target(surface_offset);
        if (t) {
            const struct nv2a_pb_present *pp = nv2a_pb_present_state();
            uint32_t cw = t->w, ch = t->h;
            if (pp->offset && pp->offset == t->offset && pp->w && pp->h) {
                if (pp->w < cw) cw = pp->w;
                if (pp->h < ch) ch = pp->h;
            }
            /* What of it the title drew in (present.crop). */
            if (pp->offset == t->offset && pp->draw_x1 && pp->draw_y1)
                nv2a_present_set_drawn(pp->draw_x0, pp->draw_y0,
                                       pp->draw_x1 < cw ? pp->draw_x1 : cw,
                                       pp->draw_y1 < ch ? pp->draw_y1 : ch, cw, ch);
            else
                nv2a_present_set_drawn(0, 0, cw, ch, cw, ch);
            hcw = host_x(t, cw);
            hch = host_y(t, ch);
        }
        win = t && xbox_FramebufferWindowRunning();
        layer = win && xbox_FramebufferWindowVulkan() && present_to_slot(t, hcw, hch);
        if (win && !layer)
            hpx = readback(t);
        if (s_rec) {
            pass_end();
            gpu_time_end(s_frame[s_slot].cb);
        }
        frame_submit(0, "nvr flip");
        gpu_time_flip();
        if (s_flips % 300 == 299)
            blob_save(0);
        if (++s_flips % 300 == 0)
            fprintf(stderr, LOGP "flip %llu: %llu clears, %llu draws (skipped: %llu masked,"
                    " %llu no target, %llu no program, %llu no pipeline, %llu ring), %llu seeds,"
                    " %llu read-backs\n", (unsigned long long)s_flips,
                    (unsigned long long)s_clears, (unsigned long long)s_draws,
                    (unsigned long long)s_draw_skips[SKIP_MASKED],
                    (unsigned long long)s_draw_skips[SKIP_NO_RT],
                    (unsigned long long)s_draw_skips[SKIP_NO_VS],
                    (unsigned long long)s_draw_skips[SKIP_PSO],
                    (unsigned long long)s_draw_skips[SKIP_RING],
                    (unsigned long long)s_seeds, (unsigned long long)s_readbacks);
        if ((s_flips == 1 || s_flips % 300 == 0) && (s_dt_seeds || s_dt_wbs))
            fprintf(stderr, LOGP "surfsync: %llu depth seeds from guest bytes (%llu after a CPU"
                    " write), %llu depth write-backs, %llu colour syncs skipped (another"
                    " window)\n", (unsigned long long)s_dt_seeds, (unsigned long long)s_dt_reseeds,
                    (unsigned long long)s_dt_wbs, (unsigned long long)s_dt_nosync);
        if (s_flips % 300 == 0) {
            static uint64_t said;
            uint64_t n = s_built_n[0] + s_built_n[1] + s_built_n[2];
            if (n != said) {
                said = n;
                fprintf(stderr, LOGP "built at a draw so far: %llu vertex, %llu fragment,"
                        " %llu pipelines, worst %.1f ms\n", (unsigned long long)s_built_n[0],
                        (unsigned long long)s_built_n[1], (unsigned long long)s_built_n[2],
                        (s_built_max[2] > s_built_max[1] ? s_built_max[2] : s_built_max[1]) / 1e6);
            }
        }
    }
    if (!pitch || !addr || layer)
        return;
    xbox_FramebufferWindowSet(addr, pitch);
    /* No Vulkan window: the frame's part of the host pixels. A surface never
     * drawn here goes as the CPU path presents it. */
    if (t && hpx && win) {
        xbox_FramebufferWindowPresentPixels(hpx, hcw, hch, t->im.w * 4u, 4u);
        return;
    }
    xbox_FramebufferWindowPresent(addr, pitch);
}

/* FLIP_STALL reached: what the frame recorded goes to the GPU while the
 * executor holds for the vblank. */
static void nvr_on_flip_ready(void)
{
    if (!s_ready)
        return;
    if (s_rec) {
        pass_end();
        gpu_time_end(s_frame[s_slot].cb);   /* the frame's work ends here */
    }
    frame_submit(0, "nvr flip ready");
}

static NvrTarget *target_at(uint32_t offset, uint32_t w, uint32_t h)
{
    uint32_t addr = nv2a_pb_dma_resolve(offset);
    NvrTarget *best = NULL;
    int i;
    for (i = 0; i < NVR_TARGETS; i++) {
        NvrTarget *t = &s_rt[i];
        if (!t->im.img || t->scratch || (t->offset != offset && t->addr != addr)
                || t->w < w || t->h < h)
            continue;
        if (!best || t->last_use > best->last_use)
            best = t;
    }
    return best;
}

static int s_sync_two;   /* NV2A_SYNC_TWO said */

static void nvr_sync_guest(uint32_t offset, uint32_t pitch, uint32_t w, uint32_t h)
{
    struct nv2a_owed owed[OWED_MAX];
    NvrTarget *t;
    int i, no;
    if (!s_ready)
        return;
    no = owed_under(owed, nv2a_pb_dma_resolve(offset) & 0x07FFFFFFu,
                    (pitch ? pitch : w * 4u) * h, 0);
    t = target_at(offset, w, h);
    for (i = 0; i < NVR_TARGETS && !s_sync_two && t && pitch && h; i++) {
        const NvrTarget *c = &s_rt[i];
        if (c != t && c->im.img && !c->scratch && c->dirty
                && nv2a_rt_overlap(c->addr, c->pitch * c->h, nv2a_pb_dma_resolve(offset),
                                   pitch * h)) {
            s_sync_two = 1;
            fprintf(stderr, LOGP NV2A_SYNC_TWO, w, h, offset, c->w, c->h, c->offset);
        }
    }
    if (t != NULL)
        no = owe(owed, no, OWED_COLOUR, (int)(t - s_rt), t->drew);
    owed_write(owed, no);
}

/* nv2a_pb_state.h guest_write: the executor writes [lo, lo + n) itself (a
 * 2D blit). Before: ghosts, depth and targets over the bytes go to guest
 * memory (guest_read_sync); after: the targets over them are dropped, and
 * their next use seeds from the bytes (target_seed), and a depth buffer
 * takes them at its next load. */
static void nvr_guest_write(uint32_t lo, uint32_t n, int after)
{
    uint32_t i;

    if (!n || !s_ready)
        return;
    if (!after) {
        guest_read_sync(lo, n, NULL, 0);
        return;
    }
    for (i = 0; i < NVR_TARGETS; i++) {
        NvrTarget *t = &s_rt[i];
        if (!t->im.img || t->scratch || !t->pitch
                || !nv2a_rt_overlap(t->addr, t->pitch * t->h, lo, n))
            continue;
        target_free(t);
        s_blit_drops++;
    }
    for (i = 0; i < NVR_DEPTHS; i++) {
        NvrDepth *d = &s_dt[i];
        if (!dt_overlaps(d, lo, n))
            continue;
        if (s_pass_dt == d)
            pass_end();
        d->dirty = 0;
        d->seed = 1;
        nv2a_rt_own_reset(&d->own, (const uint8_t *)xbox_GetMemoryOffset(), d->base, d->bytes,
                          1, (uint32_t)s_flips);
    }
}

static int nvr_tri_slope(void)
{
    return s_gs_wbuf != VK_NULL_HANDLE;
}

static const struct nv2a_pb_backend s_nvr = {
    nvr_on_clear,
    nvr_on_zclear,
    nvr_on_draw,
    nvr_on_flip,
    nvr_on_zpass,
    nvr_on_zpass_clear,
    nvr_on_report,
    nvr_on_poll,
    1,                           /* writes back: dumps read guest memory */
    nvr_sync_guest,
    nvr_on_flip_ready,
    nvr_guest_write,
    nvr_tri_slope,
};

int nvr_precache_main(const char *list, const char *xbe,
                      void (*progress)(unsigned done, unsigned total, void *ctx), void *ctx)
{
    unsigned last = ~0u;
    const char *be = recomp_env(RENV_PB_BACKEND);

    if (!be || strcasecmp(be, "native"))
        return 4;
    s_pre_list = list;
    s_pre_xbe = xbe;
    if (!init()) {
        fprintf(stderr, LOGP "precache: no Vulkan device\n");
        return 3;
    }
    if (s_pre_rc == -2)
        return 2;
    if (s_pre_rc < 0)
        return 1;
    while (s_warm_running && !__atomic_load_n(&s_warm_finished, __ATOMIC_ACQUIRE)) {
        struct timespec ts = { 0, 50000000 };
        unsigned d = __atomic_load_n(&s_warm_done, __ATOMIC_RELAXED);
        if (d != last && progress)
            progress(d, s_warm_total, ctx);
        last = d;
        nanosleep(&ts, NULL);
    }
    if (progress)
        progress(s_warm_total, s_warm_total, ctx);
    pc_stop();
    return 0;
}

const struct nv2a_pb_backend *nvr_backend(void)
{
    return init() ? &s_nvr : NULL;
}

void nvr_print_stats(void)
{
    fprintf(stderr, LOGP "%llu flips, %llu clears (%llu masked), %llu draws;"
            " skipped: %llu masked, %llu no indices, %llu no target, %llu no program,"
            " %llu no primitive, %llu no pipeline,"
            " %llu ring, %llu empty scissor; %llu seeds, %llu read-backs, %llu texture uploads,"
            " %llu targets sampled, %llu textures over targets written back,"
            " %llu vertex arrays over targets written back, %llu targets dropped by 2D blits\n",
            (unsigned long long)s_flips, (unsigned long long)s_clears,
            (unsigned long long)s_masked_clears,
            (unsigned long long)s_draws, (unsigned long long)s_draw_skips[SKIP_MASKED],
            (unsigned long long)s_draw_skips[SKIP_NO_IDX],
            (unsigned long long)s_draw_skips[SKIP_NO_RT],
            (unsigned long long)s_draw_skips[SKIP_NO_VS],
            (unsigned long long)s_draw_skips[SKIP_NO_PRIM],
            (unsigned long long)s_draw_skips[SKIP_PSO], (unsigned long long)s_draw_skips[SKIP_RING],
            (unsigned long long)s_draw_skips[SKIP_SCISSOR], (unsigned long long)s_seeds,
            (unsigned long long)s_readbacks, (unsigned long long)s_tex_uploads,
            (unsigned long long)s_rtt_binds, (unsigned long long)s_tex_syncs,
            (unsigned long long)s_vtx_syncs, (unsigned long long)s_blit_drops);
    fprintf(stderr, LOGP "built at a draw: %llu vertex (%.1f ms, worst %.1f), %llu fragment (%.1f ms,"
            " worst %.1f), %llu pipelines (%.1f ms, worst %.1f)\n",
            (unsigned long long)s_built_n[0], s_built_ns[0] / 1e6, s_built_max[0] / 1e6,
            (unsigned long long)s_built_n[1], s_built_ns[1] / 1e6, s_built_max[1] / 1e6,
            (unsigned long long)s_built_n[2], s_built_ns[2] / 1e6, s_built_max[2] / 1e6);
    fprintf(stderr, LOGP "ghosts: %llu kept, %llu revived, %llu copied from, %llu written back\n",
            (unsigned long long)s_ghost_kept, (unsigned long long)s_ghost_revived,
            (unsigned long long)s_ghost_copies, (unsigned long long)s_ghost_flushes);
}

const uint8_t *nvr_host_pixels(uint32_t offset, uint32_t *hw, uint32_t *hh)
{
    NvrTarget *t;
    if (!s_ready || !(t = target_at(offset, 1, 1)))
        return NULL;
    *hw = t->im.w;
    *hh = t->im.h;
    return readback(t);
}

void nvr_register_from_env(void)
{
    const char *b = recomp_env(RENV_PB_BACKEND);
    if (b && !strcasecmp(b, "native")) {
        const struct nv2a_pb_backend *nb = nvr_backend();
        if (!nb) {
            fprintf(stderr, LOGP "RECOMP_PB_BACKEND=native: no device, staying on the"
                    " CPU rasteriser\n");
            return;
        }
        nv2a_pb_set_backend(nb);
        nv2a_host_hdr_unavailable();    /* its targets are 8-bit: no HDR to show */
        fprintf(stderr, LOGP "RECOMP_PB_BACKEND=native: the native renderer draws\n");
    }
}

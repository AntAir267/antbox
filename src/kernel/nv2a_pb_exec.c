/**
 * Execute the parts of the title's pushbuffer that produce visible pixels.
 *
 * The title builds NV2A commands in guest RAM and advances DMA_PUT; without
 * something consuming them the framebuffer stays whatever it was, which is how
 * a fully booted title renders a black screen. This walks the same command
 * stream nv2a_pb_scan.c surveys and carries out the subset that decides what is
 * on screen: which surface is being drawn into, and clearing it.
 *
 * It also rasterises geometry, but only the part that can be drawn honestly:
 * batches whose attribute 0 is already in screen space, flat-shaded, straight
 * into the same guest framebuffer the clear writes. Titles draw their UI, HUD
 * and 2D overlays that way, so it is the first geometry to appear. Batches that
 * need a vertex program executed are counted and skipped rather than drawn
 * somewhere wrong -- see raster_batch(). Texturing, depth and vertex programs
 * are still a renderer, not a command decoder; the upgrade path is the D3D11
 * translator in src/nv2a/nv2a_pgraph_d3d11.c.
 *
 * Everything this does not handle is counted and ranked by
 * nv2a_pb_exec_report(), so what remains is a list rather than a guess.
 *
 * Enabled with RECOMP_PB_EXEC. RECOMP_RASTER_TEST draws one known triangle
 * after every clear, which separates "the pixel path is broken" from "the title
 * has not given us any vertices". RECOMP_DEBUG=fb_dump=<prefix> writes the surface to
 * <prefix>NNN.bmp, so the result can be looked at without a display.
 */
#include <math.h>
#include "recomp_env.h"
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel.h"   /* XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE */
#include "kernel_pacing.h"
#include "kernel_pause.h"
#include "host_time.h"            /* xbox_HostSleepNs, for flip pacing */
#include "flip_grid.h"            /* the host flip grid's next edge */
#include "latency_trace.h"        /* RECOMP_TRACE=latency */
#include "timeline_trace.h"       /* RECOMP_TRACE=timeline */
#include "xbox_memory_layout.h"   /* xbox_Nv2aFrameCounterFlip */
#include "xbox_gamma.h"           /* the present dumps go through the ramp */
#include "xbox_pvideo.h"          /* and show the video overlay */
#include "xbox_crash.h"           /* g_xbox_flip_count */
/* The swizzle decoder the D3D8 layer already uses -- one implementation of
 * Morton order, not a second one that can disagree with it. */
#include "../d3d/d3d8_swizzle.h"
#include "nv2a_vsh_cpu.h"
#include "nv2a_combiner.h"
#include "nv2a_pb_state.h"
#include "nv2a_pb_split.h"
#include "nv2a_pb_writers.h"
#if defined(__linux__)
#include <errno.h>
#include <unistd.h>
#include <sys/syscall.h>
#endif
#include "nv2a_backend_common.h"
#include "nv2a_zbuf_cache.h"
#include "recomp_exit_hook.h"     /* queued frame dumps drained at exit */
#include "../video/video_player.h"   /* xbox_FramebufferWindowFrameStats */
#if defined(_WIN32)
#include <windows.h>
#define NV_TLS __declspec(thread)
#else
#include <pthread.h>
#include <unistd.h>
#define NV_TLS __thread
#endif

extern ptrdiff_t xbox_GetMemoryOffset(void);
extern void xbox_FramebufferWindowSet(uint32_t fb_va, uint32_t pitch);
extern void xbox_FramebufferWindowStart(void);
extern uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint64_t nv2a_pb_slow_begin(void);                 /* nv2a_pb_scan.c: RECOMP_TRACE=pb_slow */
void nv2a_pb_slow_end(const char *what, uint64_t t0);

/* Would writing this surface land on the title's own image?
 *
 * NV097_SET_SURFACE_COLOR_OFFSET is an offset within the colour DMA object,
 * not a guest virtual address, and this executor has always used it as one.
 * That is harmless while the two happen to agree and catastrophic when they do
 * not: the Xbox Dashboard names surface 0x00088000 at 1280x960x4, so clearing
 * it wrote 4.9 MB of opaque black from 0x00088000 to 0x00538000 -- straight
 * over its own code, its D3D context at 0x000BBFC0 and the register-block
 * pointer at 0x000BE2C4. The symptom was a title that submitted one perfect
 * frame and then spun forever in a pushbuffer-full loop, three layers away,
 * with every D3D global reading 0xFF000000: the clear colour.
 *
 * So refuse, and say so. Getting the address right needs the DMA object base
 * this ignores (NV097_SET_CONTEXT_DMA_COLOR); until that exists, writing
 * nothing is strictly better than writing over the guest, and a title that
 * cannot draw is easier to debug than one that has been overwritten.
 */
static int surface_hits_image(uint32_t base, uint32_t bytes)
{
    if (!g_xbox_image_hi || !bytes)
        return 0;
    return base < g_xbox_image_hi && base + bytes > g_xbox_image_lo;
}

/* Whether [va, va + bytes) is guest memory this runtime maps: RAM (with its
 * mirrors, xbox_GetMappedSize) or the contiguous window. An address the
 * pushbuffer supplies is the title's to get right, but one it got wrong --
 * a DMA offset past the object, an uninitialised word -- must cost the
 * title its write, not the runtime a SIGSEGV on an unmapped page (fuzz_pb:
 * a semaphore release to 0x7FFFFFF0). The hardware would fault the DMA. */
static int guest_span_ok(uint32_t va, uint32_t bytes)
{
    uint64_t end = (uint64_t)va + bytes;
    if (end <= xbox_GetMappedSize())
        return 1;
    return va >= XBOX_CONTIG_BASE && end <= (uint64_t)XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE;
}

/* Where a DMA-object offset actually lives.
 *
 * NV097_SET_SURFACE_COLOR_OFFSET is an offset inside the colour DMA object,
 * and for a framebuffer that object covers physical memory -- so the offset
 * is a physical address, not a guest VA. Those are the same number in this
 * runtime, which is why treating it as a VA works until it does not: on
 * hardware the image is mapped at VA 0x00010000 from arbitrary physical
 * pages, so a framebuffer at physical 0x84000 does not overlap it. Here it
 * would.
 *
 * The title tells us which it is by where it allocated. Half-Life 2's
 * framebuffer comes from MmAllocateContiguousMemory, which this runtime
 * serves from the window at XBOX_CONTIG_BASE, so physical P is visible at
 * XBOX_CONTIG_BASE + P -- clear of the image, and the same bytes the title's
 * own writes and the framebuffer window reach.
 *
 * So: use the offset as a VA when that is credible, and fall back to the
 * physical mirror exactly when it is not. Titles whose surfaces already sit
 * in ordinary RAM (Wreckless renders to the tiled alias of physical
 * 0x01954000) keep the first path and are unaffected.
 */
/* The base of a DMA object, looked up the way PFIFO does: the handle's
 * RAMHT entry (PFIFO_RAMHT, 0x002210, places the table in instance memory,
 * PRAMIN at 0x700000) names the object's instance, and the object's third
 * word is its page frame, the top of its first the low bits (xemu's
 * nv_dma_load). XDK D3D writes all of it through the register aperture at
 * init, and the aperture keeps what was written. Every other context here is
 * taken to start at physical 0 (dma_resolve), which XDK D3D's surface and
 * texture objects do; the semaphore's need not. Double-S.T.E.A.L 2's (handle
 * 8) starts at 0x2000, where [device+0x30] says D3D reads the fence, and
 * releases written at offset 0 from physical 0 left the fence unowned.
 * *ok = 0 when no entry is found: the caller keeps base 0. */
/* The register aperture is plain memory at its Xbox address
 * (xbox_memory_layout.c), mapped before the executor runs. PRAMIN (instance
 * memory) is at +0x700000 in it. */
static volatile uint32_t *pramin_words(void)
{
    return (volatile uint32_t *)((uint8_t *)xbox_GetMemoryOffset() + 0xFD000000u + 0x700000u);
}

/* A handle's object, as the byte offset of its instance in PRAMIN; 0 when
 * the handle has no RAMHT entry or its instance is out of range. */
static uint32_t ramht_instance(uint32_t handle)
{
    volatile uint32_t *ramht_reg = (volatile uint32_t *)
        ((uint8_t *)xbox_GetMemoryOffset() + 0xFD000000u + 0x002210u);
    volatile uint32_t *pramin = pramin_words();
    uint32_t ramht = *ramht_reg, table, size, i, inst;

    table = ((ramht >> 4) & 0x1Fu) << 12;
    size = 1u << (((ramht >> 16) & 3u) + 12);
    /* A scan, not xemu's hash: the table is at most 32 KB, this runs once per
     * context change, and a scan cannot get the channel-id fold wrong. */
    for (i = 0; i + 8 <= size; i += 8) {
        if (pramin[(table + i) / 4] == handle
                && (pramin[(table + i + 4) / 4] & 0x80000000u)) {
            inst = (pramin[(table + i + 4) / 4] & 0xFFFFu) << 4;
            return inst && inst + 12 <= 0x100000u ? inst : 0;
        }
    }
    return 0;
}

static uint32_t dma_object_base(uint32_t handle, int *ok)
{
    uint32_t inst = ramht_instance(handle), flags, frame;
    volatile uint32_t *pramin = pramin_words();

    *ok = 0;
    if (!inst)
        return 0;
    flags = pramin[inst / 4];
    frame = pramin[inst / 4 + 2];
    *ok = 1;
    return (frame & 0xFFFFF000u) | (flags >> 20);
}

/* A handle's object class (the low byte of its instance's first word, as
 * PGRAPH reads it: xemu's GRCLASS); 0 when the handle has no entry. */
static uint32_t object_class(uint32_t handle)
{
    uint32_t inst = ramht_instance(handle);
    return inst ? pramin_words()[inst / 4] & 0xFFu : 0;
}

static uint32_t s_sema_dma_base;           /* the semaphore context's base */

static uint32_t dma_resolve(uint32_t offset)
{
    extern uint32_t xbox_ContiguousAllocatedBytes(void);

    /* Did this runtime hand the offset out as contiguous memory? Then the
     * bytes live in the window, and that is not a guess: the arena is a bump
     * allocator from XBOX_CONTIG_BASE, so everything below its high-water
     * mark is memory some MmAllocateContiguousMemory call returned. The
     * title's own writes go through the window, so the executor's must too.
     *
     * Checking this BEFORE the image test is the whole point. The image test
     * only catches an offset that would land on the title's code, and whether
     * it does is an accident of where the image happens to end: Half-Life 2's
     * colour surface is physical 0x00A6C000, which clears the image by 700 KB.
     * So it looked like an ordinary VA, and the executor cleared 1.2 MB of
     * black straight through the guest heap -- which faulted the title three
     * frames later on a pointer that had been overwritten, while the real
     * framebuffer at 0x80A6C000 stayed untouched and the screen stayed black. */
    /* RECOMP_DEBUG=mem_alias: the window shows RAM except where it keeps its
     * own pages (below the image's end, the toolkit region and stack). The
     * arena places blocks from the top of RAM there, so its high-water mark
     * says little: a page the arena handed out is the window (the same bytes
     * as RAM where aliased), anything else RAM, where a heap page's or the
     * image's own number points. */
    if (xbox_MemAliasOn() && offset < XBOX_CONTIG_SIZE)
        return xbox_ContiguousPageMap()[offset >> 12] ? XBOX_CONTIG_BASE + offset
                                                      : offset;
    if (offset < xbox_ContiguousAllocatedBytes())
        return XBOX_CONTIG_BASE + offset;
    if (!surface_hits_image(offset, 1))
        return offset;
    if ((uint64_t)offset < XBOX_CONTIG_SIZE)
        return XBOX_CONTIG_BASE + offset;
    return offset;                         /* nothing better to offer */
}

static int surface_write_refused(uint32_t base, uint64_t bytes, const char *what)
{
    static int said, said_unmapped;

    /* Not guest memory at all (fuzz_pb: a colour offset whose clear ran into
     * an unmapped page): refused like the image, and said once. */
    if (bytes > 0xFFFFFFFFu || !guest_span_ok(base, (uint32_t)bytes)) {
        if (!said_unmapped++)
            fprintf(stderr, "  [GPU] REFUSING to %s surface 0x%08X (+%llu bytes): not guest"
                    " memory\n", what, base, (unsigned long long)bytes);
        return 1;
    }
    if (!surface_hits_image(base, (uint32_t)bytes))
        return 0;
    if (!said) {
        said = 1;
        fprintf(stderr,
                "  [GPU] REFUSING to %s surface 0x%08X..0x%08X: that overlaps "
                "the loaded image (0x%08X..0x%08X).\n"
                "  [GPU]   SET_SURFACE_COLOR_OFFSET is a DMA-object offset, not "
                "a guest VA, and this executor treats it as one. Writing here "
                "would destroy the title's own code and globals.\n",
                what, base, base + (uint32_t)bytes, g_xbox_image_lo, g_xbox_image_hi);
        fflush(stderr);
    }
    return 1;
}

/* NV097 methods this executor acts on. */
/* Blending. The pair this title programs, read from its own pushbuffer
 * rather than guessed: BLEND_ENABLE written 1168 times and left on,
 * SFACTOR 0x0302 (SRC_ALPHA) and DFACTOR 0x0303 (ONE_MINUS_SRC_ALPHA).
 * ALPHA_TEST_ENABLE is written 390 times and left at zero, so this is
 * blending and not an alpha test. */
#define NV097_SET_BLEND_ENABLE            0x0304
#define NV097_SET_BLEND_FUNC_SFACTOR      0x0344
#define NV097_SET_BLEND_FUNC_DFACTOR      0x0348
#define NV097_SET_BLEND_COLOR             0x034C
#define NV097_SET_BLEND_EQUATION          0x0350
#define NV097_SET_LOGIC_OP_ENABLE         0x17BC   /* xemu nv2a_regs.h */
#define NV097_SET_LOGIC_OP                0x17C0
#define NV_BLEND_SRC_ALPHA                0x0302
#define NV_BLEND_ONE_MINUS_SRC_ALPHA      0x0303

#define NV097_SET_SURFACE_CLIP_HORIZONTAL 0x0200
#define NV097_SET_SURFACE_CLIP_VERTICAL   0x0204
#define NV097_SET_SURFACE_FORMAT          0x0208
#define NV097_SET_SURFACE_PITCH           0x020C
#define NV097_SET_SURFACE_COLOR_OFFSET    0x0210
#define NV097_SET_COLOR_CLEAR_VALUE       0x1D90
#define NV097_SET_CLEAR_RECT_HORIZONTAL   0x1D98
#define NV097_SET_CLEAR_RECT_VERTICAL     0x1D9C
#define NV097_CLEAR_SURFACE               0x1D94
#define NV097_SET_VERTEX_DATA_ARRAY_OFFSET 0x1720   /* +i*4, 16 attributes */
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT 0x1760   /* +i*4 */
#define NV097_SET_BEGIN_END               0x17FC
#define NV097_SET_TEXTURE_OFFSET          0x1B00   /* +i*0x40 */
#define NV097_SET_TEXTURE_FORMAT          0x1B04
#define NV097_SET_TEXTURE_ADDRESS         0x1B08
#define NV097_SET_TEXTURE_CONTROL1        0x1B10
#define NV097_SET_TEXTURE_IMAGE_RECT      0x1B1C
/* The buffer flip. A title double-buffers by telling the GPU which buffer
 * the CRTC reads and which it draws into, advancing the write index and
 * then stalling until the flip has happened. Ignoring these means the
 * stall never clears: Half-Life 2's loader submits its initialisation,
 * asks for a flip, and waits for it in a loop that makes no kernel calls
 * and burns no dispatch, which reads as a hang with no cause.
 *
 * ponytail: the flip completes the moment it is asked for, because there is
 * no scanout to be in the middle of. That makes every frame land instantly
 * and a title that paces itself on the flip runs as fast as it can draw.
 * Pacing wants the vblank clock in the kernel, not a sleep in here. */
#define NV097_SET_FLIP_READ               0x0120
#define NV097_SET_FLIP_WRITE              0x0124
#define NV097_SET_FLIP_MODULO             0x0128
#define NV097_NO_OPERATION                0x0100
#define NV097_FLIP_INCREMENT_WRITE        0x012C
#define NV097_FLIP_STALL                  0x0130
#define NV097_ARRAY_ELEMENT16             0x1800
#define NV097_ARRAY_ELEMENT32             0x1808
/* Draw a run of vertices straight out of the arrays, with no index list:
 * bits 0..23 are the first vertex, bits 24..31 the count minus one. It may
 * appear several times inside one BEGIN_END to draw a longer run. */
#define NV097_DRAW_ARRAYS                 0x1810
#define NV097_INLINE_ARRAY                0x1818
/* Immediate-mode vertices. SET_VERTEX3F/4F carry the position, and writing
 * its last component completes a vertex using whatever the SET_VERTEX_DATA*
 * registers currently hold for the other attributes. This is how Half-Life
 * 2's Xbox loader and the game's own 2D drawing submit every quad -- neither
 * uses INLINE_ARRAY -- so without these the executor saw SET_BEGIN_END pairs
 * with nothing attached and reported `draws 0` while a million and a half
 * textured quads a minute went past it. */
#define NV097_SET_VERTEX3F                0x1500   /* +0..0x08, 3 floats */
#define NV097_SET_VERTEX4F                0x1518   /* +0..0x0C, 4 floats */
/* The named immediate-mode attribute methods, 0x1530..0x16CF (SET_NORMAL3F,
 * SET_DIFFUSE_COLOR4F/3F/4UB, SET_TEXCOORDn_2F/4F/2S/4S, SET_FOG_COORD,
 * SET_WEIGHTnF...): each sets the current value of one attribute slot, as
 * SET_VERTEX_DATA* does by number. Decoded by named_attr (s_named_attr). */
#define NV097_NAMED_ATTR_FIRST            0x1530
#define NV097_NAMED_ATTR_END              0x16D0
#define NV097_SET_VERTEX_DATA2F_M        0x1880   /* + attr*8,  2 floats */
#define NV097_SET_VERTEX_DATA4F_M         0x1A00   /* + attr*16, 4 floats */
#define NV097_SET_VERTEX_DATA4UB          0x1940   /* + attr*4,  4 x u8 */

/* One immediate vertex, as this file packs it for the shared draw path:
 * all 16 attributes as float4 (upstream 5c3a42c). 1024 such vertices fit
 * the 64K-dword inline buffer. */
#define IMM_VERTEX_DWORDS (NV_VERTEX_ATTRS * 4)

#define NV097_CLEAR_COLOR_MASK            0xF0   /* R,G,B,A bits */
#define NV097_SET_COLOR_MASK              0x0358

/* GPU completion fences. D3D names a semaphore DMA object once, points the
 * semaphore at a word inside it once, and from then on asks the back end to
 * write the fence value it has just submitted -- a title typically sends the
 * first two once and the release a few times a frame. The title's fence wait spins on that
 * word, so writing it HERE, when the executor reaches it in the stream, is
 * what makes the fence mean "the GPU got this far". The old answer, mirroring
 * "submitted" into "completed" from the ack thread (xbox_Nv2aMirrorFence),
 * said the work was done before anything had read it. */
#define NV097_SET_CONTEXT_DMA_SEMAPHORE   0x01A4
#define NV097_SET_SEMAPHORE_OFFSET        0x1D6C
#define NV097_BACK_END_WRITE_SEMAPHORE_RELEASE 0x1D70

/* VertexAttr, Texture and the decoded state's layout: nv2a_pb_state.h. */
static struct nv2a_pb_gpu s_gpu;

/* Releases written, and where the last one landed. fence_mirrors_tick reads
 * them to decide whether its mirror is still needed; both run on the NV2A ack
 * thread, which is also the thread that drives this executor. */
static uint32_t s_inline_overflow;      /* INLINE_ARRAY dwords past NV_MAX_INLINE */
static uint32_t s_ff_imm_batches, s_ff_imm_culled, s_ff_other_batches, s_ff_inline_batches;
static uint32_t s_ff_prog_batches;      /* array batches run as nv2a_vsh_ff_program */
/* Fixed-function batches under SET_SKIN_MODE / SET_LIGHTING_ENABLE (and
 * those with a local or spot light, the most lights seen), how many the
 * program drew skinned or lit, how many dropped lights to fit. */
static uint32_t s_ff_skin_batches, s_ff_lit_batches, s_ff_lit_local_batches;
static uint32_t s_ff_lit_max_lights, s_ff_skinlit_prog_batches, s_ff_lit_dropped;
/* SET_SURFACE_CLIP_HORIZONTAL / VERTICAL as sent, in 1x pixels; s_gpu.clip_*
 * hold them at the surface's stored size (nv2a_aa_factor). */
static uint32_t s_clip_raw_h, s_clip_raw_v;
static uint32_t s_imm_flushes, s_imm_dropped;
static uint32_t s_idx_overflow;         /* batches that lost indices past NV_MAX_INDICES */
static int      s_idx_cut;              /* the open batch has lost some */
static uint32_t s_idx_max;              /* largest idx_count drawn */
static uint32_t s_idx_over_ffff;        /* indices past 0xFFFF, truncated to 16 bits */
static uint32_t s_xv_fail;              /* program batches dropped: no scratch */

/* Indices past NV_MAX_INDICES are dropped, which cuts the far end off a big
 * mesh with no other sign: say so once, and count the batch at its END. */
static void note_idx_overflow(void)
{
    static int warned;
    s_idx_cut = 1;
    if (!warned++)
        fprintf(stderr, "  [GPU] index batch over %u indices: the rest is dropped\n",
                (unsigned)NV_MAX_INDICES);
}

/* For the backend smoke test: the counters the summary line prints. */
void nv2a_pb_exec_idx_stats(uint32_t *max, uint32_t *overflowed, uint32_t *over_ffff)
{
    if (max) *max = s_idx_max;
    if (overflowed) *overflowed = s_idx_overflow;
    if (over_ffff) *over_ffff = s_idx_over_ffff;
}

static uint32_t s_sema_releases;
static uint32_t s_sema_last_va, s_sema_last_value;

/* Visibility tests: D3DDevice_BeginVisibilityTest / EndVisibilityTest, which
 * are NV2A pixel-count reports. Begin sends CLEAR_REPORT_VALUE and
 * SET_ZPASS_PIXEL_COUNT_ENABLE(1). End sends ZPASS_PIXEL_COUNT_ENABLE(0) and
 * GET_REPORT(type 1 << 24 | offset): the GPU then writes a 16-byte report at
 * that offset in the report DMA object, {timestamp (8), count (4), status
 * (4)}. D3D writes 0xFFFFFFFF to the status first, and
 * GetVisibilityTestResult returns D3DERR_TESTINCOMPLETE until it changes.
 *
 * With no GET_REPORT the status never changed, so every test stayed
 * incomplete. A title can decide from these tests whether to draw the
 * player character, which then was not drawn at all on either backend.
 *
 * The count is xemu's: fragments that pass the depth, stencil and alpha
 * tests while counting is enabled. The CPU rasteriser counts them
 * (put_pixel). A backend that draws on a GPU cannot report a count to the
 * walker yet, so its tests report every test as visible (RECOMP_ZPASS_FIXED,
 * default 0x10000), the same as a GL occlusion query that saw the whole
 * object. The report DMA object is not read: XDK D3D's covers physical memory
 * from 0, the same assumption the semaphore makes. */
#define NV097_SET_CONTEXT_DMA_REPORT        0x01A8
#define NV097_CLEAR_REPORT_VALUE            0x17C8
#define NV097_SET_ZPASS_PIXEL_COUNT_ENABLE  0x17CC
#define NV097_GET_REPORT                    0x17D0
static uint32_t s_zpass_count;           /* since the last CLEAR_REPORT_VALUE */
static int      s_zpass_enable;

/* The rasteriser's per-pixel counters, when a worker thread draws rows of a
 * triangle (fast_rows_parallel): each thread counts into its own, merged
 * into s_gpu, s_vsh and s_zpass_count afterwards. NULL on the executor
 * thread outside that, where the globals are written directly. */
typedef struct {
    uint64_t pixels, z_rejected, a_rejected;
    uint32_t zpass, pixel_max;
    int      max_y;                     /* row pixel_max was set on, -1 none */
} RasterCount;
static NV_TLS RasterCount *t_cnt;
static uint32_t s_reports, s_reports_zero;
uint32_t nv2a_pb_exec_semaphore_releases(void) { return s_sema_releases; }
uint32_t nv2a_pb_exec_semaphore_last_va(void) { return s_sema_last_va; }
uint32_t nv2a_pb_exec_semaphore_last_value(void) { return s_sema_last_value; }

/* Switches come from recomp_env(): read once at startup, an array load per
 * lookup. The walker consults them per method, batch and triangle, and a
 * getenv there (a locked linear scan under Wine) was most of its time. */

/* Unhandled methods, ranked. The interesting output is not that something was
 * skipped but which things dominate, because that is the order to implement
 * them in. */
#define PB_EXEC_MAX_UNHANDLED 2048
typedef struct { uint32_t method, count, last_param; } PbUnhandled;
static PbUnhandled s_unhandled[PB_EXEC_MAX_UNHANDLED];
static int s_unhandled_count;

/* Every texture-stage register, as the title last set it.
 * Texturing is not implemented yet; knowing which formats and sizes a title
 * actually programs is what decides which ones are worth implementing. */
static uint32_t s_tex_reg[NV_TEX_REGS];
static uint8_t  s_tex_set[NV_TEX_REGS];

static void record_tex_reg(uint32_t method, uint32_t param)
{
    s_tex_reg[(method - NV_TEX_FIRST) / 4] = param;
    s_tex_set[(method - NV_TEX_FIRST) / 4] = 1;
    /* Resolved on write, not at sample time, as SET_TEXTURE_OFFSET is. */
    if (method == 0x1B20u)              /* stage 0 SET_TEXTURE_PALETTE */
        nv2a_tex_palette_decode(param, dma_resolve, &s_gpu.tex.palette,
                                &s_gpu.tex.pal_len);
    /* A pitch is a linear texture's property. A swizzled one has no rows and
     * so no pitch, and requiring one here refused every swizzled texture --
     * which is nearly all of them, since swizzled is the Xbox default. That
     * left the title's own textures unsampled and every textured quad drawn in
     * flat vertex colour. */
    s_gpu.tex.valid = s_gpu.tex.offset && s_gpu.tex.width && s_gpu.tex.height
                   && (nv2a_tex_size_from_format(s_gpu.tex.color)
                       || s_gpu.tex.pitch);
}

/* Every distinct texture a batch was drawn with, and how many batches used it.
 *
 * The per-draw verbose print shows the first few draws of the first frame,
 * which is enough to see that texturing works at all and not enough to answer
 * "is a font page ever bound". This is the same shape as the unhandled-method
 * table below it: a small set, ranked, printed with the rest of the report. */
#define PB_EXEC_MAX_TEXTURES 64
typedef struct {
    uint32_t offset, color, width, height, batches;
} PbTexUse;
static PbTexUse s_tex_use[PB_EXEC_MAX_TEXTURES];
static int s_tex_use_count;

/* Defined below, next to the sampler it goes through. */
static void dump_texture_bmp(uint32_t seq);

/* Repeat dumps are numbered from well past the first-use sequence, so a
 * listing sorts them after the textures they came from and no first-use file
 * is ever overwritten by one. */
#define TEX_DUMP_SEQ_BASE 1000u
#define TEX_DUMP_SEQ_MAX  40u

static void note_texture_use(void)
{
    int i;

    if (!s_gpu.tex.valid)
        return;
    for (i = 0; i < s_tex_use_count; i++) {
        if (s_tex_use[i].offset == s_gpu.tex.offset
         && s_tex_use[i].color  == s_gpu.tex.color) {
            s_tex_use[i].batches++;
            /* Dump a surface that is redrawn, every Nth time it is bound.
             *
             * First use alone cannot tell a decode error that is wrong in
             * every frame from one that accumulates across them. A block
             * transform that is wrong is wrong on its own, in the keyframe
             * as much as anywhere; motion compensation that is wrong starts
             * from a clean keyframe and smears further with each predicted
             * frame after it. In a single frame the two look identical, and
             * in a sequence they look nothing alike -- so the sequence is
             * what has to be captured.
             *
             * It belongs on this side of the return: a video surface keeps
             * one address for the whole film, so after the first frame it is
             * only ever found here, and the first-use dump below never fires
             * for it again. RECOMP_TEX_DUMP_EVERY=<n> sets the interval, and
             * RECOMP_TEX_DUMP still names the files. */
            {
                static int every = -1;
                static unsigned binds, seq;
                if (every < 0) {
                    const char *e = recomp_env(RENV_TEX_DUMP_EVERY);
                    every = e ? atoi(e) : 0;
                }
                if (every > 0 && ++binds % (unsigned)every == 0
                    && seq < TEX_DUMP_SEQ_MAX)
                    dump_texture_bmp(TEX_DUMP_SEQ_BASE + seq++);
            }
            return;
        }
    }
    if (s_tex_use_count < PB_EXEC_MAX_TEXTURES) {
        s_tex_use[s_tex_use_count].offset  = s_gpu.tex.offset;
        s_tex_use[s_tex_use_count].color   = s_gpu.tex.color;
        s_tex_use[s_tex_use_count].width   = s_gpu.tex.width;
        s_tex_use[s_tex_use_count].height  = s_gpu.tex.height;
        s_tex_use[s_tex_use_count].batches = 1;
        s_tex_use_count++;
        dump_texture_bmp((uint32_t)s_tex_use_count - 1);
    }
}

/* s_unhandled's slot for each method, plus one (0: not seen yet). Methods
 * are dword offsets below 0x2000, so method / 4 indexes it; the table itself
 * keeps first-seen order, which is what the report ranks from. A linear
 * search here ran for every unhandled method the title sends, tens of
 * thousands a frame. */
static uint16_t s_unhandled_slot[0x2000 / 4];
/* How many of the unhandled went to another subchannel than the 3D class's:
 * the other objects' methods (2D blits, memory copies) share the numbers. */
static uint32_t s_unhandled_subch[8];

static void note_unhandled(uint32_t method, uint32_t param)
{
    int fits = method < 0x2000 && !(method & 3), i;

    s_gpu.unhandled_total++;
    if (fits) {
        i = (int)s_unhandled_slot[method >> 2] - 1;
        if (i >= 0) {
            s_unhandled[i].count++;
            s_unhandled[i].last_param = param;
            return;
        }
    } else {
        /* An incrementing run carried past 0x1FFC: rare, searched. */
        for (i = 0; i < s_unhandled_count; i++) {
            if (s_unhandled[i].method == method) {
                s_unhandled[i].count++;
                s_unhandled[i].last_param = param;
                return;
            }
        }
    }
    if (s_unhandled_count < PB_EXEC_MAX_UNHANDLED) {
        s_unhandled[s_unhandled_count].method = method;
        s_unhandled[s_unhandled_count].count = 1;
        s_unhandled[s_unhandled_count].last_param = param;
        s_unhandled_count++;
        if (fits)
            s_unhandled_slot[method >> 2] = (uint16_t)s_unhandled_count;
    }
}

/* Read attribute `a` of vertex `index` as floats; 0, and (0,0,0,1), for a
 * type with no decoder or a vertex past the array. */
static int fetch_attr(const VertexAttr *a, uint32_t index, float out[4])
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint8_t *p;

    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (!a->size || !a->stride)
        return 0;
    if (s_gpu.inline_active) {
        /* The batch arrived as INLINE_ARRAY, so `offset` is a byte offset into
         * the buffered payload rather than a guest address -- and 0 is a legal
         * one there, which is why the offset test is on the other side of this
         * branch. */
        size_t at = (size_t)a->offset + (size_t)index * a->stride;
        if (at + 4 > (size_t)s_gpu.inline_count * 4)
            return 0;
        p = (const uint8_t *)s_gpu.inline_buf + at;
    } else {
        uint64_t va = (uint64_t)a->offset + (uint64_t)index * a->stride;
        if (!a->offset)
            return 0;
        /* The element's bytes (at most four 4-byte components) must be guest
         * memory: an offset or index the title got wrong reads 0s, not past
         * the mapping (fuzz_pb). */
        if (va > 0xFFFFFFFFu || !guest_span_ok((uint32_t)va, a->size * 4u))
            return 0;
        p = mem + va;
    }

    return nv2a_vtx_decode(a->type, a->size, p, out);
}

static uint32_t surf_fmt_bpp(uint32_t format);

static uint32_t surface_bpp(void)
{
    /* The surface format says it outright (SET_SURFACE_FORMAT's colour
     * field). Pitch / clip width -- the only way before -- is right only
     * while the clip spans the whole surface: Burnout 3 narrows the clip to
     * a 250-pixel window for its option values, 2560 / 250 came out as 10
     * bytes a pixel, and every such text quad was refused (upstream
     * 777c1cd). The pitch rule stays as the fallback for a colour code the
     * table does not know. */
    uint32_t bpp = surf_fmt_bpp(s_gpu.format);
    if (bpp)
        return bpp;
    if (!s_gpu.clip_w)
        return 0;
    return s_gpu.pitch / s_gpu.clip_w;
}


/* Write w x h pixels of a surface at host address `base` as a 24-bit BMP.
 * `swz` is a swizzled target's log2 width/height pair (0 for a pitch one);
 * `cfmt` the surface's SET_SURFACE_FORMAT, for a 16-bit one's layout
 * (nv2a_px16_rgb). */
/* `ramp` (768 bytes, red/green/blue: xbox_gamma.h), when not NULL: the
 * title's gamma ramp, for the present dumps. Each row is built in memory and
 * written whole: a 3-byte fwrite a pixel was ~920k calls for a 1280x720
 * frame, most of a dump's time on the executor's thread. */
static uint8_t s_bmp_ramp[768];
static int s_bmp_ramp_on;

static int write_bmp_at(const char *path, const uint8_t *base, uint32_t pitch,
                        uint32_t w, uint32_t h, uint32_t bpp, uint32_t swz, uint32_t cfmt,
                        const uint8_t *ramp)
{
    uint32_t row_bytes = w * 3, pad = (4 - (row_bytes & 3)) & 3, y, x;
    uint32_t filesz = 54 + (row_bytes + pad) * h, mx = 0, my = 0;
    uint8_t hdr[54], *row;
    FILE *f;
    int ok;

    row = (uint8_t *)calloc(1, (size_t)row_bytes + pad);
    if (!row)
        return 0;
    f = fopen(path, "wb");
    if (!f) {
        free(row);
        return 0;
    }
    if (swz)
        xbox_swizzle_masks(1u << (swz & 0xFF), 1u << (swz >> 8), &mx, &my);
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    ok = fwrite(hdr, 1, sizeof hdr, f) == sizeof hdr;
    for (y = h; ok && y-- > 0; ) {
        for (x = 0; x < w; x++) {
            uint8_t *bgr = row + (size_t)x * 3u;
            size_t i = swz ? (size_t)(swizzle_deposit(x, mx) | swizzle_deposit(y, my))
                           : (size_t)y * (pitch / bpp) + x;
            uint32_t v = bpp == 4 ? ((const uint32_t *)base)[i]
                                  : nv2a_px16_rgb(cfmt, ((const uint16_t *)base)[i]);
            bgr[0] = (uint8_t)v; bgr[1] = (uint8_t)(v >> 8); bgr[2] = (uint8_t)(v >> 16);
            if (ramp) {
                bgr[0] = ramp[512 + bgr[0]];
                bgr[1] = ramp[256 + bgr[1]];
                bgr[2] = ramp[bgr[2]];
            }
        }
        ok = fwrite(row, 1, (size_t)row_bytes + pad, f) == (size_t)row_bytes + pad;
    }
    ok = fclose(f) == 0 && ok;
    free(row);
    return ok;
}

/* The periodic present dumps (the report's and RECOMP_FB_DUMP_FLIPS') are
 * written by a thread of their own (POSIX): the executor makes guest memory
 * current (sync_guest), copies the frame and goes on; the file is written as
 * <path>.tmp and renamed when whole, so a run killed mid-write leaves no
 * half picture under the dump's name. Written synchronously before, each was
 * a 55-80 ms frame every 10 s in Double-S.T.E.A.L 2's Deck drive (dumps at
 * every flip with a frame time over 45 ms, [verified: ft.csv against the
 * dump lines]). Drained at exit. The listed dumps
 * (RECOMP_FB_DUMP_AT, whose "dumped" line a driver waits for) and
 * nv2a_pb_dump_frame stay synchronous. */
#if !defined(_WIN32)
#define BMPQ_MAX 4
static struct bmp_job {
    char path[512];
    uint8_t *px;                /* malloc'd, w x h at pitch w * bpp; freed here */
    uint32_t w, h, bpp, cfmt;
    int ramp_on;
    uint8_t ramp[768];
} s_bq[BMPQ_MAX];
static int s_bq_head, s_bq_n, s_bq_busy, s_bq_up;
static pthread_mutex_t s_bq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_bq_work = PTHREAD_COND_INITIALIZER;
static pthread_cond_t s_bq_room = PTHREAD_COND_INITIALIZER;

static void *bmp_writer(void *arg)
{
    (void)arg;
    for (;;) {
        struct bmp_job *j;
        char tmp[520];
        pthread_mutex_lock(&s_bq_mu);
        while (!s_bq_n)
            pthread_cond_wait(&s_bq_work, &s_bq_mu);
        j = &s_bq[s_bq_head];
        s_bq_busy = 1;
        pthread_mutex_unlock(&s_bq_mu);
        /* The slot stays taken (s_bq_n) until it is written. */
        snprintf(tmp, sizeof tmp, "%s.tmp", j->path);
        if (write_bmp_at(tmp, j->px, j->w * j->bpp, j->w, j->h, j->bpp, 0, j->cfmt,
                         j->ramp_on ? j->ramp : NULL)) {
            if (rename(tmp, j->path) != 0)
                fprintf(stderr, "  [GPU] dump %s: rename failed\n", j->path);
        } else {
            fprintf(stderr, "  [GPU] dump %s: write failed\n", j->path);
            unlink(tmp);
        }
        free(j->px);
        j->px = NULL;
        pthread_mutex_lock(&s_bq_mu);
        s_bq_head = (s_bq_head + 1) % BMPQ_MAX;
        s_bq_n--;
        s_bq_busy = 0;
        pthread_cond_broadcast(&s_bq_room);
        pthread_mutex_unlock(&s_bq_mu);
    }
    return NULL;
}

/* Every queued dump on disk, or 10 s gone. At exit and before a
 * synchronous dump (so files land in their order). */
static void bmp_drain(void)
{
    struct timespec until;
    if (!__atomic_load_n(&s_bq_up, __ATOMIC_ACQUIRE))
        return;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += 10;
    pthread_mutex_lock(&s_bq_mu);
    while (s_bq_n)
        if (pthread_cond_timedwait(&s_bq_room, &s_bq_mu, &until) != 0)
            break;
    pthread_mutex_unlock(&s_bq_mu);
}

static void bmp_drain_hook(const char *why)
{
    (void)why;
    bmp_drain();
}

/* Queue px (malloc'd; the queue owns it from here). 0 when no writer
 * thread could be had: the caller writes it itself. */
static int bmp_enqueue(const char *path, uint8_t *px, uint32_t w, uint32_t h, uint32_t bpp,
                       uint32_t cfmt, const uint8_t *ramp)
{
    struct bmp_job *j;
    if (!__atomic_load_n(&s_bq_up, __ATOMIC_ACQUIRE)) {
        pthread_t th;
        if (pthread_create(&th, NULL, bmp_writer, NULL) != 0)
            return 0;
        pthread_detach(th);
        atexit(bmp_drain);
        recomp_exit_hook_add(bmp_drain_hook);
        __atomic_store_n(&s_bq_up, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_lock(&s_bq_mu);
    while (s_bq_n == BMPQ_MAX)       /* a slow disk: wait for room, drop none */
        pthread_cond_wait(&s_bq_room, &s_bq_mu);
    j = &s_bq[(s_bq_head + s_bq_n) % BMPQ_MAX];
    snprintf(j->path, sizeof j->path, "%s", path);
    j->px = px;
    j->w = w; j->h = h; j->bpp = bpp; j->cfmt = cfmt;
    j->ramp_on = ramp != NULL;
    if (ramp)
        memcpy(j->ramp, ramp, sizeof j->ramp);
    s_bq_n++;
    pthread_cond_signal(&s_bq_work);
    pthread_mutex_unlock(&s_bq_mu);
    return 1;
}
#else
static void bmp_drain(void) { }
#endif

/* ── Present surface ─────────────────────────────────────────────────────
 *
 * Which colour surface a flip puts on screen, decided here for every backend
 * (nv2a_pb_present_state() in nv2a_pb_state.h).
 *
 * Not color_offset: by FLIP_STALL the XDK has already pointed that at the
 * next back buffer. Not the last surface drawn into either: a title renders
 * glow, shadow and downsample targets too, sometimes last -- one title's demo
 * ends each frame in a 320x240 target, and presenting that put
 * an inset on screen (D3D11) or dumped the wrong buffer (CPU).
 *
 * The rule is size first. A surface is the colour offset plus the size the
 * clip gives it, as the draws and clears that used it saw it. The size wanted
 * is the display's: that of the surface at the address AvSetDisplayMode
 * scans out (the largest, if the title used it at more than one size), or,
 * with no display mode yet, of the largest surface seen; and the pitch is
 * the display's too, once there is a display mode. A run of draws with the
 * clip at 640x480 but offset and pitch still those of the 320x240 target
 * (seen on the odd frame) is 640x480 but nothing the display could
 * scan out. Of the surfaces that size, the one drawn into most recently
 * since the last flip wins; if none
 * was, the one cleared most recently; if none was either, the frame on
 * screen stays. Nothing carries over from one flip to the next, so a stray
 * flip with an odd target bound decides that flip and no other.
 *
 * Three guards on that rule:
 *
 *  - The display address and a surface's offset are compared as physical
 *    addresses (low 28 bits). AvSetDisplayMode resolves the address it is
 *    given by its own rule (kernel_bridge.c: XBOX_CONTIG_BASE + fb whenever
 *    fb is below 64 MB), dma_resolve by another (the bare offset above the
 *    arena), and the two must not have to agree for the pick to work.
 *
 *  - Only surfaces the display could scan out set the size: the pitch test
 *    applies to the size scan too, and a surface not drawn or cleared for
 *    PRESENT_STALE_FLIPS flips is stale. At the display address the largest
 *    fresh surface sets the size; when only stale ones sit there, the
 *    largest of those still does, so no candidate qualifies and the screen
 *    stays (a pause screen, or a smaller surface drawn elsewhere while the
 *    back buffers idle, cannot take over). Only when nothing at all sits at
 *    the display address does the largest fresh surface anywhere set it.
 *    Without the staleness test an entry left from an earlier, larger display
 *    mode at a reused address would pin the size for the rest of the run, no
 *    surface of that size is ever drawn again, and the screen freezes on the
 *    last pick before the mode change.
 *
 *  - Field rendering (D3DPRESENTFLAG_FIELD): half-height back buffers at
 *    twice the display's pitch. When no surface since the last display mode
 *    set has had the display's own pitch (once seen, s_pitch_seen latches it,
 *    stale or later evicted; a mode set clears it, since buffers drawn
 *    before it say nothing about the new mode), a surface at twice it
 *    qualifies instead, with a warning the first time. The runtime does not interleave fields anywhere, so such a
 *    pick shows one field; it beats presenting the buffer about to be drawn.
 *
 * The extent shown is the display's, not the clip a frame happened to use.
 * The display scans out every line of its mode whatever clip the title drew
 * with. Burnout 3 draws its menus and loading screens through a 640x464
 * header of the 640x480 back buffer (the picture in rows 16-463, black
 * below), its races and its 3D menus at 640x480. Presenting the extent of
 * the pick stretched 464 lines to the window's height once the 640x480 one
 * went stale (PRESENT_STALE_FLIPS after the last full-height frame), so a
 * menu or loading screen came up at the right height and grew about 3.4%
 * two seconds later, with the bottom border gone (BO-151). So the largest
 * extent at the display address since the last mode set, at the display's
 * pitch, is latched (s_mode_w/h: surviving staleness and eviction), and a
 * pick of that width and pitch but fewer lines is shown at the latched
 * height. The rows below the clip are the buffer's own, as on the console. */
/* Every (surface, extent) pair a frame draws has an entry. Burnout 3's
 * Crash mode uses 19 a frame: five extents of each back buffer (640x480,
 * 640x464, 640x463, 639x403, 159x344) and 14 off-screen targets. With 16
 * the LRU evicted the back buffer not on screen, so the two buffers saw
 * different largest sizes and the presented extent alternated between
 * 640x480 and 640x464 every flip: the picture jumped (BO-49). */
#define PRESENT_MAX 64
#define PRESENT_STALE_FLIPS 120u
static struct {
    uint32_t offset, w, h, pitch, format;
    uint32_t last_flip;                  /* s_gpu.flips at its last use */
    uint64_t last_use, last_draw, last_clear;
} s_psurf[PRESENT_MAX];
static uint64_t s_psurf_seq, s_psurf_flip_seq;
static int s_psurf_last = PRESENT_MAX;   /* present_note's last entry */
static struct nv2a_pb_present s_present;

/* RECOMP_PRESENT_TRACE=1: the order this frame used its surfaces in (runs of
 * draws and clears per surface), printed at a flip whose pick is not the
 * surface picked two flips before -- a double-buffered title alternates, so
 * that is the flip worth explaining. */
#define PTRACE_MAX 48
static struct { uint32_t offset, w, h, pitch, draws, clears; } s_ptrace[PTRACE_MAX];
static int s_ptrace_n, s_ptrace_on = -1;

/* The rectangle each surface's draws were clipped to since the last flip
 * (present_note; nv2a_pb_present draw_x0..), by surface offset. */
#define DRAWN_MAX 8
static struct { uint32_t offset, x0, y0, x1, y1; } s_drawn[DRAWN_MAX];
static int s_drawn_n;

static void drawn_note(void)
{
    uint32_t x0 = s_gpu.clip_x, y0 = s_gpu.clip_y;
    uint32_t x1 = x0 + s_gpu.clip_w, y1 = y0 + s_gpu.clip_h;
    int i;

    for (i = 0; i < s_drawn_n; i++)
        if (s_drawn[i].offset == s_gpu.color_offset)
            break;
    if (i == s_drawn_n) {
        if (s_drawn_n == DRAWN_MAX)
            return;
        s_drawn_n++;
        s_drawn[i].offset = s_gpu.color_offset;
        s_drawn[i].x0 = x0; s_drawn[i].y0 = y0;
        s_drawn[i].x1 = x1; s_drawn[i].y1 = y1;
        return;
    }
    if (x0 < s_drawn[i].x0) s_drawn[i].x0 = x0;
    if (y0 < s_drawn[i].y0) s_drawn[i].y0 = y0;
    if (x1 > s_drawn[i].x1) s_drawn[i].x1 = x1;
    if (y1 > s_drawn[i].y1) s_drawn[i].y1 = y1;
}

/* A draw (clear = 0) or colour clear (clear = 1) into the current surface. */
static void present_note(int clear)
{
    uint32_t w = s_gpu.clip_x + s_gpu.clip_w, h = s_gpu.clip_y + s_gpu.clip_h;
    int i, e = -1, lru = 0;

    if (!s_gpu.color_offset || !w || !h)
        return;
    if (!clear)
        drawn_note();
    /* Most notes repeat the previous one's surface and extent. */
    if (s_psurf_last < PRESENT_MAX && s_psurf[s_psurf_last].offset == s_gpu.color_offset
            && s_psurf[s_psurf_last].w == w && s_psurf[s_psurf_last].h == h)
        e = s_psurf_last;
    for (i = 0; e < 0 && i < PRESENT_MAX; i++) {
        if (s_psurf[i].offset == s_gpu.color_offset
                && s_psurf[i].w == w && s_psurf[i].h == h) {
            e = i;
            break;
        }
        if (s_psurf[i].last_use < s_psurf[lru].last_use)
            lru = i;
    }
    if (e < 0) {
        e = lru;
        memset(&s_psurf[e], 0, sizeof s_psurf[e]);
        s_psurf[e].offset = s_gpu.color_offset;
        s_psurf[e].w = w;
        s_psurf[e].h = h;
    }
    s_psurf_last = e;
    s_psurf[e].pitch = s_gpu.pitch;
    s_psurf[e].format = s_gpu.format;
    s_psurf[e].last_flip = s_gpu.flips;
    s_psurf[e].last_use = ++s_psurf_seq;
    if (s_ptrace_on < 0)
        s_ptrace_on = recomp_env(RENV_PRESENT_TRACE) != NULL;
    if (s_ptrace_on) {
        int n = s_ptrace_n;
        if (!n || s_ptrace[n - 1].offset != s_gpu.color_offset
                || s_ptrace[n - 1].w != w || s_ptrace[n - 1].h != h
                || s_ptrace[n - 1].pitch != s_gpu.pitch) {
            if (n == PTRACE_MAX)
                n = PTRACE_MAX - 1;      /* keep the tail: the end of the frame */
            else
                s_ptrace_n++;
            s_ptrace[n].offset = s_gpu.color_offset;
            s_ptrace[n].w = w; s_ptrace[n].h = h; s_ptrace[n].pitch = s_gpu.pitch;
            s_ptrace[n].draws = s_ptrace[n].clears = 0;
        }
        if (clear)
            s_ptrace[s_ptrace_n - 1].clears++;
        else
            s_ptrace[s_ptrace_n - 1].draws++;
    }
    if (clear)
        s_psurf[e].last_clear = s_psurf_seq;
    else
        s_psurf[e].last_draw = s_psurf_seq;
}

/* Whether s_psurf[i] is in use and (with a display mode) at the pitch
 * `want` -- the display's, or twice it for fields. */
static int present_pitch_ok(int i, uint32_t want)
{
    return s_psurf[i].offset && (!want || s_psurf[i].pitch == want);
}

/* Drawn or cleared within the last PRESENT_STALE_FLIPS flips. */
static int present_fresh(int i)
{
    return s_gpu.flips - s_psurf[i].last_flip <= PRESENT_STALE_FLIPS;
}

/* At FLIP_STALL: pick what it presents, into s_present. */
static void present_pick(void)
{
    static int warned_field;
    static uint32_t s_pitch_seen;        /* a display pitch some surface had */
    static uint32_t s_mode_gen, s_mode_flip;
    static uint32_t s_mode_w, s_mode_h;  /* largest extent at the display since the mode set */
    uint32_t gen = xbox_DisplayModeGeneration();
    uint32_t disp_pitch = 0, disp = xbox_GetDisplayFramebuffer(&disp_pitch);
    uint32_t tw = 0, th = 0, want = disp_pitch;
    uint64_t area = 0, stale_area = 0;
    uint32_t stale_w = 0, stale_h = 0;
    int i, pass, at_disp, best = -1;

    /* Field pitch only if no surface since the last mode set has had the
     * display's own. */
    if (gen != s_mode_gen) {
        s_mode_gen = gen;
        s_mode_flip = s_gpu.flips;
        s_pitch_seen = 0;
        s_mode_w = s_mode_h = 0;
    }
    for (i = 0; i < PRESENT_MAX && disp_pitch && s_pitch_seen != disp_pitch; i++)
        if (s_psurf[i].offset && s_psurf[i].pitch == disp_pitch
                && s_psurf[i].last_flip >= s_mode_flip)
            s_pitch_seen = disp_pitch;
    if (disp_pitch && s_pitch_seen != disp_pitch)
        want = disp_pitch << 1;

    /* Size, pass 0: the largest fresh surface at the display address, else
     * the largest stale one there (which leaves no candidate). */
    for (i = 0; disp && i < PRESENT_MAX; i++) {
        uint64_t a = (uint64_t)s_psurf[i].w * s_psurf[i].h;
        if (!present_pitch_ok(i, want)
                || (dma_resolve(s_psurf[i].offset) & 0x0FFFFFFFu)
                   != (disp & 0x0FFFFFFFu))
            continue;
        if (s_psurf[i].pitch == disp_pitch && s_psurf[i].last_flip >= s_mode_flip
                && a > (uint64_t)s_mode_w * s_mode_h) {
            s_mode_w = s_psurf[i].w;
            s_mode_h = s_psurf[i].h;
        }
        if (present_fresh(i)) {
            if (a > area) {
                area = a;
                tw = s_psurf[i].w;
                th = s_psurf[i].h;
            }
        } else if (a > stale_area) {
            stale_area = a;
            stale_w = s_psurf[i].w;
            stale_h = s_psurf[i].h;
        }
    }
    at_disp = area || stale_area;
    if (!area && stale_area) {
        area = stale_area;
        tw = stale_w;
        th = stale_h;
    }
    /* Pass 1, only with nothing at the display address: the largest fresh
     * surface anywhere. */
    for (i = 0; !at_disp && i < PRESENT_MAX; i++) {
        uint64_t a = (uint64_t)s_psurf[i].w * s_psurf[i].h;
        if (a > area && present_pitch_ok(i, want) && present_fresh(i)) {
            area = a;
            tw = s_psurf[i].w;
            th = s_psurf[i].h;
        }
    }
    if (area && disp_pitch && want != disp_pitch && !warned_field) {
        warned_field = 1;
        fprintf(stderr, "  [GPU] present: no surface since display mode set %u"
                " (flip %u) has the display pitch %u; presenting %ux%u at pitch"
                " %u (field rendering?) -- one field only, fields are not"
                " interleaved\n", s_mode_gen, s_mode_flip, disp_pitch, tw, th,
                want);
    }
    /* Of that size and pitch: the newest draw since the last flip, else the
     * newest clear. */
    for (pass = 0; pass < 2 && area && best < 0; pass++) {
        uint64_t top = s_psurf_flip_seq;
        for (i = 0; i < PRESENT_MAX; i++) {
            uint64_t when = pass == 0 ? s_psurf[i].last_draw : s_psurf[i].last_clear;
            if (s_psurf[i].w == tw && s_psurf[i].h == th
                    && present_pitch_ok(i, want) && when > top) {
                top = when;
                best = i;
            }
        }
    }
    if (s_ptrace_on > 0) {
        static uint32_t pick[2];
        uint32_t now = best >= 0 ? s_psurf[best].offset : s_present.offset;
        if (pick[0] && now != pick[0]) {
            fprintf(stderr, "[PRESENT] flip %u picks 0x%08X (2 flips ago 0x%08X),"
                    " display %ux%u at 0x%08X; this frame's surfaces:\n",
                    s_gpu.flips, now, pick[0], tw, th, disp);
            for (i = 0; i < s_ptrace_n; i++)
                fprintf(stderr, "[PRESENT]   0x%08X %ux%u pitch %u: %u draws %u clears\n",
                        s_ptrace[i].offset, s_ptrace[i].w, s_ptrace[i].h,
                        s_ptrace[i].pitch, s_ptrace[i].draws, s_ptrace[i].clears);
        }
        pick[0] = pick[1];
        pick[1] = now;
        s_ptrace_n = 0;
    }
    if (best >= 0) {
        /* One assignment, so the pick is never half old, half new (see the
         * thread contract in nv2a_pb_state.h). */
        struct nv2a_pb_present pick = {
            s_psurf[best].offset, s_psurf[best].w, s_psurf[best].h,
            s_psurf[best].pitch, s_psurf[best].format, 0, 0, 0, 0,
        };
        /* The display's lines and columns, not the clip's (see the top): a
         * title that clips every draw of its HD frame to the TV-safe area
         * still shows the whole 1280x720 mode, its border included. */
        if (disp_pitch && pick.pitch == disp_pitch && pick.w <= s_mode_w
                && pick.h <= s_mode_h) {
            pick.w = s_mode_w;
            pick.h = s_mode_h;
        }
        pick.draw_x1 = pick.w;
        pick.draw_y1 = pick.h;
        for (i = 0; i < s_drawn_n; i++)
            if (s_drawn[i].offset == pick.offset) {
                pick.draw_x0 = s_drawn[i].x0 < pick.w ? s_drawn[i].x0 : 0;
                pick.draw_y0 = s_drawn[i].y0 < pick.h ? s_drawn[i].y0 : 0;
                pick.draw_x1 = s_drawn[i].x1 < pick.w && s_drawn[i].x1 > pick.draw_x0
                             ? s_drawn[i].x1 : pick.w;
                pick.draw_y1 = s_drawn[i].y1 < pick.h && s_drawn[i].y1 > pick.draw_y0
                             ? s_drawn[i].y1 : pick.h;
                break;
            }
        s_present = pick;
    }
    s_drawn_n = 0;
    s_psurf_flip_seq = s_psurf_seq;
}

/* RECOMP_FB_DUMP at a flip: the surface that flip presents, at its own size
 * and pitch, as <prefix>NNN.bmp in the same sequence as dump_surface_bmp. */
static int s_bmp_seq;
static double s_dump_sync_ms, s_dump_write_ms;   /* the last write_present_bmp */
static int s_dump_queued;                         /* ... and whether it was queued */

static int write_present_bmp_as(const char *path, int async)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = s_present.w ? s_present.pitch / s_present.w : 0;
    const struct nv2a_pb_backend *be;
    const uint8_t *src;
    uint64_t t0 = xbox_HostNowNs(), t1;
    int ok;

    s_dump_sync_ms = s_dump_write_ms = 0;
    s_dump_queued = 0;
    if (!s_present.offset || (bpp != 2 && bpp != 4))
        return 0;
    xbox_FrametimeDumped();     /* this frame's frametime line: dump > 0 */
    if (!async)
        bmp_drain();
    /* The backend makes guest memory current first (sync_guest). */
    be = nv2a_pb_get_backend();
    if (be->sync_guest)
        be->sync_guest(s_present.offset, s_present.pitch, s_present.w, s_present.h);
    t1 = xbox_HostNowNs();
    s_dump_sync_ms = (double)(t1 - t0) / 1e6;
    src = mem + dma_resolve(s_present.offset);
    /* What the display shows: through the title's gamma ramp, if any. */
    s_bmp_ramp_on = xbox_GammaRamp(s_bmp_ramp, NULL);
    {
        /* And the video overlay over it, as the Vulkan presenter's pass
         * puts it (after the ramp, keyed on the ramp's colours). */
        struct xbox_pvideo_frame pvf;
        uint32_t *px;
        if (xbox_PvideoFrame(&pvf)
                && (px = (uint32_t *)malloc((size_t)s_present.w * s_present.h * 4u)) != NULL) {
            uint32_t x, y;
            for (y = 0; y < s_present.h; y++)
                for (x = 0; x < s_present.w; x++) {
                    uint32_t v = bpp == 4
                        ? ((const uint32_t *)(src + (size_t)y * s_present.pitch))[x]
                        : nv2a_px16_rgb(s_present.format,
                              ((const uint16_t *)(src + (size_t)y * s_present.pitch))[x]);
                    uint8_t b = (uint8_t)v, g = (uint8_t)(v >> 8), r = (uint8_t)(v >> 16);
                    if (s_bmp_ramp_on) {
                        b = s_bmp_ramp[512 + b];
                        g = s_bmp_ramp[256 + g];
                        r = s_bmp_ramp[r];
                    }
                    px[(size_t)y * s_present.w + x] = 0xFF000000u | (uint32_t)r << 16
                                                    | (uint32_t)g << 8 | b;
                }
            xbox_pvideo_compose(&pvf, px, s_present.w, s_present.w, s_present.h,
                                s_present.w, s_present.h);
            s_bmp_ramp_on = 0;
#if !defined(_WIN32)
            if (async && bmp_enqueue(path, (uint8_t *)px, s_present.w, s_present.h, 4, 0,
                                     NULL)) {
                s_dump_queued = 1;
                s_dump_write_ms = (double)(xbox_HostNowNs() - t1) / 1e6;
                return 1;
            }
#endif
            ok = write_bmp_at(path, (const uint8_t *)px, s_present.w * 4u, s_present.w,
                              s_present.h, 4, 0, 0, NULL);
            free(px);
            s_dump_write_ms = (double)(xbox_HostNowNs() - t1) / 1e6;
            return ok;
        }
    }
#if !defined(_WIN32)
    if (async) {
        /* The frame's rows as they are (w * bpp each), for the writer. */
        size_t rb = (size_t)s_present.w * bpp;
        uint8_t *cp = (uint8_t *)malloc(rb * s_present.h);
        if (cp) {
            uint32_t y;
            for (y = 0; y < s_present.h; y++)
                memcpy(cp + rb * y, src + (size_t)y * s_present.pitch, rb);
            if (bmp_enqueue(path, cp, s_present.w, s_present.h, bpp, s_present.format,
                            s_bmp_ramp_on ? s_bmp_ramp : NULL)) {
                s_bmp_ramp_on = 0;
                s_dump_queued = 1;
                s_dump_write_ms = (double)(xbox_HostNowNs() - t1) / 1e6;
                return 1;
            }
            free(cp);
        }
    }
#endif
    ok = write_bmp_at(path, src, s_present.pitch, s_present.w, s_present.h, bpp, 0,
                      s_present.format, s_bmp_ramp_on ? s_bmp_ramp : NULL);
    s_bmp_ramp_on = 0;
    s_dump_write_ms = (double)(xbox_HostNowNs() - t1) / 1e6;
    return ok;
}

static int write_present_bmp(const char *path)
{
    return write_present_bmp_as(path, 0);
}

/* The periodic dumps: queued (see bmp_enqueue). The line names what the
 * executor's thread spent: sync_guest, then the copy that was queued (or
 * the whole write where nothing is queued). */
static void dump_present_bmp(void)
{
    const char *prefix = recomp_env(RENV_FB_DUMP);
    uint32_t bpp = s_present.w ? s_present.pitch / s_present.w : 0;
    char path[512];
    int ok;

    /* Check the format before taking a number, so the numbering has no gaps. */
    if (!prefix || !s_present.offset || (bpp != 2 && bpp != 4))
        return;
    snprintf(path, sizeof path, "%s%03d.bmp", prefix, s_bmp_seq++);
    ok = write_present_bmp_as(path, 1);
    fprintf(stderr, "  [GPU] dump %s: frame at flip %u (sync %.1f ms, %s %.1f ms)\n", path,
            s_gpu.flips, s_dump_sync_ms, s_dump_queued ? "copy" : "write", s_dump_write_ms);
    if (ok && s_bmp_seq == 1)
        fprintf(stderr, "  [GPU] framebuffer dump: %s (%ux%u from 0x%08X)\n",
                path, s_present.w, s_present.h, s_present.offset);
}

/* RECOMP_FB_DUMP_AT=<flips>: the frame each listed flip presents, as
 * <prefix>flip_NNNNN.bmp named by the flip number (the number
 * RECOMP_FLIP_LOG prints), whatever else dumps in between. <flips> is a comma
 * list of numbers and ranges (a-b), up to 64 items. Flip N is the frame
 * RECOMP_D3D11_DUMP writes as present N, so a golden-frame script can ask for
 * dump k as flip 60k+1, or for a window around an event. The CPU path and
 * backends that write back (Metal) are dumped here, from guest memory, with
 * the RECOMP_FB_DUMP prefix; a backend that presents from its own surfaces
 * (D3D11) dumps the listed flips itself (nv2a_pb_dump_at_listed).
 *
 * RECOMP_FB_DUMP_AT=@<file>: the list is in that file and is read again
 * whenever the file changes, so a script driving the title can ask for
 * flips ahead of the one the flip log shows, e.g. 40 flips after the log
 * names an event's file: a golden frame anchored on an event, not on a flip
 * number that moves with menu timing. Numbers and ranges may be separated
 * by commas, spaces or newlines; append to the file rather than rewrite it
 * (a change is seen by its size or time). The file may not exist yet. */
#include <sys/stat.h>
static uint32_t s_dumping;      /* the listed flip being written, + 1 */
static int s_dump_at_n = -1;
static uint32_t s_dump_at_lo[64], s_dump_at_hi[64];
static const char *s_dump_at_file;
static long long s_dump_at_size = -1, s_dump_at_mtime = -1;

static void dump_at_parse_text(const char *e, int lenient)
{
    int n = 0;

    while (e && *e && n < 64) {
        char *end;
        unsigned long a, b;
        if (lenient)
            while (*e && (*e < '0' || *e > '9'))
                e++;
        if (!*e)
            break;
        a = strtoul(e, &end, 10);
        b = a;
        if (end == e)
            break;
        if (*end == '-') {
            e = end + 1;
            b = strtoul(e, &end, 10);
            if (end == e)
                break;
        }
        if (b >= a) {
            s_dump_at_lo[n] = (uint32_t)a;
            s_dump_at_hi[n] = (uint32_t)b;
            n++;
        }
        e = *end == ',' ? end + 1 : end;
        if (!lenient && *end != ',')
            break;
    }
    s_dump_at_n = n;
}

/* The @file form: read the file again if its size or time moved. */
static void dump_at_reload(void)
{
    struct stat st;
    static char buf[4096];
    FILE *f;
    size_t len;

    if (stat(s_dump_at_file, &st) != 0) {
        s_dump_at_n = 0;
        s_dump_at_size = s_dump_at_mtime = -1;
        return;
    }
    if ((long long)st.st_size == s_dump_at_size
            && (long long)st.st_mtime == s_dump_at_mtime)
        return;
    f = fopen(s_dump_at_file, "rb");
    if (!f)
        return;
    len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = 0;
    s_dump_at_size = (long long)st.st_size;
    s_dump_at_mtime = (long long)st.st_mtime;
    dump_at_parse_text(buf, 1);
    fprintf(stderr, "  [GPU] fb_dump_at: %d flip ranges from %s\n",
            s_dump_at_n, s_dump_at_file);
}

static void dump_at_parse(void)
{
    const char *e = recomp_env(RENV_FB_DUMP_AT);

    if (e && e[0] == '@' && e[1]) {
        s_dump_at_file = e + 1;
        s_dump_at_n = 0;
        dump_at_reload();
        return;
    }
    dump_at_parse_text(e, 0);
}

/* nv2a_pb_set_flip_hook (nv2a_pb_state.h). */
static void (*s_flip_hook)(uint32_t flip);
void nv2a_pb_set_flip_hook(void (*fn)(uint32_t flip)) { s_flip_hook = fn; }
int nv2a_pb_dump_frame(const char *path) { return write_present_bmp(path); }

/* nv2a_pb_capture_frame (nv2a_pb_state.h): a request another thread leaves
 * for the executor. 0 idle, 1 asked, 4 being written, 2 written, 3 no frame. */
static char s_capture_path[1300];
static volatile LONG s_capture_state;

static void capture_service(void)
{
    if (s_capture_state != 1 || InterlockedCompareExchange(&s_capture_state, 4, 1) != 1)
        return;
    InterlockedExchange(&s_capture_state, write_present_bmp(s_capture_path) ? 2 : 3);
}

int nv2a_pb_capture_frame(const char *path, unsigned timeout_ms)
{
    static volatile LONG busy;
    uint64_t until = xbox_HostNowNs() + (uint64_t)timeout_ms * 1000000u;
    LONG st;

    if (!path || strlen(path) >= sizeof s_capture_path
            || InterlockedCompareExchange(&busy, 1, 0) != 0)
        return 0;
    snprintf(s_capture_path, sizeof s_capture_path, "%s", path);
    xbox_HostPauseHoldFn(capture_service);
    InterlockedExchange(&s_capture_state, 1);
    while (s_capture_state == 1 && xbox_HostNowNs() < until)
        xbox_HostSleepNs(2000000u);
    /* Timed out: take the request back. If the executor has just claimed
     * it, the file is being written: that is a result, wait for it. */
    if (InterlockedCompareExchange(&s_capture_state, 0, 1) != 1) {
        until = xbox_HostNowNs() + 2000000000u;
        while (s_capture_state == 4 && xbox_HostNowNs() < until)
            xbox_HostSleepNs(2000000u);
    }
    st = InterlockedExchange(&s_capture_state, 0);
    InterlockedExchange(&busy, 0);
    return st == 2;
}

int nv2a_pb_dump_at_listed(uint32_t flip)
{
    static uint32_t last_flip = 0xFFFFFFFFu;
    int i;

    if (s_dump_at_n < 0)
        dump_at_parse();
    else if (s_dump_at_file && flip != last_flip)
        dump_at_reload();       /* once a flip, however many ask */
    last_flip = flip;
    for (i = 0; i < s_dump_at_n; i++)
        if (flip >= s_dump_at_lo[i] && flip <= s_dump_at_hi[i])
            return 1;
    return 0;
}

static void dump_at_flip(uint32_t flip)
{
    static int checked;
    static int here;    /* this path dumps (CPU, write-back backend) */
    const char *prefix = recomp_env(RENV_FB_DUMP);
    char path[512];

    if (!checked) {
        const struct nv2a_pb_backend *be = nv2a_pb_get_backend();
        checked = 1;
        if (s_dump_at_n < 0)
            dump_at_parse();
        here = be == nv2a_pb_cpu_backend() || be->writes_back;
        if (s_dump_at_n || s_dump_at_file) {
            fprintf(stderr, "  [GPU] fb_dump_at: %d flip ranges%s\n", s_dump_at_n,
                    here ? "" : ", dumped by the backend");
            if (here && !prefix)
                fprintf(stderr, "  [GPU] WARNING: fb_dump_at is set without"
                        " fb_dump; no flips will be dumped\n");
        }
    }
    if (!here || !prefix || !nv2a_pb_dump_at_listed(flip))
        return;
    snprintf(path, sizeof path, "%sflip_%05u.bmp", prefix, flip);
    s_dumping = flip + 1u;
    if (!write_present_bmp(path))
        fprintf(stderr, "  [GPU] flip %u: fb_dump_at dump failed\n", flip);
    else if (s_dump_at_file)    /* a driver waits for this line */
        fprintf(stderr, "  [GPU] fb_dump_at: dumped %s\n", path);
    s_dumping = 0;
}

/* RECOMP_DEBUG=fb_dump_host=1 (BO-385): while a listed flip is written, a
 * backend that writes a scaled target back hands its host pixels here
 * first, and they go out at their own size beside the guest-size dump, as
 * <prefix>host_flip_NNNNN.bmp: what render.scale draws, which the 640-wide
 * dump averages away. */
void nv2a_pb_dump_host_px(const uint8_t *px, uint32_t hw, uint32_t hh)
{
    static int on = -1;
    const char *prefix = recomp_env(RENV_FB_DUMP);
    char path[512];

    if (on < 0)
        on = recomp_env_on(RENV_FB_DUMP_HOST);
    if (!on || !s_dumping || !prefix || !px)
        return;
    snprintf(path, sizeof path, "%shost_flip_%05u.bmp", prefix, s_dumping - 1u);
    write_bmp_at(path, px, hw * 4u, hw, hh, 4, 0, 0, NULL);
}

/* Write the current surface out as a 24-bit BMP.
 *
 * A framebuffer window needs someone watching it. A file does not, which makes
 * this the only way to check what a title actually rendered on a machine you
 * are not sitting at -- and the only way to put a picture in a bug report.
 *
 * ponytail: bottom-up 24bpp BMP, no palette, no compression. That is the one
 * format every viewer reads and it is 30 lines; PNG would need a dependency.
 */
static void dump_surface_bmp(void)
{
    const char *prefix = recomp_env(RENV_FB_DUMP);
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = surface_bpp();
    char path[512];
    uint32_t w = s_gpu.clip_w, h = s_gpu.clip_h;
    uint32_t off = s_gpu.drawn_offset ? s_gpu.drawn_offset : s_gpu.color_offset;

    if (!prefix || !w || !h || (bpp != 2 && bpp != 4) || !s_gpu.color_offset)
        return;
    xbox_FrametimeDumped();
    bmp_drain();               /* files land in their order */
    {
        const struct nv2a_pb_backend *be = nv2a_pb_get_backend();
        if (be->sync_guest)
            be->sync_guest(off, s_gpu.pitch, s_gpu.clip_x + w, s_gpu.clip_y + h);
    }
    snprintf(path, sizeof path, "%s%03d.bmp", prefix, s_bmp_seq++);
    /* Every file named with its flip: a mid-frame surface dump takes a
     * number from the same sequence as the frame dumps, so "the Nth frame
     * dump" is not file N (tools/nvr_replay/cmpdirs.py reads these lines). */
    fprintf(stderr, "  [GPU] dump %s: surface at flip %u\n", path, s_gpu.flips);
    if (!write_bmp_at(path, mem + dma_resolve(off) + (size_t)s_gpu.clip_y * s_gpu.pitch
                                + (size_t)s_gpu.clip_x * bpp,
                      s_gpu.pitch, w, h, bpp, 0, s_gpu.format, NULL))
        return;
    if (s_bmp_seq == 1)
        fprintf(stderr, "  [GPU] framebuffer dump: %s (%ux%u from 0x%08X %ubpp)\n",
                path, w, h, s_gpu.color_offset, bpp);
}

/* Defined below, next to the rest of the rasteriser; the clear path uses it
 * for RECOMP_RASTER_TEST. */
static void raster_triangle(const float a[2], const float b[2],
                            const float c[2], uint32_t argb,
                            const float uv[3][2]);

/* Surfaces the CPU has written, as byte ranges with the sequence number of
 * the last write, so the RECOMP_PB_FAST texture cache can tell when a texture
 * it holds is a render target drawn since it was decoded (tc_bind). Its own
 * per-flip check cannot see that: the title draws the frame and then samples
 * it, both in one flip. */
#define SURF_WR_MAX 32
static struct { uint32_t lo, hi, seq; } s_surf_wr[SURF_WR_MAX];
static uint32_t s_surf_wr_seq;

static void surf_mark_range(uint32_t lo, uint32_t hi);
static void surf_mark_written(void)
{
    uint32_t lo = s_gpu.color_offset ? dma_resolve(s_gpu.color_offset) : 0;
    surf_mark_range(lo, lo + (s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch);
}

/* [lo, hi), resolved, written now. */
static void surf_mark_range(uint32_t lo, uint32_t hi)
{
    int i, victim = 0;

    if (!lo || hi <= lo)
        return;
    s_surf_wr_seq++;
    for (i = 0; i < SURF_WR_MAX; i++) {
        if (s_surf_wr[i].lo == lo) {
            if (hi > s_surf_wr[i].hi)
                s_surf_wr[i].hi = hi;
            s_surf_wr[i].seq = s_surf_wr_seq;
            return;
        }
        if (s_surf_wr[i].seq < s_surf_wr[victim].seq)
            victim = i;
    }
    /* A range pushed out is forgotten; its writes are older than any the
     * table still holds, and the per-flip refingerprint covers a new flip. */
    s_surf_wr[victim].lo = lo;
    s_surf_wr[victim].hi = hi;
    s_surf_wr[victim].seq = s_surf_wr_seq;
}

/* The latest write sequence number overlapping [lo, hi), 0 if none. */
static uint32_t surf_written_since(uint32_t lo, uint32_t hi)
{
    uint32_t best = 0;
    int i;
    for (i = 0; i < SURF_WR_MAX; i++)
        if (s_surf_wr[i].seq && s_surf_wr[i].lo < hi && lo < s_surf_wr[i].hi
                && s_surf_wr[i].seq > best)
            best = s_surf_wr[i].seq;
    return best;
}

/* A swizzled render target (SET_SURFACE_FORMAT type 2) keeps its pixels in
 * the same Morton order a swizzled texture does, at the log2 width and height
 * in the format's top half. This title renders two 256x256 A8R8G8B8 targets
 * that way and samples them back as swizzled textures (format 0x06), so
 * writing them in rows hands every later pass a scrambled image. Returns the
 * pixel's index from the start of the surface, or -1 if it is outside. */
static long surface_swizzle_index(int x, int y)
{
    static uint32_t key, mx, my;
    uint32_t w = 1u << ((s_gpu.format >> 16) & 0x1F);
    uint32_t h = 1u << ((s_gpu.format >> 24) & 0x1F);
    if ((uint32_t)x >= w || (uint32_t)y >= h)
        return -1;
    if (key != (s_gpu.format & 0xFFFF0000u)) {
        key = s_gpu.format & 0xFFFF0000u;
        xbox_swizzle_masks(w, h, &mx, &my);
    }
    return (long)(swizzle_deposit((uint32_t)x, mx) | swizzle_deposit((uint32_t)y, my));
}

static int surface_swizzled(void)
{
    return ((s_gpu.format >> 8) & 0xF) == 2;
}

static void clear_surface(uint32_t param)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = surface_bpp();
    uint32_t y, x, b[4], keep, val;

    if (!(param & NV097_CLEAR_COLOR_MASK))
        return;                            /* depth/stencil only */
    if (!s_gpu.color_offset || !s_gpu.pitch || !s_gpu.clip_h || bpp == 0)
        return;
    {
        uint32_t base = dma_resolve(s_gpu.color_offset);
        /* What the loops below can touch: whole rows to the clip's bottom,
         * the last as wide as the clip's right edge; a swizzled target its
         * whole power-of-two extent. */
        uint64_t rows = (uint64_t)s_gpu.clip_y + s_gpu.clip_h;
        uint64_t span = (rows ? rows - 1u : 0u) * s_gpu.pitch
                      + ((uint64_t)s_gpu.clip_x + s_gpu.clip_w) * bpp;
        if (span < rows * s_gpu.pitch)
            span = rows * s_gpu.pitch;
        if (surface_swizzled()) {
            uint64_t sw = (1ull << ((s_gpu.format >> 16) & 0x1F))
                        * (1ull << ((s_gpu.format >> 24) & 0x1F)) * bpp;
            if (sw > span)
                span = sw;
        }
        if (surface_write_refused(base, span, "clear"))
            return;
        s_gpu.color_base = base;
    }
    /* The clip, bounded by SET_CLEAR_RECT (nv2a_clear_box), as the GPU
     * backends clear: Burnout 3 clears 159x344 regions of its back buffer. */
    if (!nv2a_clear_box(&s_gpu, s_gpu.clip_x + s_gpu.clip_w, s_gpu.clip_y + s_gpu.clip_h, b))
        b[0] = b[1] = b[2] = b[3] = 0;   /* nothing to fill; still a clear */

    /* The value is in the surface's format already (a 16-bit surface takes
     * the low half as it is), and each of R/G/B/A clears only its own bits
     * (nv2a_clear_rgba, nv2a_clear_pixel_mask). */
    keep = ~nv2a_clear_pixel_mask(s_gpu.format, param);
    val = s_gpu.clear_color & ~keep;
    if (bpp == 2) {
        keep &= 0xFFFFu;
        val &= 0xFFFFu;
    }
    for (y = b[1]; y < b[3]; y++) {
        uint8_t *row = mem + s_gpu.color_base + (size_t)y * s_gpu.pitch;
        if (surface_swizzled()) {
            /* A clear of part of a swizzled target has to find each pixel;
             * a whole-surface clear lands the same either way. */
            uint8_t *base = mem + s_gpu.color_base;
            for (x = b[0]; x < b[2]; x++) {
                long i = surface_swizzle_index((int)x, (int)y);
                if (i < 0)
                    continue;
                if (bpp == 4)
                    ((uint32_t *)base)[i] = (((uint32_t *)base)[i] & keep) | val;
                else if (bpp == 2)
                    ((uint16_t *)base)[i] = (uint16_t)((((uint16_t *)base)[i] & keep) | val);
            }
            continue;
        }
        if (bpp == 4) {
            uint32_t *p = (uint32_t *)row;
            if (!keep)
                for (x = b[0]; x < b[2]; x++)
                    p[x] = val;
            else
                for (x = b[0]; x < b[2]; x++)
                    p[x] = (p[x] & keep) | val;
        } else if (bpp == 2) {
            uint16_t *p = (uint16_t *)row;
            for (x = b[0]; x < b[2]; x++)
                p[x] = (uint16_t)((p[x] & keep) | val);
        }
    }
    s_gpu.clears++;
    /* A colour clear is drawing too. drawn_offset is what a flip presents, and
     * only the triangle rasteriser used to set it, so a frame that was a clear
     * plus non-triangle work left it on the last surface a triangle touched.
     * Seen under Proton: every flip republished one surface while the
     * executor was clearing and drawing another, and the window was black. */
    s_gpu.drawn_offset = s_gpu.color_offset;
    surf_mark_written();
    /* Progress markers, interleaved with everything else in the log. The
     * summary says drawing stopped; only a marker next to the surrounding
     * activity says what the title was doing when it stopped. */
    if ((s_gpu.clears % 100) == 0)
        fprintf(stderr, "  [GPU] clear #%u\n", s_gpu.clears);
    /* Distinct clear colours actually used. "Cleared to black" and "the clear
     * never ran" look identical in the framebuffer, and only one of them is a
     * bug -- so record what was asked for, not just how often. */
    {
        static uint32_t seen[8];
        static int n;
        int i;
        for (i = 0; i < n; i++)
            if (seen[i] == s_gpu.clear_color) break;
        if (i == n && n < 8) {
            seen[n++] = s_gpu.clear_color;
            fprintf(stderr, "  [GPU] clear colour 0x%08X -> surface 0x%08X"
                            " (%ubpp)\n",
                    s_gpu.clear_color, s_gpu.color_offset, surface_bpp());
        }
    }

    /* Prove the pixel path end to end, independent of whether the title has
     * given us any geometry yet.
     *
     * "Nothing on screen" has three very different causes -- the surface
     * address or pitch is wrong, the rasteriser is broken, or the title's
     * vertex buffers are empty -- and they are indistinguishable from a black
     * window. RECOMP_RASTER_TEST draws one known triangle into the surface
     * just cleared, so a visible triangle rules out the first two and leaves
     * only the third. On Wreckless it is the third: attribute 0 decodes
     * correctly (float, size 2, stride 16) and the buffer it points at stays
     * zero.
     *
     * ponytail: bring-up aid, not a feature. It costs one branch per clear. */
    if (recomp_env(RENV_RASTER_TEST)) {
        static int announced;
        /* Every clear, not once: the title clears each frame and double-buffers,
         * so a triangle drawn a single time is erased before anyone sees it. */
        if (s_gpu.clip_w && s_gpu.clip_h) {
            float a[2], b[2], c[2];
            a[0] = s_gpu.clip_w * 0.5f; a[1] = s_gpu.clip_h * 0.15f;
            b[0] = s_gpu.clip_w * 0.85f; b[1] = s_gpu.clip_h * 0.85f;
            c[0] = s_gpu.clip_w * 0.15f; c[1] = s_gpu.clip_h * 0.85f;
            raster_triangle(a, b, c, 0xFFFF00FFu, NULL);  /* magenta: never a clear colour */
            if (announced++ == 0)
            fprintf(stderr, "  [GPU] raster self-test: triangle (%.0f,%.0f)"
                            " (%.0f,%.0f) (%.0f,%.0f) into 0x%08X %ubpp\n",
                    a[0], a[1], b[0], b[1], c[0], c[1],
                    s_gpu.color_offset, surface_bpp());
        }
    }

    /* Show the surface actually being drawn into. A title that double-buffers
     * renders into the back buffer, so following AvSetDisplayMode's address
     * would show the one nothing is writing. */
    /* The window has to read where the pixels actually are, which is the
     * resolved address rather than the DMA-object offset. */
    /* Only until the title flips. Following the draw surface on every scan
     * shows the buffer being written right now, half a frame at a time; past
     * the first flip the window is repointed at the finished one instead. */
    if (s_gpu.flips == 0)
        xbox_FramebufferWindowSet(dma_resolve(s_gpu.color_offset), s_gpu.pitch);

    /* And open the window, rather than waiting for AvSetDisplayMode to do it.
     *
     * That was the only caller, so a title which draws before setting a display
     * mode -- or never sets one at all -- got no window however much it
     * rendered. The Xbox Dashboard clears a 1280x960 surface at 0x00088000 on
     * its first frame and had not called AvSetDisplayMode by then, so
     * RECOMP_FB_WINDOW=1 was set, the executor knew the address and the pitch,
     * and nothing appeared.
     *
     * Here is the better trigger anyway: this runs when a surface address is
     * known to be real, because a clear just used it. Idempotent and gated on
     * RECOMP_FB_WINDOW, so the cost is one interlocked compare per clear. */
    xbox_FramebufferWindowStart();
}


/* ── Rasteriser ──────────────────────────────────────────────────────────
 *
 * Fills triangles straight into the guest framebuffer, the same memory
 * clear_surface() writes and the framebuffer window already shows. That is the
 * whole reason it is done on the CPU rather than through D3D: nothing new has
 * to be plumbed for the result to be visible.
 *
 * ponytail: flat-shaded, no depth buffer, no texturing, no perspective
 * correction, and only batches whose attribute 0 is already in screen space.
 * A title running a vertex program hands over object-space positions that mean
 * nothing without executing the program, so those batches are counted and
 * skipped rather than drawn somewhere wrong. Upgrade path is the D3D11
 * translator in src/nv2a/nv2a_pgraph_d3d11.c once vertex programs are
 * translated; this exists to get the first geometry on screen for every title,
 * which in practice is UI, HUD and 2D overlays -- all pre-transformed.
 */

/* One texel, in the title's own format.
 *
 * The codes are the NV097 colour field, which is the Xbox D3DFMT_ enum --
 * src/d3d/d3d8_xbox.h is the table, and it is the table to check against
 * rather than recollection: 0x1E is LIN_X8R8G8B8 and not, as this first read
 * it, a byte-reversed BGRA. Getting that one wrong turned an opaque black
 * render target into a screen of pure blue, which is the kind of wrong that
 * looks like content.
 *
 * Only the linear (LIN_) formats are read. A swizzled texture stores its
 * texels in Morton order rather than in rows, so reading one as if it had a
 * pitch does not give a slightly wrong colour, it gives a different image --
 * and inventing that image is exactly what this is not for. An unsupported
 * format samples nothing and the caller keeps the vertex colour, which is
 * visibly wrong rather than quietly wrong.
 *
 * Filtering is the stage sampler's (stage_sample_2d): nearest, or bilinear
 * when SET_TEXTURE_FILTER asks for TENT, on the mip level(s) the pixel's LOD
 * picks when MIN mipmaps (stage_sample_mip).
 */
/* Off the edge of the texture, the way the title asked for.
 *
 * Refusing to sample instead is not neutral: it hands the caller back the
 * vertex colour, so a pass whose coordinates reach the last texel by half a
 * texel gets a bright line down the edge of the screen. The dashboard's
 * resolve does exactly that -- its last column and last row, 1119 pixels of
 * white on a black frame, from a rounding step at the boundary.
 */
static uint32_t wrap_coord(uint32_t c, uint32_t size, uint32_t mode)
{
    if (!size)
        return 0;
    if (mode == 1)                         /* wrap */
        return c % size;
    return c >= size ? size - 1 : c;       /* clamp, and everything else */
}

static uint64_t s_tex_fail[256];        /* texels refused, by format code */

/* s_tex_fail[k]++, returning the old count: raster threads sample too. */
static uint64_t tex_fail_count(uint64_t *c)
{
#if defined(_WIN32)
    return (uint64_t)InterlockedIncrement64((volatile LONG64 *)c) - 1u;
#else
    return __atomic_fetch_add(c, 1, __ATOMIC_RELAXED);
#endif
}

static int sample_tex(const Texture *t, uint32_t u, uint32_t v, uint32_t *argb)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint8_t *p;
    uint32_t fmt;

    if (!t->valid)
        return 0;
    u = wrap_coord(u, t->width,  t->addr_u);
    v = wrap_coord(v, t->height, t->addr_v);

    fmt = t->color;
    if (d3d8_format_dxt_block_bytes(fmt))
        return d3d8_dxt_decode_texel(mem + t->offset, fmt, u, v,
                                     t->width, argb);
    if (d3d8_format_is_swizzled(fmt)) {
        /* Morton order: a texel's index is interleaved from x and y instead of
         * v*pitch + u, so index from the base of the image. The switch below
         * casts to each format's own width, which makes that index a texel
         * index for every one of them. */
        fmt = nv2a_tex_linear_twin(fmt);
        p = mem + t->offset;
        u = swizzle_offset(u, v, t->width, t->height);
    } else {
        p = mem + t->offset + (size_t)v * t->pitch;
    }

    if (fmt == NV2A_TEX_P8)
        return nv2a_tex_decode_texel(fmt, p, u,
                                     t->palette ? (const uint32_t *)(mem + t->palette)
                                                : NULL,
                                     t->pal_len, argb);
    if (nv2a_tex_decode_texel(fmt, p, u, NULL, 0, argb))
        return 1;
    /* Magenta, so an undecoded format shows up as itself rather than as the
     * vertex colour (which made P8 and G8B8 surfaces look like
     * plain white boxes). Logged once per format. */
    if (!tex_fail_count(&s_tex_fail[t->color & 0xFF]))
        fprintf(stderr, "  [GPU] texture format 0x%02X has no decoder;"
                        " sampling magenta\n", t->color);
    *argb = NV2A_TEX_MAGENTA;
    return 1;
}

/* Texel (u, v, w), already wrapped, of a swizzled volume `depth` slices deep:
 * Morton order over all three axes from the image base, as the GPU paths
 * upload it (d3d8_swizzle.h xbox_swizzle_offset_3d). A DXT or linear volume reads its
 * first slice as 2D, as before [guess: no golden draws one]. */
static int sample_tex_3d(const Texture *t, uint32_t u, uint32_t v, uint32_t w,
                         uint32_t depth, uint32_t *argb)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    const uint8_t *p;
    uint32_t fmt;

    if (!t->valid)
        return 0;

    fmt = t->color;
    if (d3d8_format_dxt_block_bytes(fmt) || !d3d8_format_is_swizzled(fmt))
        return sample_tex(t, u, v, argb);
    fmt = nv2a_tex_linear_twin(fmt);
    p = mem + t->offset;
    u = xbox_swizzle_offset_3d(u, v, w, t->width, t->height, depth);

    if (fmt == NV2A_TEX_P8)
        return nv2a_tex_decode_texel(fmt, p, u,
                                     t->palette ? (const uint32_t *)(mem + t->palette)
                                                : NULL,
                                     t->pal_len, argb);
    if (nv2a_tex_decode_texel(fmt, p, u, NULL, 0, argb))
        return 1;
    if (!tex_fail_count(&s_tex_fail[t->color & 0xFF]))
        fprintf(stderr, "  [GPU] texture format 0x%02X has no decoder;"
                        " sampling magenta\n", t->color);
    *argb = NV2A_TEX_MAGENTA;
    return 1;
}

static int sample_texture(uint32_t u, uint32_t v, uint32_t *argb)
{
    return sample_tex(&s_gpu.tex, u, v, argb);
}

/* Write a bound texture out as a BMP, through the sampler rather than around it.
 *
 * "Which texture is this" is not answerable from an address and a format, and
 * it is the question behind most of the ones that matter -- is that a font
 * page or an icon atlas, did the swizzle decode, is the alpha inverted. Going
 * through sample_texture means the file shows exactly what the rasteriser
 * sees, so a decode bug appears here rather than only as a wrong-looking
 * triangle.
 *
 * ponytail: RGB only, alpha dropped. A glyph page is alpha and would come out
 * black, so alpha is composited onto mid-grey to stay legible; that is a
 * viewing choice, not a decode. One file per distinct texture, first use only.
 */
static void dump_texture_bmp(uint32_t seq)
{
    const char *prefix = recomp_env(RENV_TEX_DUMP);
    uint32_t w = s_gpu.tex.width, h = s_gpu.tex.height, x, y;
    uint32_t row_bytes, pad, filesz;
    uint8_t hdr[54];
    char path[512];
    FILE *f;

    if (!prefix || !w || !h || w > 4096 || h > 4096)
        return;
    row_bytes = w * 3;
    pad = (4 - (row_bytes & 3)) & 3;
    filesz = 54 + (row_bytes + pad) * h;

    snprintf(path, sizeof path, "%s%02u_%08X_fmt%02X.bmp",
             prefix, seq, s_gpu.tex.offset, s_gpu.tex.color);
    f = fopen(path, "wb");
    if (!f)
        return;
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    memcpy(hdr + 2, &filesz, 4);
    hdr[10] = 54; hdr[14] = 40;
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, sizeof hdr, f);

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            uint32_t argb = 0, a;
            uint8_t px[3];
            if (!sample_texture(x, h - 1 - y, &argb))
                argb = 0;
            a = (argb >> 24) & 0xFFu;
            /* over mid-grey, so an alpha-only page is visible either way */
            px[0] = (uint8_t)(((argb & 0xFFu) * a + 128u * (255u - a)) / 255u);
            px[1] = (uint8_t)((((argb >> 8) & 0xFFu) * a + 128u * (255u - a)) / 255u);
            px[2] = (uint8_t)((((argb >> 16) & 0xFFu) * a + 128u * (255u - a)) / 255u);
            fwrite(px, 1, 3, f);
        }
        if (pad) {
            static const uint8_t zero[3] = {0, 0, 0};
            fwrite(zero, 1, pad, f);
        }
    }
    fclose(f);
    fprintf(stderr, "  [TEXDUMP] %s (%ux%u fmt 0x%02X)\n",
            path, w, h, s_gpu.tex.color);
    fflush(stderr);
}

/* The surface, resolved once per batch.
 *
 * dma_resolve consults the contiguous arena's high-water mark and
 * surface_hits_image walks the image range; both were being done per pixel
 * -- dma_resolve twice -- which cost more than the rasterisation they
 * guarded. Neither answer can change inside a batch, because the colour
 * offset arrives as a method and a method cannot arrive mid-triangle.
 *
 * This is not a micro-optimisation for its own sake: the loader's video
 * paces on frames actually presented, so the rasteriser's throughput is the
 * playback rate. */
static uint8_t *s_surface;          /* host address of surface row 0 */

static int surface_begin_batch(const uint8_t *mem)
{
    uint32_t base = dma_resolve(s_gpu.color_offset);

    if (surface_hits_image(base, (s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch))
        return 0;
    s_surface = (uint8_t *)mem + base;
    return 1;
}

/* A GL blend factor the CPU blender computes as GL does. SRC_ALPHA_SATURATE
 * included (upstream 0e9cff9): nv2a_blend_factor_u8 gives min(As, 1 - Ad)
 * for the colour channels and 1 for alpha; excluded, the pair was written
 * opaque. */
static int blend_known(uint32_t f)
{
    return nv2a_blend_from_gl(f) != NV2A_BF_UNKNOWN;
}

/* A GL blend factor for the channel at bit `sh` of an ARGB word, 0..255. */
static uint32_t blend_factor(uint32_t f, uint32_t src, uint32_t dst, uint32_t sh)
{
    return nv2a_blend_factor_u8(nv2a_blend_from_gl(nv2a_blend_gl_for_surface(f, s_gpu.format)),
                                src, dst, s_gpu.blend_color, sh);
}

/* SET_BLEND_EQUATION folded to what the blender does: 0 ADD (also the
 * reset value 0), 1 SUBTRACT (src - dst), 2 REVERSE_SUBTRACT (dst - src),
 * 3 MIN, 4 MAX, 5 ADD_SIGNED (0xF006: dst + the source byte as two's
 * complement), 6 REVERSE_SUBTRACT_SIGNED (0xF005: dst - it), both saturated
 * to 0..255 per channel. MIN, MAX and the signed two ignore the factors
 * (nxdk_pgraph_tests Blend_tests SignedAdd / SignedReverseSubtract
 * [verified: the golden prints 0xFFC08040 + 0x01, 0xFF, 0x7F, 0x80 as
 * 0xFFC18141, 0xFEBF7F3F, 0xFFFFFFBF, 0x7F400000 with ONE/ONE], and the
 * #spot_*_SADD cells: "the blend factors have no effect"; Xermu a35f315a
 * [idea]). The signed ones were plain ADD and REVERSE_SUBTRACT with the
 * factors before (L366). */
static int blend_eq(void)
{
    switch (s_gpu.blend_equation) {
    case 0x800A: return 1;
    case 0x800B: return 2;
    case 0x8007: return 3;
    case 0x8008: return 4;
    case 0xF006: return 5;
    case 0xF005: return 6;
    default:     return 0;
    }
}

static void put_pixel(uint8_t *mem, uint32_t bpp, int x, int y, uint32_t argb)
{
    uint8_t *row;

    (void)mem;
    if (x < (int)s_gpu.clip_x || x >= (int)(s_gpu.clip_x + s_gpu.clip_w))
        return;
    if (y < (int)s_gpu.clip_y || y >= (int)(s_gpu.clip_y + s_gpu.clip_h))
        return;
    if (surface_swizzled()) {
        long i = surface_swizzle_index(x, y);
        if (i < 0)
            return;
        row = s_surface;
        x = (int)i;
    } else {
        row = s_surface + (size_t)y * s_gpu.pitch;
    }
    if (t_cnt) {
        RasterCount *cn = t_cnt;
        cn->zpass += (uint32_t)s_zpass_enable;
        if (s_gpu.color_keep == 0xFFFFFFFFu)
            return;
        cn->pixels++;
        if ((argb & 0x00FFFFFFu) > (cn->pixel_max & 0x00FFFFFFu)) {
            cn->pixel_max = argb;
            cn->max_y = y;
        }
    } else {
        s_zpass_count += (uint32_t)s_zpass_enable;   /* passed every test */
        if (s_gpu.color_keep == 0xFFFFFFFFu)
            return;                        /* SET_COLOR_MASK: no channel written */
        s_gpu.pixels++;
        if ((argb & 0x00FFFFFFu) > (s_gpu.pixel_max & 0x00FFFFFFu))
            s_gpu.pixel_max = argb;
    }

    /* src*srcAlpha + dst*(1-srcAlpha) first, on its own path, because it was
     * the only pair here for a long time and the intro was checked against
     * exactly this arithmetic. The other GL factor pairs follow it.
     *
     * Fully opaque is left alone deliberately. It is the same arithmetic,
     * but skipping it keeps the full-screen quads -- which are drawn with
     * blending enabled and alpha 255 -- on exactly the path they were on
     * before, so this cannot change what they produce. */
    if (s_gpu.logic_op_enable) {
        /* SET_LOGIC_OP replaces blending (the BlendPrecedence golden: XOR
         * with blending ONE, ONE on gives the XOR alone). A 16-bit target's
         * channels are the stored bits shifted up, and a bitwise op
         * commutes with dropping the low bits, so it is the same op. */
        uint32_t dst = 0;
        if (bpp == 4) {
            dst = nv2a_px32_load(s_gpu.format, ((const uint32_t *)row)[x]);
        } else if (bpp == 2) {
            dst = 0xFF000000u | nv2a_px16_rgb(s_gpu.format, ((const uint16_t *)row)[x]);
        }
        argb = nv2a_logic_op(s_gpu.logic_op, argb, dst);
    } else if (s_gpu.blend_enable && blend_eq() == 0
        && s_gpu.blend_sfactor == NV_BLEND_SRC_ALPHA
        && s_gpu.blend_dfactor == NV_BLEND_ONE_MINUS_SRC_ALPHA
        && (argb >> 24) != 0xFF) {
        uint32_t sa = argb >> 24;
        uint32_t dst = 0;
        if (sa == 0)
            return;                        /* nothing of the source survives */
        if (bpp == 4) {
            dst = nv2a_px32_load(s_gpu.format, ((const uint32_t *)row)[x]);
        } else if (bpp == 2) {
            dst = nv2a_px16_rgb(s_gpu.format, ((const uint16_t *)row)[x]);
        }
        {
            uint32_t r = (((argb >> 16) & 0xFF) * sa
                        + ((dst >> 16) & 0xFF) * (255u - sa) + 127u) / 255u;
            uint32_t g = (((argb >>  8) & 0xFF) * sa
                        + ((dst >>  8) & 0xFF) * (255u - sa) + 127u) / 255u;
            uint32_t b = (((argb      ) & 0xFF) * sa
                        + ((dst      ) & 0xFF) * (255u - sa) + 127u) / 255u;
            /* Alpha blends with the same factors, as GL and the GPU backends
             * do: As*As + Ad*(1-As). It used to be written 0xFF, and a later
             * pass reading DST_ALPHA (the shadow volumes) saw the wrong
             * value (upstream 0e9cff9). A 16-bit target has no destination
             * alpha and reads it as 1. */
            uint32_t da = bpp == 4 ? dst >> 24 : 255u;
            uint32_t a = (sa * sa + da * (255u - sa) + 127u) / 255u;
            argb = (a << 24) | (r << 16) | (g << 8) | b;
        }
    } else if (s_gpu.blend_enable
               && (blend_eq() >= 3                         /* MIN/MAX/signed: no factors */
                   || ((blend_eq() != 0
                        || !(s_gpu.blend_sfactor == NV_BLEND_SRC_ALPHA
                             && s_gpu.blend_dfactor == NV_BLEND_ONE_MINUS_SRC_ALPHA))
                       && blend_known(s_gpu.blend_sfactor)
                       && blend_known(s_gpu.blend_dfactor)))) {
        /* Every other GL factor pair, and any pair with an equation other
         * than ADD. Additive glows (SRC_ALPHA, ONE) are what the title's
         * loading screen uses, and an opaque write turns each one into a
         * black square. The character shadows reverse-subtract front faces
         * of their shadow volumes from destination alpha. */
        uint32_t dst = 0, out = 0, sh;
        int eq = blend_eq();
        if (bpp == 4) {
            dst = nv2a_px32_load(s_gpu.format, ((const uint32_t *)row)[x]);
        } else if (bpp == 2) {
            dst = 0xFF000000u | nv2a_px16_rgb(s_gpu.format, ((const uint16_t *)row)[x]);
        }
        for (sh = 0; sh <= 24; sh += 8) {
            uint32_t sc = (argb >> sh) & 0xFF, dc = (dst >> sh) & 0xFF;
            uint32_t v;
            if (eq == 3) {
                v = sc < dc ? sc : dc;
            } else if (eq == 4) {
                v = sc > dc ? sc : dc;
            } else if (eq >= 5) {
                int sv = (int)dc + (eq == 5 ? 1 : -1) * (int)(int8_t)sc;
                v = sv < 0 ? 0u : (uint32_t)sv;
            } else {
                uint32_t fs = blend_factor(s_gpu.blend_sfactor, argb, dst, sh);
                uint32_t fd = blend_factor(s_gpu.blend_dfactor, argb, dst, sh);
                uint32_t s_ = (sc * fs + 127u) / 255u, d_ = (dc * fd + 127u) / 255u;
                if (eq == 1)      v = s_ > d_ ? s_ - d_ : 0;
                else if (eq == 2) v = d_ > s_ ? d_ - s_ : 0;
                else              v = (sc * fs + dc * fd + 127u) / 255u;
            }
            out |= (v > 255u ? 255u : v) << sh;
        }
        argb = out;
    }

    if (bpp == 4) {
        uint32_t keep = s_gpu.color_keep;
        argb = nv2a_px32_store(s_gpu.format, argb);   /* the X formats' alpha byte */
        if (keep)
            argb = (argb & ~keep) | (((const uint32_t *)row)[x] & keep);
        ((uint32_t *)row)[x] = argb;
    } else if (bpp == 2) {
        /* In the surface's own layout (nv2a_px16_pack, as the GPU backends
         * write back): X1R5G5B5 was packed as R5G6B5 here before. */
        uint16_t v = nv2a_px16_pack(s_gpu.format, argb);
        uint32_t keep = s_gpu.color_keep;
        if (keep & 0x00FFFFFFu) {
            /* The kept channels' bits; X1R5G5B5's X bit is written. */
            uint16_t k = nv2a_px16_pack(s_gpu.format, keep & 0x00FFFFFFu);
            if ((s_gpu.format & 0xFu) == 0x1 || (s_gpu.format & 0xFu) == 0x2)
                k &= 0x7FFFu;
            v = (uint16_t)((v & ~k) | (((const uint16_t *)row)[x] & k));
        }
        ((uint16_t *)row)[x] = v;
    }
}

/* The fixed-function screen-space triangle (raster_tri_ff, defined with
 * the stencil helpers it uses): one colour. */
static void raster_tri_ff(const float a1[2], const float b1[2], const float c1[2],
                          const float (*vcol)[4], uint32_t argb, const float uv[3][2]);

static void raster_triangle(const float a1[2], const float b1[2],
                            const float c1[2], uint32_t argb,
                            const float uv[3][2])
{
    raster_tri_ff(a1, b1, c1, NULL, argb, uv);
}

/* Attribute 3 is diffuse colour in every NV2A layout that sets one. Absent it,
 * white -- a visible wrong colour beats an invisible correct one during
 * bring-up. */
/* Which attribute carries the colour.
 *
 * Slot 3 is diffuse by convention and titles that follow it are read straight
 * from there. Half-Life 2 does not: its vertex is position, colour, texcoord
 * at stride 24, and the colour arrives in slot 5. So fall back to the format
 * rather than the slot number -- D3DCOLOR is the one attribute type that is
 * only ever a colour, which makes it a stronger signal than the convention. */
static const VertexAttr *color_attr(void)
{
    uint32_t a;

    if (s_gpu.attr[3].offset && s_gpu.attr[3].stride)
        return &s_gpu.attr[3];
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].type == 0 && s_gpu.attr[a].size == 4
                && s_gpu.attr[a].offset && s_gpu.attr[a].stride)
            return &s_gpu.attr[a];
    return &s_gpu.attr[3];
}

/* Attribute 9 is texture coordinate 0 in the NV2A vertex layout, the same way
 * 0 is position and 3 is diffuse -- for a title that follows the convention.
 *
 * Half-Life 2 does not, in either place. Its menu and HUD vertex is position,
 * colour, texcoord at stride 24, with the colour in slot 5 and the texcoords
 * in slot 7, so reading slot 9 found nothing and every batch drew untextured.
 * That is invisible rather than wrong-looking: the menu paints a full-screen
 * quad and then draws its text over it, and with no sampling both come out
 * white, so the screen is blank white and nothing suggests the text was ever
 * drawn.
 *
 * Falling back to the format works because the three attributes of such a
 * vertex are distinguishable: position is float3, colour is D3DCOLOR, and a
 * float2 is a texture coordinate and nothing else.
 *
 * ponytail: takes the first float2 it finds, so a title with two texcoord sets
 * gets stage 0's -- which is what this single-texture rasteriser samples
 * anyway. Multi-texture wants the D3D11 translator, not another heuristic. */
static const VertexAttr *texcoord_attr(void)
{
    uint32_t a;

    if (s_gpu.attr[9].offset && s_gpu.attr[9].stride)
        return &s_gpu.attr[9];
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].type == 2 && s_gpu.attr[a].size == 2
                && s_gpu.attr[a].offset && s_gpu.attr[a].stride)
            return &s_gpu.attr[a];
    return &s_gpu.attr[9];
}

/* Texel coordinates, whichever convention the title used.
 *
 * The two are not interchangeable and the format decides which is in force: a
 * swizzled texture is addressed in [0,1], a linear one in texels. Both are
 * scaled to texels here so that everything downstream -- the barycentric
 * interpolation and the sampler -- works in one unit.
 *
 * This mattered the moment swizzled formats became samplable. Normalised
 * coordinates truncated to a texel index land on texel 0 for any coordinate
 * below 1.0, so a whole quad sampled a single texel and came out flat: the
 * background painted one near-black colour, which looks like a texture that
 * decoded wrong rather than one that was never indexed. */
static int fetch_texcoord(uint32_t index, float out[2])
{
    float t[4];

    if (!fetch_attr(texcoord_attr(), index, t))
        return 0;
    out[0] = t[0];
    out[1] = t[1];
    if (nv2a_tex_size_from_format(s_gpu.tex.color)) {
        out[0] *= (float)s_gpu.tex.width;
        out[1] *= (float)s_gpu.tex.height;
    }
    return 1;
}

/* A colour component in [0, 1] as a byte. Clamped first: a float colour
 * outside [0, 1] (or a NaN) converted straight to unsigned is undefined, and
 * on x86 a 2.0 came out as 510 and spilled into the next channel (fuzz_pb:
 * -1.0 is "-255 outside the range of unsigned int"). */
static uint32_t unit_byte(float v)
{
    if (!(v > 0.0f))
        return 0;
    if (v >= 1.0f)
        return 255;
    return (uint32_t)(v * 255.0f);
}

static uint32_t vertex_color(uint32_t index)
{
    float c[4];

    if (!fetch_attr(color_attr(), index, c))
        return 0xFFFFFFFFu;
    return (unit_byte(c[3]) << 24)
         | (unit_byte(c[0]) << 16)
         | (unit_byte(c[1]) <<  8)
         |  unit_byte(c[2]);
}

/* An untransformed batch drawn as if it were screen space smears a few pixels
 * into the corner, so the batch has to be classified before it is rasterised.
 *
 * This used to demand that every vertex land inside the surface, which is a
 * different question and the wrong one: geometry that extends past the
 * viewport is ordinary, and clipping it is raster_triangle's job (it clamps
 * its span to the clip rect). The dashboard is exactly the case that exposed
 * it -- a full-screen pass drawn as one oversized triangle, vertices at
 * (-0.5,-0.5), (2*w,-0.5), (-0.5,2*h), all correct and all rejected.
 *
 * What actually separates the two is scale. Object-space positions are model
 * units, a handful either side of the origin; screen-space ones are measured
 * in pixels of a surface hundreds of pixels wide. So: the batch has to be able
 * to touch the surface at all, and it has to be bigger than object space.
 *
 * ponytail: a genuinely tiny screen-space sprite reads as object space and is
 * skipped. It is counted as skipped rather than silently dropped, and the
 * unambiguous answer needs the vertex-program state, which is not tracked yet.
 */
#define OBJECT_SPACE_SPAN 8.0f

static int batch_is_screen_space(void)
{
    float p[4], lo_x, hi_x, lo_y, hi_y;
    uint32_t i;

    if (!s_gpu.clip_w || !s_gpu.clip_h || !s_gpu.idx_count)
        return 0;
    if (!fetch_attr(&s_gpu.attr[0], s_gpu.idx[0], p))
        return 0;
    lo_x = hi_x = p[0];
    lo_y = hi_y = p[1];
    for (i = 1; i < s_gpu.idx_count; i++) {
        if (!fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], p))
            return 0;
        if (p[0] < lo_x) lo_x = p[0];
        if (p[0] > hi_x) hi_x = p[0];
        if (p[1] < lo_y) lo_y = p[1];
        if (p[1] > hi_y) hi_y = p[1];
    }

    /* Entirely off the surface: nothing to draw under either reading. */
    if (hi_x < (float)s_gpu.clip_x
     || lo_x > (float)(s_gpu.clip_x + s_gpu.clip_w)
     || hi_y < (float)s_gpu.clip_y
     || lo_y > (float)(s_gpu.clip_y + s_gpu.clip_h))
        return 0;

    /* Small enough to be model units rather than pixels. */
    if (hi_x - lo_x < OBJECT_SPACE_SPAN && hi_y - lo_y < OBJECT_SPACE_SPAN)
        return 0;

    return 1;
}

/* NV_PRIM_*: nv2a_pb_state.h. */

/* How many post-draw captures to keep: enough to see whether the geometry
 * is stable from frame to frame, few enough not to fill a directory. */
#define FB_DUMP_AFTER_DRAW 8
static int s_drawn_dumps;

static void dump_surface_bmp(void);

/* One triangle by vertex index: gather position and, if the batch has one,
 * texture coordinate 0. A vertex whose position cannot be read is not drawn;
 * a batch whose texcoords cannot be read is drawn untextured rather than not
 * at all, so a missing coordinate stream costs the colour and not the shape.
 */
static void raster_indexed(uint32_t i0, uint32_t i1, uint32_t i2, uint32_t argb)
{
    float p[3][4], uv[3][2], col[3][4];
    const uint32_t vi[3] = { i0, i1, i2 };
    int textured, k;

    if (!fetch_attr(&s_gpu.attr[0], i0, p[0])
     || !fetch_attr(&s_gpu.attr[0], i1, p[1])
     || !fetch_attr(&s_gpu.attr[0], i2, p[2]))
        return;
    for (k = 0; k < 3; k++) {             /* 1/16 pixel (nv2a_snap16) */
        p[k][0] = nv2a_snap16(p[k][0]);
        p[k][1] = nv2a_snap16(p[k][1]);
    }

    textured = fetch_texcoord(i0, uv[0])
            && fetch_texcoord(i1, uv[1])
            && fetch_texcoord(i2, uv[2]);

    /* Each vertex's colour, for a smooth-shaded batch (raster_tri_ff); a
     * colour that cannot be read is white, as vertex_color has it. argb is
     * the flat colour, the provoking vertex's as the caller picked it. */
    for (k = 0; k < 3; k++)
        if (!fetch_attr(color_attr(), vi[k], col[k]))
            col[k][0] = col[k][1] = col[k][2] = col[k][3] = 1.0f;

    raster_tri_ff(p[0], p[1], p[2], (const float (*)[4])col, argb,
                  textured ? (const float (*)[2])uv : NULL);
}

/* ── Vertex programs ─────────────────────────────────────────────────────
 *
 * The title-stage geometry is drawn through NV2A vertex programs: attribute 0
 * is object space and only the program knows where it lands. So the executor
 * keeps the transform unit's state -- 136 program slots, 192 constants, the
 * execution mode and the inline attribute values -- and runs the program per
 * vertex on the CPU (nv2a_vsh_cpu.c). XDK D3D appends a viewport epilogue to
 * every program, so oPos arrives already in surface pixels with the clip-space
 * w beside it, which is everything the rasteriser needs.
 *
 * A batch takes this path when SET_TRANSFORM_EXECUTION_MODE says PROGRAM.
 * Fixed-function mode keeps the screen-space path; for immediate-mode and
 * INLINE_ARRAY batches ff_transform first puts the positions through the
 * composite matrix (Burnout 3's particles and glow sprites), and the report
 * counts the fixed-function batches it leaves alone.
 *
 * RECOMP_PB_VSH=0 turns the path off, which is the A/B switch for comparing
 * dumps against the old executor.
 *
 * Texture stages 0..3 and the register combiners are evaluated per pixel (see
 * rc_eval); RECOMP_PB_RC=0 falls back to stage 0 modulated by oD0.
 *
 * Triangles that reach behind the eye (w <= 0) or far off the surface are
 * clipped in homogeneous space before the divide (clip_tri, next to
 * raster_batch_vsh_one). Depth is a private float buffer per zeta surface,
 * written back to the title's zeta memory when something reads it there
 * (zeta_write_back).
 */
#define NV097_SET_TRANSFORM_PROGRAM_M        0x0B00   /* +0..0x7C */
#define NV097_SET_TRANSFORM_CONSTANT_M       0x0B80   /* +0..0x7C */
#define NV097_SET_TRANSFORM_EXECUTION_MODE_M 0x1E94
#define NV097_SET_TRANSFORM_PROGRAM_CXT_WRITE_EN_M 0x1E98
#define NV097_SET_TRANSFORM_PROGRAM_LOAD_M   0x1E9C
#define NV097_SET_TRANSFORM_PROGRAM_START_M  0x1EA0
#define NV097_SET_TRANSFORM_CONSTANT_LOAD_M  0x1EA4
#define NV097_SET_VIEWPORT_OFFSET_M          0x0A20
#define NV097_SET_VIEWPORT_SCALE_M           0x0AF0
#define NV097_SET_MODEL_VIEW_MATRIX_M        0x0480
#define NV097_SET_COMPOSITE_MATRIX_M         0x0680
#define NV097_SET_PROJECTION_MATRIX_M        0x0440
#define NV097_SET_CULL_FACE_ENABLE_M         0x0308
#define NV097_SET_CONTROL0_M                 0x0290
#define NV097_SET_DEPTH_TEST_ENABLE_M        0x030C
#define NV097_SET_DEPTH_FUNC_M               0x0354
#define NV097_SET_DEPTH_MASK_M               0x035C
#define NV097_SET_CULL_FACE_M                0x039C
#define NV097_SET_FRONT_FACE_M               0x03A0
#define NV097_SET_SURFACE_ZETA_OFFSET_M      0x0214
#define NV097_SET_ZSTENCIL_CLEAR_VALUE_M     0x1D8C
#define NV097_SET_STENCIL_TEST_ENABLE_M      0x032C
#define NV097_SET_STENCIL_MASK_M             0x0360   /* write mask */
#define NV097_SET_STENCIL_FUNC_M             0x0364
#define NV097_SET_STENCIL_FUNC_REF_M         0x0368
#define NV097_SET_STENCIL_FUNC_MASK_M        0x036C   /* read mask */
#define NV097_SET_STENCIL_OP_FAIL_M          0x0370   /* ..ZFAIL 0x374, ZPASS 0x378 */
#define NV097_SET_VERTEX_DATA2S_M            0x1900   /* + attr*4, 2 shorts */
#define NV097_SET_VERTEX_DATA4S_M_M          0x1980   /* + attr*8, 4 shorts */

#define NV097_SET_COMBINER_ALPHA_ICW_M      0x0260   /* +stage*4 */
#define NV097_SET_COMBINER_SPECULAR_FOG_CW0_M 0x0288
#define NV097_SET_COMBINER_SPECULAR_FOG_CW1_M 0x028C
#define NV097_SET_FOG_ENABLE_M              0x02A4
#define NV097_SET_FOG_COLOR_M               0x02A8
#define NV097_SET_ALPHA_TEST_ENABLE_M       0x0300
#define NV097_SET_ALPHA_FUNC_M              0x033C
#define NV097_SET_ALPHA_REF_M               0x0340
#define NV097_SET_COMBINER_FACTOR0_M        0x0A60
#define NV097_SET_COMBINER_FACTOR1_M        0x0A80
#define NV097_SET_COMBINER_ALPHA_OCW_M      0x0AA0
#define NV097_SET_COMBINER_COLOR_ICW_M      0x0AC0
#define NV097_SET_SPECULAR_FOG_FACTOR_M     0x1E20   /* +0, +4 */
#define NV097_SET_COMBINER_COLOR_OCW_M      0x1E40
#define NV097_SET_COMBINER_CONTROL_M        0x1E60
#define NV097_SET_SHADER_STAGE_PROGRAM_M    0x1E70
#define NV097_SET_POLY_OFFSET_FILL_ENABLE_M 0x0338
#define NV097_SET_POLYGON_OFFSET_SCALE_FACTOR_M 0x0384
#define NV097_SET_POLYGON_OFFSET_BIAS_M     0x0388

/* Transform-context rows (xemu nv2a_regs.h NV_IGRAPH_XF_XFCTX_*). */
#define XF_VPSCL 0x3A
#define XF_VPOFF 0x3B

/* XfVert and the s_vsh layout: nv2a_pb_state.h. */
static struct nv2a_pb_vsh s_vsh;
/* The edge flag each immediate-mode vertex completed with (imm_emit_vertex),
 * and the batch's while draw_immediate draws it (nv2a_pb_draw.edge; NULL:
 * every vertex takes nv2a_edge_flag). Polygon line and point modes. */
static uint8_t s_imm_edge[NV_MAX_INLINE / IMM_VERTEX_DWORDS];
static const uint8_t *s_draw_edge;
/* The provoking vertex of the triangle raster_tri_xf / raster_tri_xf_fast
 * draws next (nv2a_provoking), whose colours a flat-shaded triangle takes
 * (SET_SHADE_MODE FLAT); NULL: the triangle's first vertex. */
static const XfVert *s_flat_pv;

/* Distinct programs, by hash of the slots from START to FINAL. */
#define VSH_MAX_PROGS 64
static struct { uint32_t hash, start, len, batches; } s_vsh_progs[VSH_MAX_PROGS];
static int s_vsh_cur = -1;     /* the s_vsh_progs entry of the batch being run */
static int s_vsh_prog_count;

static uint64_t s_vsh_ab_batches, s_vsh_ab_diff_batches, s_vsh_ab_diff_px;
static float s_vsh_last_d0[4];
static XfVert s_vsh_last_v0;
static float *s_zbuf;
static uint8_t *s_sbuf;                 /* stencil, same extent as s_zbuf */
static uint32_t s_zbuf_w, s_zbuf_h;

static float u2f(uint32_t u) { union { uint32_t u; float f; } v; v.u = u; return v.f; }

static int vsh_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_PB_VSH);
        on = !(e && e[0] == '0');
    }
    return on;
}

/* The fixed-function light state: not context rows, so not in s_vsh.c (the
 * program constants), but where xemu keeps it (pgraph.c: ltctxa/ltctxb,
 * ltc1 and the light_* arrays). draw_primitive lays it out as constant rows
 * for the lit program only while that batch draws. */
static Nv2aFfpLights s_fflt;
static int s_fflt_init;

static Nv2aFfpLights *ff_lights(void)
{
    if (!s_fflt_init) {
        nv2a_vsh_ff_lights_reset(&s_fflt);
        s_fflt_init = 1;
    }
    return &s_fflt;
}

/* SET_MATERIAL_EMISSION/_ALPHA, SET_SPECULAR_PARAMS, SET_SCENE_AMBIENT_COLOR
 * and SET_LIGHT_* (0x1000 + 0x80 a light) [verified: xemu nv2a_regs.h
 * method numbers, pgraph.c SET_LIGHT_AMBIENT_COLOR's part decode]; the back
 * side for two-sided lighting: SET_BACK_LIGHT_*_COLOR (0x0C00 + 0x40 a
 * light), SET_SCENE_AMBIENT_COLOR_BACK 0x17A0, SET_BACK_MATERIAL_ALPHA
 * 0x17AC, SET_MATERIAL_EMISSION_BACK 0x17B0, SET_SPECULAR_PARAMS_BACK
 * 0x1E28 [verified: xemu and nxdk nv_regs.h, pbkitplusplus nxdk_ext.h].
 * Returns 1 if `method` was one of them. */
static int ff_light_method(uint32_t method, uint32_t param)
{
    Nv2aFfpLights *l;
    float f = u2f(param);

    if (method >= 0x03A8 && method <= 0x03B4) {
        l = ff_lights();
        if (method == 0x03B4)                          /* SET_MATERIAL_ALPHA */
            l->mat_alpha = f;
        else                                           /* SET_MATERIAL_EMISSION */
            l->emission[(method - 0x03A8) / 4] = f;
        return 1;
    }
    if (method >= 0x09E0 && method <= 0x09F4) {        /* SET_SPECULAR_PARAMS */
        ff_lights()->spec_params[(method - 0x09E0) / 4] = f;
        return 1;
    }
    if (method >= 0x0A10 && method <= 0x0A18) {        /* SET_SCENE_AMBIENT_COLOR */
        ff_lights()->scene_amb[(method - 0x0A10) / 4] = f;
        return 1;
    }
    if (method >= 0x17A0 && method <= 0x17B8) {
        l = ff_lights();
        if (method < 0x17AC)                           /* SET_SCENE_AMBIENT_COLOR_BACK */
            l->bscene_amb[(method - 0x17A0) / 4] = f;
        else if (method == 0x17AC)                     /* SET_BACK_MATERIAL_ALPHA */
            l->bmat_alpha = f;
        else                                           /* SET_MATERIAL_EMISSION_BACK */
            l->bemission[(method - 0x17B0) / 4] = f;
        return 1;
    }
    if (method >= 0x1E28 && method <= 0x1E3C) {        /* SET_SPECULAR_PARAMS_BACK */
        ff_lights()->bspec_params[(method - 0x1E28) / 4] = f;
        return 1;
    }
    if (method >= 0x0C00 && method < 0x0E00) {         /* SET_BACK_LIGHT_*_COLOR */
        uint32_t i = (method - 0x0C00) / 0x40, off = (method - 0x0C00) % 0x40;
        l = ff_lights();
        if (off < 0x0C)       l->bamb[i][off / 4] = f;
        else if (off < 0x18)  l->bdif[i][(off - 0x0C) / 4] = f;
        else if (off < 0x24)  l->bspc[i][(off - 0x18) / 4] = f;
        return 1;
    }
    if (method >= 0x1000 && method < 0x1400) {
        uint32_t i = (method - 0x1000) / 0x80, off = (method - 0x1000) % 0x80;
        l = ff_lights();
        if (off < 0x0C)       l->amb[i][off / 4] = f;
        else if (off < 0x18)  l->dif[i][(off - 0x0C) / 4] = f;
        else if (off < 0x24)  l->spc[i][(off - 0x18) / 4] = f;
        else if (off == 0x24) l->range[i] = f;
        else if (off < 0x34)  l->half[i][(off - 0x28) / 4] = f;
        else if (off < 0x40)  l->dir[i][(off - 0x34) / 4] = f;
        else if (off < 0x4C)  l->falloff[i][(off - 0x40) / 4] = f;
        else if (off < 0x5C)  l->spot_dir[i][(off - 0x4C) / 4] = f;
        else if (off < 0x68)  l->pos[i][(off - 0x5C) / 4] = f;
        else if (off < 0x74)  l->atten[i][(off - 0x68) / 4] = f;
        return 1;
    }
    return 0;
}

static struct nv2a_vsh_fog_slices s_fog_slices = { .gen = 1 };   /* +1 a program word loaded */

/* The transform-unit methods. Returns 1 if `method` was one of them. */
static int vsh_method(uint32_t method, uint32_t param)
{
    if (method >= 0x1480 && method <= 0x14FC) {     /* SET_STIPPLE_PATERN[32] */
        s_vsh.stipple[(method - 0x1480) / 4] = param;
        return 1;
    }
    switch (method) {
    case 0x03B8: s_vsh.spec_enable = param != 0; return 1;  /* SET_SPECULAR_ENABLE */
    case 0x0294: s_vsh.light_ctl = param; return 1;         /* SET_LIGHT_CONTROL */
    case 0x029C: s_vsh.fog_mode = param; return 1;          /* SET_FOG_MODE */
    case 0x02A0: s_vsh.fog_gen = param; return 1;           /* SET_FOG_GEN_MODE */
    case 0x09C0: case 0x09C4: case 0x09C8:          /* SET_FOG_PARAMS */
        s_vsh.fog_param[(method - 0x09C0) / 4] = u2f(param); return 1;
    case 0x17F8: s_vsh.clip_plane_mode = param; return 1; /* SET_SHADER_CLIP_PLANE_MODE */
    case 0x1E6C: s_vsh.shadow_func = param; return 1;     /* SET_SHADOW_COMPARE_FUNC */
    case 0x181C: case 0x1820: case 0x1824:          /* SET_EYE_VECTOR */
        s_vsh.eye_vec[(method - 0x181C) / 4] = u2f(param); return 1;
    default: break;
    }
    if (ff_light_method(method, param))
        return 1;
    if (method >= NV097_SET_TRANSFORM_PROGRAM_M
            && method < NV097_SET_TRANSFORM_PROGRAM_M + 0x80) {
        uint32_t comp = ((method - NV097_SET_TRANSFORM_PROGRAM_M) / 4) & 3;
        if (s_vsh.load < NV2A_VSH_SLOTS) {
            s_vsh.prog[s_vsh.load][comp] = param;
            s_fog_slices.gen++;
        }
        if (comp == 3)
            s_vsh.load++;
        s_vsh.prog_dwords++;
        return 1;
    }
    if (method >= NV097_SET_TRANSFORM_CONSTANT_M
            && method < NV097_SET_TRANSFORM_CONSTANT_M + 0x80) {
        uint32_t comp = ((method - NV097_SET_TRANSFORM_CONSTANT_M) / 4) & 3;
        if (s_vsh.cload < NV2A_VSH_CONSTANTS)
            s_vsh.c[s_vsh.cload][comp] = u2f(param);
        if (comp == 3)
            s_vsh.cload++;
        s_vsh.const_dwords++;
        return 1;
    }
    /* The viewport, matrix, plane and eye methods are not separate registers:
     * they write the transform context, which is the same memory as the
     * program constants (xemu pgraph.c, NV_IGRAPH_XF_XFCTX_*). In particular
     * SET_VIEWPORT_SCALE/OFFSET land in c[58]/c[59], the two constants the
     * XDK epilogue reads; dropping them turned every world vertex into (0,0). */
    if (method >= NV097_SET_VIEWPORT_OFFSET_M && method < NV097_SET_VIEWPORT_OFFSET_M + 16) {
        uint32_t k = (method - NV097_SET_VIEWPORT_OFFSET_M) / 4;
        s_vsh.vp_off[k] = u2f(param);
        s_vsh.c[XF_VPOFF][k] = u2f(param);
        s_vsh.vp_dwords++;
        return 1;
    }
    if (method >= NV097_SET_VIEWPORT_SCALE_M && method < NV097_SET_VIEWPORT_SCALE_M + 16) {
        uint32_t k = (method - NV097_SET_VIEWPORT_SCALE_M) / 4;
        s_vsh.vp_scale[k] = u2f(param);
        s_vsh.c[XF_VPSCL][k] = u2f(param);
        s_vsh.vp_dwords++;
        return 1;
    }
    {
        /* method base, bytes, first context row, rows per 16-dword block */
        static const struct { uint32_t base, bytes, row, stride; } xf[] = {
            { 0x0680, 0x040, 0x00, 0 },   /* COMPOSITE_MATRIX         CMAT0 */
            { 0x0440, 0x040, 0x04, 0 },   /* PROJECTION_MATRIX        PMAT0 */
            { 0x0480, 0x100, 0x08, 8 },   /* MODEL_VIEW_MATRIX[4]     MMAT0 */
            { 0x0580, 0x100, 0x0C, 8 },   /* INVERSE_MODEL_VIEW[4]    IMMAT0 */
            { 0x09D0, 0x010, 0x39, 0 },   /* FOG_PLANE                FOG */
            { 0x0A50, 0x010, 0x38, 0 },   /* EYE_POSITION             EYEP */
            { 0x0840, 0x100, 0x40, 8 },   /* TEXGEN_PLANE_S..Q[4]     TG0MAT */
            { 0x06C0, 0x100, 0x44, 8 },   /* TEXTURE_MATRIX[4]        T0MAT */
        };
        uint32_t i;
        for (i = 0; i < sizeof xf / sizeof xf[0]; i++) {
            if (method >= xf[i].base && method < xf[i].base + xf[i].bytes) {
                uint32_t slot = (method - xf[i].base) / 4;
                uint32_t row = xf[i].row + (slot / 16) * xf[i].stride + (slot % 16) / 4;
                s_vsh.c[row][slot % 4] = u2f(param);
                if (i < 4)
                    s_vsh.ff_matrix_dwords++;
                return 1;
            }
        }
    }
    if (method >= NV097_SET_COMBINER_ALPHA_ICW_M && method < NV097_SET_COMBINER_ALPHA_ICW_M + 32) {
        s_vsh.rc_aicw[(method - NV097_SET_COMBINER_ALPHA_ICW_M) / 4] = param; return 1;
    }
    if (method >= NV097_SET_COMBINER_FACTOR0_M && method < NV097_SET_COMBINER_FACTOR0_M + 32) {
        s_vsh.rc_f0[(method - NV097_SET_COMBINER_FACTOR0_M) / 4] = param; return 1;
    }
    if (method >= NV097_SET_COMBINER_FACTOR1_M && method < NV097_SET_COMBINER_FACTOR1_M + 32) {
        s_vsh.rc_f1[(method - NV097_SET_COMBINER_FACTOR1_M) / 4] = param; return 1;
    }
    if (method >= NV097_SET_COMBINER_ALPHA_OCW_M && method < NV097_SET_COMBINER_ALPHA_OCW_M + 32) {
        s_vsh.rc_aocw[(method - NV097_SET_COMBINER_ALPHA_OCW_M) / 4] = param; return 1;
    }
    if (method >= NV097_SET_COMBINER_COLOR_ICW_M && method < NV097_SET_COMBINER_COLOR_ICW_M + 32) {
        s_vsh.rc_cicw[(method - NV097_SET_COMBINER_COLOR_ICW_M) / 4] = param; return 1;
    }
    if (method >= NV097_SET_COMBINER_COLOR_OCW_M && method < NV097_SET_COMBINER_COLOR_OCW_M + 32) {
        s_vsh.rc_cocw[(method - NV097_SET_COMBINER_COLOR_OCW_M) / 4] = param; return 1;
    }
    switch (method) {
    case NV097_SET_COMBINER_CONTROL_M:  s_vsh.rc_ctl = param; s_vsh.rc_set = 1; return 1;
    case NV097_SET_COMBINER_SPECULAR_FOG_CW0_M: s_vsh.rc_fcw0 = param; return 1;
    case NV097_SET_COMBINER_SPECULAR_FOG_CW1_M: s_vsh.rc_fcw1 = param; return 1;
    case NV097_SET_SPECULAR_FOG_FACTOR_M:     s_vsh.rc_sf[0] = param; return 1;
    case NV097_SET_SPECULAR_FOG_FACTOR_M + 4: s_vsh.rc_sf[1] = param; return 1;
    case NV097_SET_SHADER_STAGE_PROGRAM_M:
        s_vsh.shader_prog = param; s_vsh.shader_set = 1; return 1;
    /* xemu pgraph.c: both land in NV_PGRAPH_SHADERCTL under their masks. */
    case 0x1E74:                        /* SET_DOT_RGBMAPPING */
        s_vsh.shader_ctl = (s_vsh.shader_ctl & ~0xFFFu) | (param & 0xFFFu); return 1;
    case 0x1E78:                        /* SET_SHADER_OTHER_STAGE_INPUT */
        s_vsh.shader_ctl = (s_vsh.shader_ctl & ~0xFFFF000u) | (param & 0xFFFF000u); return 1;
    case 0x0394:                        /* SET_CLIP_MIN */
        s_vsh.clip_min = u2f(param); s_vsh.clip_set = 1; return 1;
    case 0x0398:                        /* SET_CLIP_MAX */
        s_vsh.clip_max = u2f(param); s_vsh.clip_set = 1; return 1;
    case 0x1D78:                        /* SET_ZMIN_MAX_CONTROL */
        s_vsh.zminmax = param; return 1;
    case NV097_SET_FOG_ENABLE_M:        s_vsh.fog_enable = param != 0;  return 1;
    case NV097_SET_FOG_COLOR_M:         s_vsh.fog_color = param;        return 1;
    case NV097_SET_ALPHA_TEST_ENABLE_M: s_vsh.atest_enable = param != 0; return 1;
    case NV097_SET_ALPHA_FUNC_M:        s_vsh.atest_func = param;       return 1;
    case NV097_SET_ALPHA_REF_M:         s_vsh.atest_ref = param & 0xFF; return 1;
    case NV097_SET_POLY_OFFSET_FILL_ENABLE_M: s_vsh.poly_offset = param != 0; return 1;
    case NV097_SET_POLYGON_OFFSET_SCALE_FACTOR_M: s_vsh.poly_factor = u2f(param); return 1;
    case NV097_SET_POLYGON_OFFSET_BIAS_M: s_vsh.poly_bias = u2f(param); return 1;
    case 0x03C0: case 0x03C4: case 0x03C8: case 0x03CC:   /* SET_TEXGEN_S..Q, stage 0 */
    case 0x03D0: case 0x03D4: case 0x03D8: case 0x03DC:
    case 0x03E0: case 0x03E4: case 0x03E8: case 0x03EC:
    case 0x03F0: case 0x03F4: case 0x03F8: case 0x03FC:
        s_vsh.texgen[(method - 0x03C0) / 16][((method - 0x03C0) / 4) & 3] = param;
        return 1;
    case 0x03A4:                                          /* SET_NORMALIZATION_ENABLE */
        s_vsh.normalize_en = param;
        return 1;
    case 0x0328: s_vsh.skin_mode = param & 7u; return 1;  /* SET_SKIN_MODE */
    case 0x0314: s_vsh.lighting_en = param & 1u; return 1;/* SET_LIGHTING_ENABLE */
    case 0x03BC: s_vsh.light_mask = param & 0xFFFFu; return 1; /* SET_LIGHT_ENABLE_MASK */
    case 0x0298: s_vsh.color_material = param & 0xFFFFu; return 1; /* SET_COLOR_MATERIAL */
    case 0x17C4: s_vsh.two_side = param & 1u; return 1;  /* SET_LIGHT_TWO_SIDE_ENABLE */
    case 0x0420: case 0x0424: case 0x0428: case 0x042C:   /* SET_TEXTURE_MATRIX_ENABLE */
        s_vsh.texmat_en[(method - 0x0420) / 4] = param;
        return 1;
    case 0x0318:                                          /* SET_POINT_PARAMS_ENABLE */
        s_vsh.point_params_en = param != 0;
        return 1;
    case 0x031C:                                          /* SET_POINT_SMOOTH_ENABLE */
        s_vsh.point_smooth_en = param != 0;
        return 1;
    case 0x043C:                                          /* SET_POINT_SIZE */
        /* Not inside BEGIN/END, nor past V_MAX [verified: xemu pgraph.h
         * pgraph_set_point_size]. */
        if (!s_gpu.prim && param <= 0x1FFu)
            s_vsh.point_size = param;
        return 1;
    case 0x0380:                                          /* SET_LINE_WIDTH */
        /* 1/8 pixels; a value past 0x1FF is ignored [verified: Line_width
         * goldens Line_0064.x draw at the width set before]. Inside
         * BEGIN/END as SET_POINT_SIZE [guess]. */
        if (!s_gpu.prim && param <= 0x1FFu) {
            s_vsh.line_width = param;
            s_vsh.line_width_set = 1;
        }
        return 1;
    case 0x0A30: case 0x0A34: case 0x0A38: case 0x0A3C:   /* SET_POINT_PARAMS[8] */
    case 0x0A40: case 0x0A44: case 0x0A48: case 0x0A4C:
        s_vsh.point_params[(method - 0x0A30) / 4] = u2f(param);
        return 1;
    case NV097_SET_TRANSFORM_EXECUTION_MODE_M:
        s_vsh.mode = param;
        s_vsh.mode_sets++;
        return 1;
    case NV097_SET_TRANSFORM_PROGRAM_CXT_WRITE_EN_M:
        s_vsh.cxt_write = param != 0;
        return 1;
    case 0x1E80: case 0x1E84: case 0x1E88: case 0x1E8C:   /* SET_TRANSFORM_DATA */
        s_vsh.tdata[(method - 0x1E80) / 4] = u2f(param);
        return 1;
    case 0x1E90: {                                         /* LAUNCH_TRANSFORM_PROGRAM */
        /* A vertex state program (XDK RunVertexStateShader): the program at
         * slot `param` runs once, its v0 the SET_TRANSFORM_DATA vector, and
         * what it writes to c[] stays there for the draws after it. Wreckless
         * builds its world-view-projection rows (c[22..25]) this way, at
         * slots 69 and 81, before every model; unrun, every vertex of its 3D
         * scene came out at (0,0,0,0) and the attract demo was black. */
        float in[NV2A_VSH_INPUTS][4];
        Nv2aVshOut o;
        uint32_t a;

        memset(&o, 0, sizeof o);
        for (a = 0; a < NV2A_VSH_INPUTS; a++)
            memcpy(in[a], s_vsh.inl[a], sizeof in[a]);
        memcpy(in[0], s_vsh.tdata, sizeof in[0]);
        if (param < NV2A_VSH_SLOTS)
            nv2a_vsh_run((const uint32_t (*)[4])s_vsh.prog, param, s_vsh.c, 1,
                         (const float (*)[4])in, &o);
        if (s_vsh.launches++ < 2 || (param < NV2A_VSH_SLOTS && !o.ok))
            fprintf(stderr, "  [VSH] state program at %u: %d steps%s\n", param, o.steps,
                    param < NV2A_VSH_SLOTS && o.ok ? "" : " (no FINAL: stopped)");
        return 1;
    }
    case NV097_SET_TRANSFORM_PROGRAM_LOAD_M:
        s_vsh.load = param;
        s_vsh.prog_loads++;
        return 1;
    case NV097_SET_TRANSFORM_PROGRAM_START_M:
        s_vsh.start = param;
        s_vsh.prog_starts++;
        return 1;
    case NV097_SET_TRANSFORM_CONSTANT_LOAD_M:
        s_vsh.cload = param;
        s_vsh.const_loads++;
        return 1;
    case NV097_SET_CULL_FACE_ENABLE_M:  s_vsh.cull_enable = param != 0; return 1;
    case NV097_SET_CONTROL0_M:          s_vsh.control0 = param;         return 1;
    case NV097_SET_CULL_FACE_M:         s_vsh.cull_face = param;        return 1;
    case NV097_SET_FRONT_FACE_M:        s_vsh.front_face = param;       return 1;
    case 0x037C:                        s_vsh.shade_mode = param;       return 1; /* SET_SHADE_MODE */
    case 0x09FC:                        s_vsh.flat_first = param & 1u;  return 1; /* SET_FLAT_SHADE_OP */
    case 0x147C:                        s_vsh.stipple_en = param != 0;  return 1; /* SET_STIPPLE_ENABLE */
    case 0x16BC:                                                                  /* SET_EDGE_FLAG */
        s_vsh.edge_flag = param != 0;
        s_vsh.edge_flag_sent = 1;
        return 1;
    case 0x038C:                        s_vsh.poly_mode_front = param;  return 1; /* SET_FRONT_POLYGON_MODE */
    case 0x0390:                        s_vsh.poly_mode_back = param;   return 1; /* SET_BACK_POLYGON_MODE */
    case NV097_SET_DEPTH_TEST_ENABLE_M: s_vsh.depth_enable = param != 0; return 1;
    case NV097_SET_DEPTH_FUNC_M:
        /* Only NEVER..ALWAYS (0x200..0x207) take: any other value is
         * ignored and the function before it stays (nxdk_pgraph_tests
         * Depth_function [verified: its golden's "unsupported value" rows];
         * xemu #2230). It used to be stored and read as ALWAYS
         * (nv2a_cmp_from_gl's default). */
        if (param >= 0x200u && param <= 0x207u)
            s_vsh.depth_func = param;
        return 1;
    case NV097_SET_DEPTH_MASK_M:        s_vsh.depth_mask = param != 0;  return 1;
    case NV097_SET_SURFACE_ZETA_OFFSET_M: s_vsh.zeta_offset = param;    return 1;
    case NV097_SET_ZSTENCIL_CLEAR_VALUE_M: s_vsh.zclear = param;        return 1;
    case NV097_SET_STENCIL_TEST_ENABLE_M: s_vsh.stencil_enable = param != 0; return 1;
    case NV097_SET_STENCIL_MASK_M:      s_vsh.stencil_wmask = param & 0xFFu; return 1;
    case NV097_SET_STENCIL_FUNC_M:      s_vsh.stencil_func = param & 0xFu;   return 1;
    case NV097_SET_STENCIL_FUNC_REF_M:  s_vsh.stencil_ref = param & 0xFFu;   return 1;
    case NV097_SET_STENCIL_FUNC_MASK_M: s_vsh.stencil_rmask = param & 0xFFu; return 1;
    case NV097_SET_STENCIL_OP_FAIL_M:
    case NV097_SET_STENCIL_OP_FAIL_M + 4:
    case NV097_SET_STENCIL_OP_FAIL_M + 8:
        s_vsh.stencil_op[(method - NV097_SET_STENCIL_OP_FAIL_M) / 4] = param;
        return 1;
    case 0x0AE0: case 0x0AE4: case 0x0AE8: case 0x0AEC:   /* SET_COLOR_KEY_COLOR */
        s_vsh.color_key[(method - 0x0AE0) / 4] = param;
        return 1;
    case 0x09CC:                        s_vsh.texgen_view_model = param; return 1; /* SET_TEXGEN_VIEW_MODEL */
    case 0x0310:                        s_vsh.dither_enable = param != 0; return 1; /* SET_DITHER_ENABLE */
    default:
        return 0;
    }
}

/* The named attribute methods (NV097_NAMED_ATTR_FIRST..END), one entry per
 * parameter word: which attribute slot it sets, which component, and how
 * the word is read and the components it does not carry are filled. From
 * xemu's method table (pgraph/methods.h.inc) and handlers (pgraph.c), the
 * slots from NV2A_VERTEX_ATTR_* (position 0, weight 1, normal 2, diffuse 3,
 * specular 4, fog 5, texture0..3 9..12). None of them completes a vertex;
 * only the position does. The words between them (0x153C, 0x154C, 0x159C,
 * 0x1638..0x1694, ...) are no method and stay unhandled. */
enum {
    NA_NONE = 0,
    NA_F,       /* float to component c; the others kept (NORMAL3F, *4F) */
    NA_F3,      /* float to c, w = 1 (DIFFUSE/SPECULAR_COLOR3F, WEIGHT3F) */
    NA_F2,      /* float to c, z = 0, w = 1 (TEXCOORDn_2F, WEIGHT2F) */
    NA_F1,      /* float to x, y = z = 0, w = 1 (WEIGHT1F) */
    NA_FOG,     /* float to all four (FOG_COORD) */
    NA_UB,      /* 4 x u8 / 255, x from the low byte (*_COLOR4UB) */
    NA_S2,      /* 2 x s16, z = 0, w = 1 (TEXCOORDn_2S) */
    NA_S4,      /* 2 x s16 to components c, c+1 (TEXCOORDn_4S) */
    NA_N3S,     /* 2 x s16 / 32767 (at least -1) to c, c+1 (NORMAL3S) */
};

static const struct {
    uint16_t method;
    uint8_t  words, attr, kind;
} s_named_attr_def[] = {
    { 0x1530, 3,  2, NA_F   },   /* SET_NORMAL3F */
    { 0x1540, 3,  2, NA_N3S },   /* SET_NORMAL3S (xemu: 3 words, part = word % 2) */
    { 0x1550, 4,  3, NA_F   },   /* SET_DIFFUSE_COLOR4F */
    { 0x1560, 3,  3, NA_F3  },   /* SET_DIFFUSE_COLOR3F */
    { 0x156C, 1,  3, NA_UB  },   /* SET_DIFFUSE_COLOR4UB */
    { 0x1570, 4,  4, NA_F   },   /* SET_SPECULAR_COLOR4F */
    { 0x1580, 3,  4, NA_F3  },   /* SET_SPECULAR_COLOR3F */
    { 0x158C, 1,  4, NA_UB  },   /* SET_SPECULAR_COLOR4UB */
    { 0x1590, 2,  9, NA_F2  },   /* SET_TEXCOORD0_2F */
    { 0x1598, 1,  9, NA_S2  },   /* SET_TEXCOORD0_2S */
    { 0x15A0, 4,  9, NA_F   },   /* SET_TEXCOORD0_4F */
    { 0x15B0, 2,  9, NA_S4  },   /* SET_TEXCOORD0_4S */
    { 0x15B8, 2, 10, NA_F2  },   /* SET_TEXCOORD1_2F */
    { 0x15C0, 1, 10, NA_S2  },   /* SET_TEXCOORD1_2S */
    { 0x15C8, 4, 10, NA_F   },   /* SET_TEXCOORD1_4F */
    { 0x15D8, 2, 10, NA_S4  },   /* SET_TEXCOORD1_4S */
    { 0x15E0, 2, 11, NA_F2  },   /* SET_TEXCOORD2_2F */
    { 0x15E8, 1, 11, NA_S2  },   /* SET_TEXCOORD2_2S */
    { 0x15F0, 4, 11, NA_F   },   /* SET_TEXCOORD2_4F */
    { 0x1600, 2, 11, NA_S4  },   /* SET_TEXCOORD2_4S */
    { 0x1608, 2, 12, NA_F2  },   /* SET_TEXCOORD3_2F */
    { 0x1610, 1, 12, NA_S2  },   /* SET_TEXCOORD3_2S */
    { 0x1620, 4, 12, NA_F   },   /* SET_TEXCOORD3_4F */
    { 0x1630, 2, 12, NA_S4  },   /* SET_TEXCOORD3_4S */
    { 0x1698, 1,  5, NA_FOG },   /* SET_FOG_COORD */
    { 0x169C, 1,  1, NA_F1  },   /* SET_WEIGHT1F */
    { 0x16A0, 2,  1, NA_F2  },   /* SET_WEIGHT2F */
    { 0x16B0, 3,  1, NA_F3  },   /* SET_WEIGHT3F */
    { 0x16C0, 4,  1, NA_F   },   /* SET_WEIGHT4F */
};

/* Per word of NV097_NAMED_ATTR_FIRST..END: kind | attr << 4 | word << 8,
 * kind NA_NONE for no method. Filled on first use. */
#define NAMED_ATTR_WORDS ((NV097_NAMED_ATTR_END - NV097_NAMED_ATTR_FIRST) / 4)
static uint16_t s_named_attr[NAMED_ATTR_WORDS];
static int      s_named_attr_ready;

static uint32_t named_attr_entry(uint32_t method)
{
    uint32_t i, k;

    if (!s_named_attr_ready) {
        for (i = 0; i < sizeof s_named_attr_def / sizeof s_named_attr_def[0]; i++)
            for (k = 0; k < s_named_attr_def[i].words; k++)
                s_named_attr[(s_named_attr_def[i].method - NV097_NAMED_ATTR_FIRST) / 4 + k] =
                    (uint16_t)(s_named_attr_def[i].kind | s_named_attr_def[i].attr << 4 | k << 8);
        s_named_attr_ready = 1;
    }
    if (method - NV097_NAMED_ATTR_FIRST >= NV097_NAMED_ATTR_END - NV097_NAMED_ATTR_FIRST
            || (method & 3))
        return 0;
    return s_named_attr[(method - NV097_NAMED_ATTR_FIRST) / 4];
}

/* Store one word of a named attribute method into its slot's current value.
 * Returns 0, storing nothing, for a word that is no such method. */
static int named_attr(uint32_t method, uint32_t param)
{
    uint32_t e = named_attr_entry(method), c;
    float *d, f;
    int16_t lo, hi;

    if (!(e & 0xF))
        return 0;
    d = s_vsh.inl[(e >> 4) & 0xF];
    c = e >> 8;
    f = u2f(param);
    lo = (int16_t)(param & 0xFFFF);
    hi = (int16_t)(param >> 16);
    switch (e & 0xF) {
    case NA_F:   d[c] = f; break;
    case NA_F3:  d[c] = f; d[3] = 1.0f; break;
    case NA_F2:  d[c] = f; d[2] = 0.0f; d[3] = 1.0f; break;
    case NA_F1:  d[0] = f; d[1] = 0.0f; d[2] = 0.0f; d[3] = 1.0f; break;
    case NA_FOG: d[0] = d[1] = d[2] = d[3] = f; break;
    case NA_UB:
        d[0] = (float)( param        & 0xFF) / 255.0f;
        d[1] = (float)((param >>  8) & 0xFF) / 255.0f;
        d[2] = (float)((param >> 16) & 0xFF) / 255.0f;
        d[3] = (float)( param >> 24        ) / 255.0f;
        break;
    case NA_S2:  d[0] = (float)lo; d[1] = (float)hi; d[2] = 0.0f; d[3] = 1.0f; break;
    case NA_S4:  d[c * 2] = (float)lo; d[c * 2 + 1] = (float)hi; break;
    case NA_N3S: {
        float x = (float)lo / 32767.0f, y = (float)hi / 32767.0f;
        c = (c % 2) * 2;
        d[c]     = x < -1.0f ? -1.0f : x;
        d[c + 1] = y < -1.0f ? -1.0f : y;
        break;
    }
    }
    return 1;
}

/* Inline attribute values, the inputs a program reads for any attribute with
 * no array behind it. Called for every SET_VERTEX_DATA* write and every
 * named attribute method, alongside the immediate-mode bookkeeping that
 * already consumes some of them. */
static void vsh_inline_attr(uint32_t method, uint32_t param)
{
    if (method >= NV097_NAMED_ATTR_FIRST && method < NV097_NAMED_ATTR_END) {
        named_attr(method, param);
    } else if (method >= NV097_SET_VERTEX_DATA2F_M
            && method < NV097_SET_VERTEX_DATA2F_M + NV_VERTEX_ATTRS * 8) {
        uint32_t off = method - NV097_SET_VERTEX_DATA2F_M, a = off / 8;
        s_vsh.inl[a][(off % 8) / 4] = u2f(param);
        s_vsh.inl[a][2] = 0.0f; s_vsh.inl[a][3] = 1.0f;
    } else if (method >= NV097_SET_VERTEX_DATA4F_M
            && method < NV097_SET_VERTEX_DATA4F_M + NV_VERTEX_ATTRS * 16) {
        uint32_t off = method - NV097_SET_VERTEX_DATA4F_M;
        s_vsh.inl[off / 16][(off % 16) / 4] = u2f(param);
    } else if (method >= NV097_SET_VERTEX_DATA4UB
            && method < NV097_SET_VERTEX_DATA4UB + NV_VERTEX_ATTRS * 4) {
        float *d = s_vsh.inl[(method - NV097_SET_VERTEX_DATA4UB) / 4];
        /* Bytes in register order, x from the low byte (xemu pgraph.c,
         * upstream 5c3a42c) -- not a D3DCOLOR array element's B,G,R,A. The
         * XDK's SetVertexDataColor swaps R and B before it issues this
         * method, so reading it as D3DCOLOR swapped them back. */
        d[0] = (float)( param        & 0xFF) / 255.0f;
        d[1] = (float)((param >>  8) & 0xFF) / 255.0f;
        d[2] = (float)((param >> 16) & 0xFF) / 255.0f;
        d[3] = (float)( param >> 24        ) / 255.0f;
    } else if (method >= NV097_SET_VERTEX_DATA2S_M
            && method < NV097_SET_VERTEX_DATA2S_M + NV_VERTEX_ATTRS * 4) {
        float *d = s_vsh.inl[(method - NV097_SET_VERTEX_DATA2S_M) / 4];
        d[0] = (float)(int16_t)(param & 0xFFFF);
        d[1] = (float)(int16_t)(param >> 16);
        d[2] = 0.0f; d[3] = 1.0f;
    } else if (method >= NV097_SET_VERTEX_DATA4S_M_M
            && method < NV097_SET_VERTEX_DATA4S_M_M + NV_VERTEX_ATTRS * 8) {
        uint32_t off = method - NV097_SET_VERTEX_DATA4S_M_M;
        float *d = s_vsh.inl[off / 8];
        uint32_t k = ((off % 8) / 4) * 2;
        d[k]     = (float)(int16_t)(param & 0xFFFF);
        d[k + 1] = (float)(int16_t)(param >> 16);
    } else if (method >= NV097_SET_VERTEX4F && method < NV097_SET_VERTEX4F + 16) {
        s_vsh.inl[0][(method - NV097_SET_VERTEX4F) / 4] = u2f(param);
    } else if (method >= NV097_SET_VERTEX3F && method < NV097_SET_VERTEX3F + 12) {
        s_vsh.inl[0][(method - NV097_SET_VERTEX3F) / 4] = u2f(param);
        s_vsh.inl[0][3] = 1.0f;
    }
}

static int vsh_batch_active(void)
{
    return vsh_enabled() && (s_vsh.mode & 3u) == 2u;
}

/* Track the program a batch runs, for the report and for RECOMP_VSH_TRACE.
 * Returns the program's length in slots. */
static uint32_t vsh_note_program(void)
{
    uint32_t len, pc, h = nv2a_vsh_program_hash(&s_vsh, &len);
    int i;

    for (i = 0; i < s_vsh_prog_count; i++)
        if (s_vsh_progs[i].hash == h && s_vsh_progs[i].start == s_vsh.start) {
            s_vsh_progs[i].batches++;
            s_vsh_cur = i;
            return len;
        }
    s_vsh_cur = -1;
    if (s_vsh_prog_count >= VSH_MAX_PROGS)
        return len;
    s_vsh_cur = s_vsh_prog_count;
    s_vsh_progs[s_vsh_prog_count].hash = h;
    s_vsh_progs[s_vsh_prog_count].start = s_vsh.start;
    s_vsh_progs[s_vsh_prog_count].len = len;
    s_vsh_progs[s_vsh_prog_count].batches = 1;
    s_vsh_prog_count++;

    if (recomp_env(RENV_VSH_TRACE)) {
        char buf[160];
        fprintf(stderr, "  [VSH] program #%d hash %08X start %u len %u"
                        " (cxt_write %d)\n",
                s_vsh_prog_count - 1, h, s_vsh.start, len, s_vsh.cxt_write);
        for (pc = s_vsh.start; pc < s_vsh.start + len && pc < NV2A_VSH_SLOTS; pc++)
            fprintf(stderr, "  [VSH]   %3u: %08X %08X %08X  %s\n", pc,
                    s_vsh.prog[pc][1], s_vsh.prog[pc][2], s_vsh.prog[pc][3],
                    nv2a_vsh_disasm(s_vsh.prog[pc], buf, sizeof buf));
    }
    /* Program memory, constants and the attribute table, raw, so the
     * interpreter can be run offline against exactly what the title sent. */
    {
        const char *pre = recomp_env(RENV_VSH_DUMP);
        if (pre) {
            char path[512];
            FILE *f;
            snprintf(path, sizeof path, "%s%02d_%08X.bin", pre,
                     s_vsh_prog_count - 1, h);
            f = fopen(path, "wb");
            if (f) {
                fwrite(&s_vsh.start, 4, 1, f);
                fwrite(s_vsh.prog, sizeof s_vsh.prog, 1, f);
                fwrite(s_vsh.c, sizeof s_vsh.c, 1, f);
                fwrite(s_vsh.inl, sizeof s_vsh.inl, 1, f);
                fclose(f);
            }
        }
    }
    return len;
}

/* Gather v0..v15 for one vertex: array data where the title enabled an array,
 * the inline value everywhere else. */
static void vsh_inputs(uint32_t index, float v[NV2A_VSH_INPUTS][4])
{
    uint32_t a;

    for (a = 0; a < NV_VERTEX_ATTRS; a++) {
        const VertexAttr *at = &s_gpu.attr[a];
        if (at->size && at->stride
                && (s_gpu.inline_active || at->offset)
                && fetch_attr(at, index, v[a])) {
            /* An array of fewer than four components fills the rest with
             * (0, 0, 1) like every other vertex fetch. */
            continue;
        }
        memcpy(v[a], s_vsh.inl[a], sizeof v[a]);
    }
}

/* The fog factor for one pixel, from the fog distance (the program's oFog.x)
 * interpolated across the primitive: the hardware evaluates the fog function
 * per pixel, not per vertex as xemu does [verified: hw_goldens fog_exp, fog_exp2
 * and the _vsh forms; per vertex, the convex exp factor interpolated
 * linearly left the far triangle up to 20 levels too bright]. The function
 * is xemu vsh.c's, including its offsets (fogParam.x is 1.5 for the EXP
 * modes and the factor comes out of exp2 shifted by it). A program-mode
 * batch takes the fog distance from oFog.x whatever SET_FOG_GEN_MODE says.
 * Disabled fog is 1: the final combiner's FOG alpha then leaves the colour
 * alone. */
/* After a program batch: the oFog its last vertex leaves, carried into the
 * next program's (nv2a_vsh_run_fog, nv2a_pb_vsh.fog_carry). xemu runs the
 * program once more on the attributes' SET_VERTEX_DATA values
 * (pgraph_vsh_carryover_update); here on the batch's last vertex, which is
 * those values for an immediate-mode batch and the last element otherwise:
 * the hardware carries per vertex (nxdk_pgraph_tests CarryoverVertexSlots:
 * points drawn without a fog coordinate take earlier vertices' values), and
 * the last vertex is the nearest one value per batch can come to that
 * [guess at the vertex; the slots' round robin is not modelled]. Constant
 * writes are off: the batch made its own already. */
static void vsh_fog_carry_update(void)
{
    /* Only the slots oFog depends on are run, found once a program load: the
     * whole program for this one value, ~500 batches a frame in Maximum
     * Chase, was 0.4 ms of a 3.6 GHz core a frame. */
    float v[NV2A_VSH_INPUTS][4];
    uint32_t st = s_vsh.start;
    const uint8_t *slot;
    int n;

    if (!s_gpu.idx_count || s_vsh.ff_prog || !vsh_batch_active() || st >= NV2A_VSH_SLOTS)
        return;
    n = nv2a_vsh_fog_slice_at(&s_fog_slices, (const uint32_t (*)[4])s_vsh.prog, st, &slot);
    if (n <= 0)
        return;
    vsh_inputs(s_gpu.idx[s_gpu.idx_count - 1], v);
    nv2a_vsh_run_fog_slice((const uint32_t (*)[4])s_vsh.prog, slot, n, s_vsh.c,
                           (const float (*)[4])v, s_vsh.fog_carry);
}

/* After a batch from vertex arrays (DRAW_ARRAYS, ARRAY_ELEMENT, the inline
 * array): each array attribute's current value (SET_VERTEX_DATA*'s, which
 * an attribute without an array reads) becomes the batch's last element's,
 * as xemu's pgraph_update_inline_value [verified: hw golden Point_size
 * VSPointSize: an immediate-mode point after a vertex buffer of one point
 * takes that point's v6, 50 and then 2 px under POINT_PARAMS_ENABLE].
 * Immediate-mode batches set them themselves. */
static void vsh_inline_carry_update(void)
{
    uint32_t a, index;

    if (!s_gpu.idx_count || s_gpu.imm_count)
        return;
    index = s_gpu.idx[s_gpu.idx_count - 1];
    for (a = 0; a < NV_VERTEX_ATTRS; a++) {
        const VertexAttr *at = &s_gpu.attr[a];
        float v[4];
        if (at->size && at->stride && (s_gpu.inline_active || at->offset)
                && fetch_attr(at, index, v))
            memcpy(s_vsh.inl[a], v, sizeof v);
    }
}

static float vsh_fog_factor(float d)
{
    return nv2a_fog_factor(s_vsh.fog_enable, s_vsh.fog_mode,
                           s_vsh.fog_param[0], s_vsh.fog_param[1], d);
}

/* The surface clip at the stored size: the title's 1x clip times the
 * anti-aliasing factor of the current format. Recomputed on either clip and
 * on the format, which may come in any order. */
static void surface_clip_apply(void)
{
    uint32_t fx, fy;
    nv2a_aa_factor(s_gpu.format, &fx, &fy);
    s_gpu.clip_x = (s_clip_raw_h & 0xFFFFu) * fx;
    s_gpu.clip_w = ((s_clip_raw_h >> 16) & 0xFFFFu) * fx;
    s_gpu.clip_y = (s_clip_raw_v & 0xFFFFu) * fy;
    s_gpu.clip_h = ((s_clip_raw_v >> 16) & 0xFFFFu) * fy;
}

static float point_size_px(float opts);

static void vsh_transform(uint32_t index, XfVert *xv)
{
    float v[NV2A_VSH_INPUTS][4];
    Nv2aVshOut o;
    int k;

    vsh_inputs(index, v);
    nv2a_vsh_run_fog((const uint32_t (*)[4])s_vsh.prog, s_vsh.start, s_vsh.c,
                     s_vsh.cxt_write, (const float (*)[4])v, s_vsh.fog_carry, &o);
    s_vsh.verts_run++;
    xv->x = o.o[NV2A_VSH_O_POS][0];
    xv->y = o.o[NV2A_VSH_O_POS][1];
    xv->z = o.o[NV2A_VSH_O_POS][2];
    xv->w = o.o[NV2A_VSH_O_POS][3];
    /* oPos.w == 0 means a program that never divided by w (x, y, z are
     * already surface units): use w = 1, as the D3D11/Metal epilogues do and
     * as xemu's clampAwayZeroInf keeps such a vertex in front of the eye.
     * 1 rather than xemu's 2^-64: 1/w then cannot overflow the CPU LOD
     * quotient, and the triangle keeps the unit-w fast path.
     * +inf is the reciprocal of a pre-transformed vertex's 0 RHW (2D quads,
     * movies) and is drawn at w = 1 too (upstream b43e8db): left infinite it
     * failed the finite test below and the triangle was dropped. xemu clamps
     * it to 2^64, the same result when a triangle's corners share one w; the
     * GPU path clamps as xemu does (d3d8_vsh_glsl.c). */
    if (xv->w == 0.0f || (isinf(xv->w) && xv->w > 0.0f))
        xv->w = 1.0f;
    /* Screen x and y to 1/16 pixel, as the hardware's set-up takes them
     * (nv2a_snap16). */
    xv->x = nv2a_snap16(xv->x);
    xv->y = nv2a_snap16(xv->y);
    {   /* 1x pixels to the anti-aliased surface's stored size */
        uint32_t fx, fy;
        nv2a_aa_factor(s_gpu.format, &fx, &fy);
        xv->x *= (float)fx;
        xv->y *= (float)fy;
    }
    for (k = 0; k < 4; k++) {
        float c = o.o[NV2A_VSH_O_D0][k], s = o.o[NV2A_VSH_O_D1][k];
        float bc = o.o[NV2A_VSH_O_B0][k], bs = o.o[NV2A_VSH_O_B1][k];
        int t;
        xv->d0[k] = c < 0.0f ? 0.0f : c > 1.0f ? 1.0f : c;
        xv->d1[k] = s < 0.0f ? 0.0f : s > 1.0f ? 1.0f : s;
        xv->b0[k] = bc < 0.0f ? 0.0f : bc > 1.0f ? 1.0f : bc;
        xv->b1[k] = bs < 0.0f ? 0.0f : bs > 1.0f ? 1.0f : bs;
        for (t = 0; t < 4; t++)
            xv->t[t][k] = o.o[NV2A_VSH_O_T0 + t][k];
    }
    /* What xemu's vsh.c does after the program: vtxD1 is (0, 0, 0, 1) unless
     * specular is enabled, and then its alpha is 1 unless SET_LIGHT_CONTROL
     * asks for ALPHA_FROM_MATERIAL_SPECULAR (bit 17). oB1 the same [guess]. */
    if (!s_vsh.spec_enable) {
        xv->d1[0] = xv->d1[1] = xv->d1[2] = 0.0f;
        xv->d1[3] = 1.0f;
        xv->b1[0] = xv->b1[1] = xv->b1[2] = 0.0f;
        xv->b1[3] = 1.0f;
    } else if (!(s_vsh.light_ctl & (1u << 17))) {
        xv->d1[3] = 1.0f;
        xv->b1[3] = 1.0f;
    }
    xv->fog = nv2a_fog_dist_clamp(o.o[NV2A_VSH_O_FOG][0]);
    xv->psize = point_size_px(o.o[NV2A_VSH_O_PTS][0]);
    /* ok means usable: the program finished and the position is finite. A
     * vertex behind the eye (w <= 0) or far outside the surface is usable --
     * clip_tri cuts the triangle down to the part that is in front. */
    xv->ok = o.ok && isfinite(xv->x) && isfinite(xv->y) && isfinite(xv->z)
          && isfinite(xv->w);
    if (!xv->ok)
        s_vsh.verts_bad++;
}

/* Depth buffer: one float per pixel of the clip rectangle's extent, in [0,1].
 * A colour clear that also names Z resets it (see vsh_clear_depth). */
static float vsh_zmax(void)
{
    return nv2a_zmax_c0(s_gpu.format, s_vsh.control0);
}

/* A triangle's screen depth as a plane through its first vertex, in [0,1]
 * (z / zmax): z = z0 + lb * dzb + lc * dzc, lb and lc the barycentric
 * weights of b and c. This is xemu's form (hw/xbox/nv2a/pgraph/glsl/psh.c,
 * "zvalue = vtxPos0.z + (bc1*(vtxPos1.z - vtxPos0.z) + ...)") and it is exact
 * where the hardware's is: a triangle of constant depth gets that depth at
 * every pixel. The obvious la*za + lb*zb + lc*zc rounds three products and
 * lands an ulp off, and an ulp matters at the far plane. A 2D quad at
 * z = zmax (Burnout 3 draws its XMV movies so, LEQUAL against a depth
 * cleared to zmax) came out at 1.00000012 on a regular grid of pixels, which
 * failed the test and left the clear colour there: a lattice of black dots
 * over every movie. The NV2A compares integer depth, where both are 0xFFFFFF.
 * The divides (not a multiply by 1/zmax, which is 2^-24 in float and puts
 * zmax at 0.99999994) keep z0 the value nv2a_zclear_depth gives a clear of
 * the same depth. */
/* W-buffered (w): 1/w is linear on the screen, a plane through the farthest
 * vertex (x0, y0; its 1/w is the least, which a near one's would swamp) in
 * double, so that a decal and the surface under it, two
 * triangles of one plane, get the same depth whatever their corners and
 * the order of them (tools/hw_goldens/coplanar.py). The depth is w plus the
 * triangle's offset cut to the buffer's whole units, over zmax [verified:
 * hw_goldens wbuf_WBuf24D_*]; the 1/1024 is for a w that is a whole number,
 * which the two reciprocals may leave just under it. A float buffer
 * (fixed 0) keeps the fraction. */
typedef struct { float z0, dzb, dzc, off, zmax; int w, fixed; double q0, qx, qy, x0, y0; } ZPlane;
static int s_zr_w;                      /* zrange_setup: W-buffered */
static float s_wtri_off;                /* the triangle's slope offset, raw w (clip_tri_one) */
static int s_wtri_seg;                  /* a line or a point drawn as triangles: no slope (xf_seg) */

static void zplane_setup(const XfVert *a, const XfVert *b, const XfVert *c,
                         ZPlane *zp)
{
    float zmax = vsh_zmax();

    zp->w = s_zr_w;
    if (s_zr_w) {
        if (b->w > a->w && b->w >= c->w) {
            const XfVert *t = a; a = b; b = c; c = t;
        } else if (c->w > a->w) {
            const XfVert *t = a; a = c; c = b; b = t;
        }
        const double ex = (double)b->x - a->x, ey = (double)b->y - a->y;
        const double fx = (double)c->x - a->x, fy = (double)c->y - a->y;
        const double det = ex * fy - fx * ey;
        const double qa = 1.0 / a->w, qb = 1.0 / b->w - qa, qc = 1.0 / c->w - qa;
        zp->q0 = qa;
        zp->qx = det != 0.0 ? (qb * fy - qc * ey) / det : 0.0;
        zp->qy = det != 0.0 ? (qc * ex - qb * fx) / det : 0.0;
        zp->x0 = a->x;
        zp->y0 = a->y;
        zp->fixed = !(s_vsh.control0 & NV2A_CONTROL0_Z_FLOAT);
        zp->zmax = zmax;
        zp->off = s_vsh.poly_offset ? s_vsh.poly_bias + s_wtri_off : 0.0f;
        return;
    }
    zp->z0  = a->z / zmax;
    zp->dzb = (b->z - a->z) / zmax;
    zp->dzc = (c->z - a->z) / zmax;
    /* SET_POLY_OFFSET_FILL_ENABLE: the triangle's depth moved by
     * SCALE * max(|dz/dx|, |dz/dy|) + BIAS, in the buffer's units, as the GPU
     * paths do it (the bias in the vertex program's z, nv2a_vp_consts_fill
     * c[3]; the slope as Vulkan's depth bias; W-buffered above and
     * tri_rewrite_draw). The cpu path ignored both, so a shadow or
     * decal pass drawn with an offset fought the surface under it. Idea from
     * rtaranu, upstream #375 e2773485c (MIT); written here for the plane. */
    if (s_vsh.poly_offset) {
        float off = s_vsh.poly_bias / zmax;
        float ex = b->x - a->x, ey = b->y - a->y, fx = c->x - a->x, fy = c->y - a->y;
        float det = ex * fy - fx * ey;
        if (s_vsh.poly_factor != 0.0f && det != 0.0f) {
            float dzdx = (zp->dzb * fy - zp->dzc * ey) / det;
            float dzdy = (zp->dzc * ex - zp->dzb * fx) / det;
            dzdx = fabsf(dzdx);
            dzdy = fabsf(dzdy);
            off += s_vsh.poly_factor * (dzdx > dzdy ? dzdx : dzdy);
        }
        zp->z0 += off;
    }
}

/* The depth at a pixel's centre (px, py), whose weights of b and c are lb, lc. */
static inline float zplane_at(const ZPlane *zp, float px, float py, float lb, float lc)
{
    if (zp->w) {
        const double q = zp->q0 + (px - zp->x0) * zp->qx + (py - zp->y0) * zp->qy;
        double d = q > 0.0 ? 1.0 / q + zp->off : zp->zmax;
        if (!(d > 0.0))
            return 0.0f;
        if (d >= zp->zmax)
            return 1.0f;
        if (zp->fixed)
            d = (double)(uint32_t)(d + 0.0009765625);
        return (float)d / zp->zmax;
    }
    return zp->z0 + (lb * zp->dzb + lc * zp->dzc);
}

/* The clip range of the batch (zrange_setup): raw window units, and
 * whether it bounds w (W-buffered) rather than z, or is a clamp. */
static float s_zr_lo, s_zr_hi;
static int   s_zr_cull, s_zr_nearfar;
static int   s_zclamp;                  /* CLAMP with depth on: clamp per pixel */
static float s_zclamp_lo, s_zclamp_hi;  /* normalised (z / zmax) */
static uint64_t s_zr_nearfar_culled;

static void zrange_setup(void)
{
    const float zmax = vsh_zmax();
    s_zr_lo = s_vsh.clip_set ? s_vsh.clip_min : 0.0f;
    s_zr_hi = s_vsh.clip_set ? s_vsh.clip_max : zmax;
    s_zr_w = (s_vsh.control0 & (1u << 16)) && s_vsh.clip_max > 0.0f;
    s_zr_cull = ((s_vsh.zminmax >> 4) & 0xFu) == 0u;
    s_zr_nearfar = (s_vsh.zminmax & 1u) != 0u;
    s_zclamp = !s_zr_cull;
    s_zclamp_lo = s_zr_lo / zmax;
    s_zclamp_hi = s_zr_hi / zmax;
    if (s_zclamp_lo < 0.0f) s_zclamp_lo = 0.0f;
    if (s_zclamp_hi > 1.0f) s_zclamp_hi = 1.0f;
}

static inline float zclamp_px(float z)
{
    if (!s_zclamp)
        return z;
    return z < s_zclamp_lo ? s_zclamp_lo : z > s_zclamp_hi ? s_zclamp_hi : z;
}


/* One depth/stencil buffer per zeta offset and clip extent, picked by
 * zb_select (nv2a_zbuf_cache.h, which also says why one shared buffer is not
 * enough, and what the key leaves out). s_zbuf/s_sbuf/s_zbuf_w/s_zbuf_h name the live entry. */
static ZbCache  s_zbc;
static float   *s_zb_z[ZB_MAX];
static uint8_t *s_zb_s[ZB_MAX];
static int      s_zb_cur = -1;          /* the live entry's index */

/* Write-back to the guest's zeta surface. The rasteriser keeps depth as
 * normalised floats; the console's zeta memory holds Z16 / Z24S8 words
 * (fixed, or e4m12 / e8m16 under SET_CONTROL0's Z_FORMAT), which a title
 * may sample as a texture (shadow maps, Double-S.T.E.A.L 2's depth of
 * field) or 2D-blit. An entry a clear or a draw may have written is dirty,
 * with the surface it was written as; it goes out to guest memory only when
 * something reads guest memory over it -- a texture stage whose offset lies
 * in it (zeta_draw_sync), a blit source over it -- or before the entry is
 * dropped. Draws over a zeta nothing reads cost a flag. */
static struct {
    int      dirty;
    uint32_t base, w, h;                /* resolved offset; extent in pixels */
    uint32_t format, control0, pitch;   /* the surface as written */
    /* surfsync: the guest bytes under the entry as of the last time they
     * were known to be its own (its seed, its write-back), so a title that
     * rewrites them from the CPU is seen at the entry's next use. */
    struct nv2a_rt_own own;
    uint32_t own_base, own_bytes;
    int      reseed;                    /* its bytes won over a write-back: take them */
} s_zb_out[ZB_MAX];
static uint64_t s_zb_seeds, s_zb_reseeds;
static uint32_t s_zeta_pitch;           /* SET_SURFACE_PITCH bits 31:16 */
static uint64_t s_zb_flushes, s_zb_flush_px;

/* Where the CPU renderer reads and writes a zeta's bytes: RAM's 128 MB and
 * the contiguous window (a zeta the arena handed out resolves there, as its
 * colour targets do); RAM only with RECOMP_DEBUG=zeta_window=0. */
static int zb_span_ok(uint32_t base, uint32_t bytes)
{
    if (nv2a_zeta_window_on())
        return nv2a_zeta_span_ok(base, bytes);
    return (uint64_t)base + bytes <= 0x08000000u;
}

/* Entry k's depth (and Z24S8's stencil) into guest memory, as the hardware
 * stores it: rows at the zeta pitch, or Morton order on a swizzled surface
 * (nv2a_zeta_encode, shared with the GPU renderers). */
static void zeta_write_back(int k)
{
    const uint32_t fmt = s_zb_out[k].format, c0 = s_zb_out[k].control0;
    const uint32_t pitch = s_zb_out[k].pitch, w = s_zb_out[k].w, h = s_zb_out[k].h;
    const uint32_t bytes = nv2a_zeta_bytes(fmt, pitch, w, h);

    s_zb_out[k].dirty = 0;
    if (!s_zb_z[k] || !s_zb_s[k] || !s_zb_out[k].base)
        return;
    if (s_zb_out[k].own_bytes && s_zb_out[k].own_base == s_zb_out[k].base
            && nv2a_rt_own_stale(&s_zb_out[k].own, (const uint8_t *)xbox_GetMemoryOffset(),
                                 s_zb_out[k].own_base, s_zb_out[k].own_bytes, 1, s_gpu.flips)) {
        /* surfsync: the title rewrote the bytes since they were the
         * entry's (not drawn this flip): they win, as a GPU colour target's
         * (rt_drop_if_stale), and the entry takes them at its next use. */
        s_zb_out[k].reseed = 1;
        return;
    }
    if (!bytes || !zb_span_ok(s_zb_out[k].base, bytes)
            || surface_write_refused(s_zb_out[k].base, bytes, "write depth into"))
        return;
    nv2a_zeta_encode((uint8_t *)xbox_GetMemoryOffset() + s_zb_out[k].base, fmt, c0, pitch,
                     w, h, s_zb_z[k], s_zb_s[k]);
    s_zb_flushes++;
    s_zb_flush_px += (uint64_t)w * h;
    surf_mark_range(s_zb_out[k].base, s_zb_out[k].base + bytes);
    s_zb_out[k].own_base = s_zb_out[k].base;
    s_zb_out[k].own_bytes = bytes;
    nv2a_rt_own_reset(&s_zb_out[k].own, (const uint8_t *)xbox_GetMemoryOffset(),
                      s_zb_out[k].base, bytes, 1, s_gpu.flips);
}

/* Write back each dirty depth buffer whose zeta surface overlaps [lo, hi)
 * (resolved; hi <= lo: the byte at lo). */
static void zeta_flush_range(uint32_t lo, uint32_t hi)
{
    int k;
    if (hi <= lo)
        hi = lo + 1u;
    for (k = 0; k < ZB_MAX; k++) {
        const uint32_t f = s_zb_out[k].format;
        uint64_t zbytes;
        if (!s_zb_out[k].dirty)
            continue;
        zbytes = ((f >> 8) & 0xFu) == 2u
               ? ((uint64_t)1u << ((f >> 16) & 0x1Fu)) * (1u << ((f >> 24) & 0x1Fu)) * 4u
               : (uint64_t)s_zb_out[k].h * s_zb_out[k].pitch;
        if (lo < s_zb_out[k].base + zbytes && s_zb_out[k].base < hi)
            zeta_write_back(k);
    }
}

/* The live entry may be written from now on (a clear, or a draw with depth
 * or stencil on): it goes out as the surface is set now. */
static void zeta_mark_dirty(void)
{
    const int k = s_zb_cur;
    if (k < 0 || !s_vsh.zeta_offset)
        return;
    s_zb_out[k].dirty = 1;
    nv2a_rt_own_drawn(&s_zb_out[k].own, s_gpu.flips);
    s_zb_out[k].base = dma_resolve(s_vsh.zeta_offset);
    s_zb_out[k].w = s_zbuf_w;
    s_zb_out[k].h = s_zbuf_h;
    s_zb_out[k].format = s_gpu.format;
    s_zb_out[k].control0 = s_vsh.control0;
    s_zb_out[k].pitch = s_zeta_pitch ? s_zeta_pitch : s_gpu.pitch;
}

/* zb_select is about to drop a dirty entry for a key it does not hold (no
 * free slot): write it back first, so the guest keeps its depth. The same
 * choice as zb_select_n's: a hit, else an unused slot, else the LRU. */
static void zeta_flush_victim(uint32_t zeta, uint32_t w, uint32_t h)
{
    int k, lru = -1;
    for (k = 0; k < ZB_MAX; k++) {
        const ZbSlot *s = &s_zbc.slot[k];
        if (!s->used)
            return;
        if (s->zeta == zeta && s->w == w && s->h == h)
            return;
        if (lru < 0 || s->last_use < s_zbc.slot[lru].last_use)
            lru = k;
    }
    if (lru >= 0 && s_zb_out[lru].dirty)
        zeta_write_back(lru);
}

/* surfsync: a depth buffer is the title's zeta memory, as on the console.
 * A new entry takes its depths and stencils from the guest bytes under it
 * (a title that wrote depths there with the CPU or through a colour pass,
 * then binds them as zeta: OutRun 2's tyre smoke, rtaranu 5830e9b), once
 * any other entry over those bytes has written its own back; bytes that are
 * all zero are taken as never written and give the far plane, stencil 0, as
 * before [guess: a fresh allocation; the console would test against 0].
 * An entry whose bytes the title rewrote since they were last its own (not
 * drawn or cleared this flip: nv2a_rt_own) is seeded again (reseed). */
static void zeta_seed(int k, uint32_t w, uint32_t h, int reseed)
{
    const uint32_t base = s_vsh.zeta_offset ? dma_resolve(s_vsh.zeta_offset) : 0u;
    const uint32_t pitch = s_zeta_pitch ? s_zeta_pitch : s_gpu.pitch;
    const uint32_t bytes = base ? nv2a_zeta_bytes(s_gpu.format, pitch, w, h) : 0u;
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    int n;

    s_zb_out[k].own_base = 0;
    s_zb_out[k].own_bytes = 0;
    s_zb_out[k].reseed = 0;
    if (bytes && zb_span_ok(base, bytes)) {
        for (n = 0; n < ZB_MAX; n++) {
            uint32_t nb;
            if (n == k || !s_zb_out[n].dirty)
                continue;
            nb = nv2a_zeta_bytes(s_zb_out[n].format, s_zb_out[n].pitch, s_zb_out[n].w,
                                 s_zb_out[n].h);
            if (nb && base < s_zb_out[n].base + nb && s_zb_out[n].base < base + bytes)
                zeta_write_back(n);
        }
        s_zb_out[k].own_base = base;
        s_zb_out[k].own_bytes = bytes;
        nv2a_rt_own_reset(&s_zb_out[k].own, mem, base, bytes, 1, s_gpu.flips);
        if (reseed || !nv2a_zeta_blank(mem + base, bytes)) {
            nv2a_zeta_decode(mem + base, s_gpu.format, s_vsh.control0, pitch, w, h,
                             s_zb_z[k], s_zb_s[k]);
            if (reseed)
                s_zb_reseeds++;
            else
                s_zb_seeds++;
            s_zb_out[k].dirty = 0;
            return;
        }
    }
    {
        uint32_t i;
        for (i = 0; i < w * h; i++)
            s_zb_z[k][i] = 1.0f;
        memset(s_zb_s[k], 0, (size_t)w * h);
    }
}

/* Entry k's bytes rewritten by the title since they were its own, and the
 * entry not drawn or cleared this flip. */
static int zeta_own_stale(int k)
{
    if (!s_zb_out[k].own_bytes || !s_zb_z[k] || !s_zb_s[k]
            || s_zb_out[k].own_base != (s_vsh.zeta_offset ? dma_resolve(s_vsh.zeta_offset) : 0u))
        return 0;
    return nv2a_rt_own_stale(&s_zb_out[k].own, (const uint8_t *)xbox_GetMemoryOffset(),
                             s_zb_out[k].own_base, s_zb_out[k].own_bytes, 1, s_gpu.flips);
}

static int vsh_zbuf_ready(void)
{
    uint32_t w = s_gpu.clip_x + s_gpu.clip_w, h = s_gpu.clip_y + s_gpu.clip_h;
    ZbPick pk;

    if (!w || !h || w > 4096 || h > 4096)
        return 0;
    zeta_flush_victim(s_vsh.zeta_offset, w, h);
    pk = zb_select(&s_zbc, s_vsh.zeta_offset, w, h);
    if (pk.evicted && s_zbc.evictions == 1)
        fprintf(stderr, "[VSH] depth buffer cache full (%d zeta/extent keys): evicting"
                        " the least recently used; depth may be lost (#36)\n", ZB_MAX);
    if (pk.fresh || !s_zb_z[pk.index] || !s_zb_s[pk.index]) {
        free(s_zb_z[pk.index]);
        free(s_zb_s[pk.index]);
        s_zb_z[pk.index] = (float *)malloc((size_t)w * h * sizeof(float));
        s_zb_s[pk.index] = (uint8_t *)malloc((size_t)w * h);
        if (!s_zb_z[pk.index] || !s_zb_s[pk.index]) {
            free(s_zb_z[pk.index]); free(s_zb_s[pk.index]);
            s_zb_z[pk.index] = NULL; s_zb_s[pk.index] = NULL;
            s_zbc.slot[pk.index].used = 0;
            s_zbuf = NULL; s_sbuf = NULL; s_zbuf_w = s_zbuf_h = 0;
            s_zb_out[pk.index].dirty = 0;
            s_zb_cur = -1;
            return 0;
        }
        s_zb_out[pk.index].dirty = 0;
        zeta_seed(pk.index, w, h, 0);
    } else if (s_zb_out[pk.index].reseed || zeta_own_stale(pk.index)) {
        zeta_seed(pk.index, w, h, 1);
    }
    s_zbuf = s_zb_z[pk.index]; s_sbuf = s_zb_s[pk.index];
    s_zbuf_w = w; s_zbuf_h = h;
    s_zb_cur = pk.index;
    return 1;
}

/* The stencil test is live: enabled, and the zeta surface is Z24S8 (a Z16
 * surface has no stencil, and GL then passes every fragment untouched). */
static int vsh_stencil_ready(void)
{
    return s_vsh.stencil_enable && ((s_gpu.format >> 4) & 0xF) == 2
        && vsh_zbuf_ready();
}

static int stencil_pass(uint8_t stored)
{
    uint32_t m = s_vsh.stencil_rmask, r = s_vsh.stencil_ref & m, v = stored & m;
    uint32_t f = s_vsh.stencil_func;
    return nv2a_cmp_test_u(f <= NV2A_CMP_ALWAYS ? f : NV2A_CMP_ALWAYS, r, v);
}

static void stencil_apply(uint8_t *sp, uint32_t op)
{
    uint32_t v = *sp, n, sop = nv2a_stencil_op_from_gl(op);
    if (sop == NV2A_SOP_KEEP)
        return;                            /* KEEP, and anything unset */
    n = nv2a_stencil_op_apply(sop, v, s_vsh.stencil_ref);
    *sp = (uint8_t)((v & ~s_vsh.stencil_wmask) | (n & s_vsh.stencil_wmask));
}

/* ---- Coverage: the hardware's rules (nv2a_backend_common.h, "Kelvin's
 * rasterisation rules") --------------------------------------------------
 *
 * Which pixels a triangle covers is decided in fixed point, 1/256 pixel, so
 * the top-left rule sees exact ties: the vertices arrive snapped to 1/16
 * (nv2a_snap16), which is exact there, and the edge functions are exact
 * integers. Clipped vertices land on the 1/256 grid by rounding, as a GPU's
 * sub-pixel snap does. The float edge functions are kept for the weights.
 *
 * FixTri: edge i runs from vertex i to i + 1; a pixel (x, y) is in when
 * s * E_i - bias_i >= 0 for all three, s the winding and bias_i 1 for an
 * edge that does not own its pixels (not top, not left). */
typedef struct {
    int64_t x[3], y[3], dx[3], dy[3], bias[3];
    int     s;
} FixTri;

#define FIX_SUB   256
#define FIX_LIMIT 1048576.0f   /* |coordinate| in pixels the products fit */

static int fixtri_setup(FixTri *T, float ax, float ay, float bx, float by,
                        float cx, float cy)
{
    const float v[6] = { ax, ay, bx, by, cx, cy };
    int64_t q[6], area;
    int i;

    for (i = 0; i < 6; i++) {
        if (!(v[i] > -FIX_LIMIT && v[i] < FIX_LIMIT))
            return 0;
        q[i] = (int64_t)llrintf(v[i] * (float)FIX_SUB);
    }
    for (i = 0; i < 3; i++) {
        int j = (i + 1) % 3;
        T->x[i] = q[2 * i]; T->y[i] = q[2 * i + 1];
        T->dx[i] = q[2 * j] - q[2 * i];
        T->dy[i] = q[2 * j + 1] - q[2 * i + 1];
    }
    area = T->dx[0] * (T->y[2] - T->y[0]) - T->dy[0] * (T->x[2] - T->x[0]);
    if (!area)
        return 0;
    T->s = area > 0 ? 1 : -1;
    for (i = 0; i < 3; i++) {
        int64_t sdx = T->s * T->dx[i], sdy = T->s * T->dy[i];
        /* the inward normal is s * (-dy, dx): left (x > 0) or top */
        T->bias[i] = (sdy < 0 || (sdy == 0 && sdx > 0)) ? 0 : 1;
    }
    return 1;
}

/* s * E_i - bias_i at pixel (x, y). */
static inline int64_t fixtri_edge(const FixTri *T, int i, int x, int y)
{
    int64_t px = (int64_t)x * FIX_SUB + FIX_SUB / 2, py = (int64_t)y * FIX_SUB + FIX_SUB / 2;
    return T->s * (T->dx[i] * (py - T->y[i]) - T->dy[i] * (px - T->x[i])) - T->bias[i];
}

static inline int fixtri_in(const FixTri *T, int x, int y)
{
    return fixtri_edge(T, 0, x, y) >= 0 && fixtri_edge(T, 1, x, y) >= 0
        && fixtri_edge(T, 2, x, y) >= 0;
}

static inline int64_t div_floor64(int64_t a, int64_t b)   /* b > 0 */
{
    int64_t q = a / b;
    return (a % b != 0 && a < 0) ? q - 1 : q;
}

/* Columns of [lo, hi) in row y that T covers, as [*a, *b): each s * E_i is
 * linear in x, so the interval is exact. */
static void fixtri_row(const FixTri *T, int y, int lo, int hi, int *a, int *b)
{
    int64_t l = lo, h = hi;
    int i;
    for (i = 0; i < 3 && l < h; i++) {
        int64_t f0 = fixtri_edge(T, i, 0, y);          /* f(x) = f0 + k x */
        int64_t k = -T->s * T->dy[i] * FIX_SUB;
        if (k == 0) {
            if (f0 < 0)
                h = l;
        } else if (k > 0) {                            /* x >= ceil(-f0 / k) */
            int64_t m = -div_floor64(f0, k);
            if (m > l) l = m;
        } else {                                       /* x <= floor(f0 / -k) */
            int64_t m = div_floor64(f0, -k) + 1;
            if (m < h) h = m;
        }
    }
    if (l > h) l = h;
    *a = (int)l;
    *b = (int)h;
}

/* A line or point drawn as a quadrilateral larger than itself (two
 * triangles): the pixels it covers are the rule's (nv2a_line_covers, the
 * point's square), tested here on top of each triangle's own. Positions in
 * 1/16 pixels of the stored surface, lw in 1/8 pixels; kind 0: off. */
static struct {
    int     kind;                       /* 0 none, 1 line, 2 point */
    int64_t ax, ay, bx, by, lw;         /* line a -> b; point: centre a, side lw (1/16) */
} s_rprim;

#define RPRIM_MARGIN (1.0f / 32.0f)     /* the quad's room past the rule's edge */

static inline int64_t fix16(float v)
{
    return (int64_t)llrintf(v * 16.0f);
}

static inline int rprim_covers(int x, int y)
{
    int64_t cx = (int64_t)x * 16 + 8, cy = (int64_t)y * 16 + 8;
    if (s_rprim.kind == 1)
        return nv2a_line_covers(s_rprim.ax, s_rprim.ay, s_rprim.bx, s_rprim.by,
                                s_rprim.lw, cx, cy);
    /* a point: [p - side/2, p + side/2) on both axes (top-left) when the
     * side is a power of two, else [p - side/2, p + side/2]: a pixel centre
     * on the far edge is drawn too [verified: hw_goldens Point_size, sizes
     * 2, 4, 8, 16 and 32 px at x n + 0.5 cover side pixels, 6, 10, 12, 14,
     * 18.. px side + 1, as does 3 px at x 340.0 (338..341); as if the
     * square's edge test used 1 / side rounded down [guess at the why]] */
    {
        /* Not `far`: a macro in the Windows headers. */
        int64_t far_px = (s_rprim.lw & (s_rprim.lw - 1)) == 0 ? 0 : 1;
        return 2 * cx >= 2 * s_rprim.ax - s_rprim.lw && 2 * cx < 2 * s_rprim.ax + s_rprim.lw + far_px
            && 2 * cy >= 2 * s_rprim.ay - s_rprim.lw && 2 * cy < 2 * s_rprim.ay + s_rprim.lw + far_px;
    }
}

/* Half-space fill of a fixed-function screen-space triangle (raster_batch ->
 * raster_indexed). Barycentric edge functions rather than scanline slopes:
 * the same test decides both windings, so a title that emits clockwise
 * triangles is not lost to a wrong guess, and culling is the FRONT_FACE /
 * CULL_FACE test raster_tri_xf makes (area > 0 is clockwise as displayed,
 * y down) [verified: xemu gl/draw.c, the Front_face hardware goldens].
 * vcol, when given, is each vertex's colour as RGBA floats, interpolated
 * across the triangle when SHADE_MODE is smooth (anything but FLAT 0x1D00;
 * D3D's default is Gouraud) [verified: xemu glsl/geom.c smooth_shading];
 * NULL or FLAT draws argb.
 * The stencil test is the vertex-program path's (stencil_pass /
 * stencil_apply on the same private buffer): this path has no depth test,
 * so a passing fragment takes the ZPASS op [verified: GL order, xemu draws
 * every path through it; the Stencil_func hardware goldens]. The window
 * clip is tested per pixel when its box is not exact (nv2a_win_clip). */
static float clamp01(float x);

static void raster_tri_ff(const float a1[2], const float b1[2], const float c1[2],
                          const float (*vcol)[4], uint32_t argb, const float uv[3][2])
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = surface_bpp(), fx, fy;
    float area, a[2], b[2], c[2];
    int minx, maxx, miny, maxy, x, y, use_s;
    int textured = uv && s_gpu.tex.valid;
    struct nv2a_win_clip wc;
    const int stip = s_vsh.stipple_en != 0;   /* polygon stipple */
    FixTri ft;

    /* Screen-space positions are 1x pixels; an anti-aliased surface is
     * stored wider (nv2a_aa_factor). */
    nv2a_aa_factor(s_gpu.format, &fx, &fy);
    a[0] = a1[0] * (float)fx; a[1] = a1[1] * (float)fy;
    b[0] = b1[0] * (float)fx; b[1] = b1[1] * (float)fy;
    c[0] = c1[0] * (float)fx; c[1] = c1[1] * (float)fy;

    if (bpp != 4 && bpp != 2)
        return;
    if (s_vsh.shade_mode == 0x1D00u)
        vcol = NULL;

    area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0.0f || !fixtri_setup(&ft, a[0], a[1], b[0], b[1], c[0], c[1]))
        return;                            /* degenerate (or out of reach) */
    if (s_vsh.cull_enable) {
        int cw = area > 0.0f;
        int front = (s_vsh.front_face == 0x900) ? cw : !cw;
        if (recomp_env(RENV_PB_CULL_FLIP))
            front = !front;
        if ((s_vsh.cull_face == 0x405 && !front)
         || (s_vsh.cull_face == 0x404 && front)
         || s_vsh.cull_face == 0x408) {
            s_vsh.tris_culled++;
            return;
        }
    }

    /* Where this batch writes. The same check the per-pixel path made, made
     * once: a surface address landing on the title's own image is no safer
     * one pixel at a time than 4.9 MB at once. */
    if (!surface_begin_batch(mem))
        return;
    use_s = vsh_stencil_ready();

    minx = (int)floorf(fminf(a[0], fminf(b[0], c[0])));
    maxx = (int)ceilf (fmaxf(a[0], fmaxf(b[0], c[0])));
    miny = (int)floorf(fminf(a[1], fminf(b[1], c[1])));
    maxy = (int)ceilf (fmaxf(a[1], fmaxf(b[1], c[1])));

    {   /* the surface clip and the window clip's box (nv2a_draw_rect_wc) */
        uint32_t dr[4];
        if (!nv2a_draw_rect_wc(&s_gpu, dr, &wc)) {
            dr[0] = dr[1] = 0; dr[2] = dr[3] = 0;
        }
        if (minx < (int)dr[0]) minx = (int)dr[0];
        if (miny < (int)dr[1]) miny = (int)dr[1];
        if (maxx > (int)dr[2]) maxx = (int)dr[2];
        if (maxy > (int)dr[3]) maxy = (int)dr[3];
    }
    if (minx >= maxx || miny >= maxy) {
        s_gpu.tris_skipped_offscreen++;
        return;
    }

    for (y = miny; y < maxy; y++) {
        for (x = minx; x < maxx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = (b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0]);
            float w1 = (c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0]);
            float w2 = (a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0]);
            uint8_t *sp = NULL;
            uint32_t out = argb;
            if (!fixtri_in(&ft, x, y) || (s_rprim.kind && !rprim_covers(x, y)))
                continue;
            if (wc.mode && !nv2a_win_clip_pass(&wc, (uint32_t)x, (uint32_t)y))
                continue;
            if (stip && !nv2a_stipple_pass(s_vsh.stipple, (uint32_t)x, (uint32_t)y))
                continue;
            if (use_s) {
                sp = &s_sbuf[(size_t)y * s_zbuf_w + (size_t)x];
                if (!stencil_pass(*sp)) {
                    stencil_apply(sp, s_vsh.stencil_op[0]);
                    continue;
                }
                stencil_apply(sp, s_vsh.stencil_op[2]);
            }
            if (vcol) {
                /* w1 is the area opposite a, w2 opposite b, w0 opposite c. */
                float la = w1 / area, lb = w2 / area, lc = w0 / area, col[4];
                int k;
                for (k = 0; k < 4; k++)
                    col[k] = la * vcol[0][k] + lb * vcol[1][k] + lc * vcol[2][k];
                out = ((uint32_t)(clamp01(col[3]) * 255.0f + 0.5f) << 24)
                    | ((uint32_t)(clamp01(col[0]) * 255.0f + 0.5f) << 16)
                    | ((uint32_t)(clamp01(col[1]) * 255.0f + 0.5f) <<  8)
                    |  (uint32_t)(clamp01(col[2]) * 255.0f + 0.5f);
            }
            if (textured) {
                /* Barycentric, straight from the edge functions already
                 * computed: w1 is the area opposite a, w2 opposite b, w0
                 * opposite c, and the three sum to the whole triangle.
                 *
                 * No perspective divide. These are screen-space vertices with
                 * no w to divide by -- which is exactly the case a full-screen
                 * pass is, and the only case that reaches here. */
                uint32_t texel;
                float su = (w1 * uv[0][0] + w2 * uv[1][0] + w0 * uv[2][0]) / area;
                float sv = (w1 * uv[0][1] + w2 * uv[1][1] + w0 * uv[2][1]) / area;
                if (su < 0.0f) su = 0.0f;
                if (sv < 0.0f) sv = 0.0f;
                if (sample_texture((uint32_t)su, (uint32_t)sv, &texel)) {
                    /* CONTROL0's conversion, as raster_tri_xf (nv2a_csc_mode) */
                    put_pixel(mem, bpp, x, y, nv2a_csc_argb(nv2a_csc_mode(s_vsh.control0), texel));
                    continue;
                }
            }
            put_pixel(mem, bpp, x, y, nv2a_csc_argb(nv2a_csc_mode(s_vsh.control0), out));
        }
    }
    s_gpu.tris_drawn++;
    s_gpu.drawn_offset = s_gpu.color_offset;
    surf_mark_written();
}

/* Stencil, then depth, for one fragment before it is shaded, in GL's order:
 * a stencil failure applies the fail op and skips the depth test, a depth
 * failure applies the zfail op. 0: shade it. 1: discarded. 2: failed, but the
 * alpha test runs first (a fragment it kills touches no stencil), so shade
 * it and apply *op if it survives. */
static int depth_pass(float z, float stored);

static int zs_early(int use_s, int use_z, float z, const float *zp,
                    const uint8_t *sp, uint32_t *op)
{
    if (use_s && !stencil_pass(*sp))
        *op = s_vsh.stencil_op[0];
    else if (use_z && !depth_pass(z, *zp)) {
        if (t_cnt) t_cnt->z_rejected++; else s_vsh.z_rejected++;
        if (!use_s)
            return 1;
        *op = s_vsh.stencil_op[1];
    } else
        return 0;
    if (s_vsh.atest_enable)
        return 2;
    stencil_apply((uint8_t *)sp, *op);
    return 1;
}

static void vsh_clear_depth(uint32_t param)
{
    float z;
    uint32_t i;

    s_vsh.clears_seen++;
    if (recomp_env(RENV_VSH_ZLOG) && s_vsh.batches_prog < 1200)
        fprintf(stderr, "  [ZLOG] clear 0x%X colour 0x%X zeta 0x%X zclear 0x%X\n",
                param, s_gpu.color_offset, s_vsh.zeta_offset, s_vsh.zclear);
    if (!(param & 3u) || !vsh_zbuf_ready())
        return;
    zeta_mark_dirty();
    if (param & 2u)                        /* stencil: the value's low byte */
        memset(s_sbuf, (int)(s_vsh.zclear & 0xFFu), (size_t)s_zbuf_w * s_zbuf_h);
    if (!(param & 1u))
        return;
    s_vsh.zclears++;
    s_vsh.zclear_color_off = s_gpu.color_offset;
    s_vsh.zclear_zeta_off = s_vsh.zeta_offset;
    s_vsh.zclear_batch = s_vsh.batches_prog;
    z = nv2a_zclear_depth_c0(s_gpu.format, s_vsh.control0, s_vsh.zclear);
    for (i = 0; i < s_zbuf_w * s_zbuf_h; i++)
        s_zbuf[i] = z;
}

static int depth_pass(float z, float stored)
{
    return nv2a_cmp_test_f(nv2a_cmp_from_gl(s_vsh.depth_func), z, stored);
}

static int wrap_signed(int c, uint32_t size, uint32_t mode)
{
    if (!size)
        return 0;
    if (mode == 1) {                       /* wrap */
        int m = c % (int)size;
        return m < 0 ? m + (int)size : m;
    }
    if (mode == 2) {                       /* mirror: every other repeat flipped */
        int p = 2 * (int)size, m = c % p;  /* [verified: hw golden TextureWrapMode
                                            * CylinderWrapping, V MIRROR over 0.5 .. 1.5] */
        if (m < 0) m += p;
        return m >= (int)size ? p - 1 - m : m;
    }
    if (c < 0) return 0;
    return c >= (int)size ? (int)size - 1 : c;
}

/* ---- Raster timing (RECOMP_FLIP_LOG) ------------------------------------
 *
 * Where the CPU rasteriser's time goes, per flip: the whole of raster_batch,
 * and inside it the vertex transform, per-batch stage and combiner setup, and
 * texture decode into the RECOMP_PB_FAST cache. What is left is the pixel
 * loop. Read and reset by the RECOMP_FLIP_LOG line. Timestamps are taken per
 * batch and per cache tile, never per pixel. */
#if defined(_WIN32)
static uint64_t rt_now(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#else
static uint64_t rt_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#endif
static struct {
    uint64_t total, xform, setup, tex;   /* ns since the last flip line */
    uint32_t yuv_batches;                /* batches sampling a YUY2/UYVY stage 0 */
} s_rt;

/* Walker timing (RECOMP_FLIP_LOG, the [PB-PERF] line): host time spent in
 * nv2a_pb_scan (the walk, decode and every backend hook it calls) and, inside
 * that, in the backend's on_draw, per flip. nv2a_pb_scan.c brackets each scan
 * with nv2a_pb_perf_scan_begin/end; the line is printed and reset at the flip,
 * which arrives inside a scan, so the open scan is counted up to that point. */
static struct {
    uint64_t scan, draw, flip, scan_t0, flip_t0;
    uint32_t methods, batches;
    /* Never reset by the flip line: RECOMP_TRACE=pacing's executor split. */
    uint64_t scan_all, draw_all, flip_all;
} s_perf;

/* RECOMP_TRACE=pb_cpu: what the executor's thread (nv2a-ack) costs in CPU,
 * not wall time, once a second: the [PB-CPU] line. The thread's CPU clock
 * is read at each walk's start and end (two reads a walk: a syscall on
 * Linux, ~0.2 us) and around the vblank hold, so the line can say
 *
 *   all    the thread's CPU in the second;
 *   walk   inside nv2a_pb_scan (decode, the backend's draws and present),
 *          less the hold: the push buffer's own cost;
 *   hold   inside FLIP_STALL's wait for the vblank (flip pacing: a sleep
 *          costs nothing here, a spin -- present.spin_lead, hr_spin -- does);
 *   idle   the rest: the ack loop between walks, its ~50 us polls or, with
 *          pb_wake, its sleeps; the register acks and mirrors each tick.
 *
 * per flip, and walk ns per push-buffer word (every word the walker reads:
 * headers, parameters, jumps), the number the decode and Vulkan-side work
 * is to be judged by. Draw and present are wall times (the [PB-PERF]
 * split), CPU would need two clock reads a draw. On Windows and Wine the
 * thread clock moves in 15.6 ms steps: the second's totals are right on
 * average, a single walk's are not. */
static int s_cpu_on = -1;
static struct {
    uint64_t walk, hold, walk_t0;
} s_cpu;

static int pb_cpu_on(void)
{
    if (s_cpu_on < 0)
        s_cpu_on = recomp_env_on(RENV_PB_CPU_TRACE);
    return s_cpu_on;
}

/* RECOMP_TRACE=timeline (timeline_trace.h): the walk being timed (0: none,
 * or the trace is off) and the end of the last, on the host clock. */
static uint64_t s_tl_walk0, s_tl_idle0;

uint64_t nv2a_pb_now_ns(void) { return rt_now(); }
void nv2a_pb_perf_scan_begin(void)
{
    s_perf.scan_t0 = rt_now();
    if (pb_cpu_on())
        s_cpu.walk_t0 = xbox_ThreadCpuNs();
    s_tl_walk0 = xbox_TlNow();
    if (s_tl_walk0 && s_tl_idle0)
        xbox_TlSpan("idle", s_tl_idle0, s_tl_walk0, 0);
}
void nv2a_pb_perf_scan_end(void)
{
    uint64_t now = rt_now();
    s_perf.scan += now - s_perf.scan_t0;
    s_perf.scan_all += now - s_perf.scan_t0;
    s_perf.scan_t0 = now;
    if (s_cpu_on > 0 && s_cpu.walk_t0) {
        s_cpu.walk += xbox_ThreadCpuNs() - s_cpu.walk_t0;
        s_cpu.walk_t0 = 0;
    }
    if (s_tl_walk0) {
        s_tl_idle0 = xbox_HostNowNs();
        xbox_TlSpan("walk", s_tl_walk0, s_tl_idle0, s_gpu.flips);
        s_tl_walk0 = 0;
    }
}

/* The [PB-CPU] line, from the ack loop's every pass (on its thread: the
 * clock read is the caller's). One load when the trace is off. */
void nv2a_pb_cpu_tick(void)
{
    static uint64_t w0, c0, walk0, hold0, words0, draw0, pres0;
    static uint32_t flips0;
    extern uint64_t nv2a_pb_scan_words(void);
    extern int xbox_Nv2aWakeStats(char *buf, size_t n);
    uint64_t now, c, wall, all, walk, hold, words, draw, pres;
    uint32_t flips;
    double per;
    char wake[160];

    if (!pb_cpu_on())
        return;
    now = rt_now();
    if (w0 && now - w0 < 1000000000ull)
        return;
    c = xbox_ThreadCpuNs();
    if (!w0) {
        fprintf(stderr, "[PB-CPU] the executor thread's CPU time once a second"
                " (RECOMP_TRACE=pb_cpu)\n");
        goto reset;
    }
    wall = now - w0;
    all = c - c0;
    hold = s_cpu.hold - hold0;
    walk = s_cpu.walk - walk0;
    walk = walk > hold ? walk - hold : 0;
    words = nv2a_pb_scan_words() - words0;
    flips = s_gpu.flips - flips0;
    draw = s_perf.draw_all - draw0;
    pres = s_perf.flip_all - pres0;
    per = 1e6 * (flips ? flips : 1u);
    fprintf(stderr, "[PB-CPU] %.2f s, %u flips: cpu %.1f ms (%.1f%% of a core) = walk %.1f"
            " + hold %.1f + idle %.1f",
            wall / 1e9, flips, all / 1e6, wall ? 100.0 * (double)all / (double)wall : 0.0,
            walk / 1e6, hold / 1e6, (double)(int64_t)(all - walk - hold) / 1e6);
    if (flips)
        fprintf(stderr, "; a flip: cpu %.2f ms, walk %.2f (wall: draw %.2f, present %.2f)",
                all / per, walk / per, draw / per, pres / per);
    fprintf(stderr, "; %llu words, walk %.1f ns a word (all %.1f)",
            (unsigned long long)words,
            words ? (double)walk / (double)words : 0.0,
            words ? (double)all / (double)words : 0.0);
    if (xbox_Nv2aWakeStats(wake, sizeof wake))
        fprintf(stderr, "; %s", wake);
    fprintf(stderr, "\n");
reset:
    w0 = now;
    c0 = c;
    walk0 = s_cpu.walk;
    hold0 = s_cpu.hold;
    words0 = nv2a_pb_scan_words();
    flips0 = s_gpu.flips;
    draw0 = s_perf.draw_all;
    pres0 = s_perf.flip_all;
}

/* RECOMP_TRACE=pb_split=<file>[:<n>] (nv2a_pb_split.h, BO-282.12): the
 * walker's and the Vulkan backend's counters, one line a flip, written here
 * where the frametime trace takes the executor's totals, so a line's flip is
 * ft.csv's. Times are the sampled ticks as microseconds, unscaled: the
 * analysis scales a class by its headers over its timed headers. */
static FILE *s_split_out;
static uint64_t s_split_tick0, s_split_ns0;

static const char *const s_split_cls[PBS_N] = {
    "state", "xconst", "xprog", "xff", "comb", "tex", "vfmt", "index", "inline", "begin",
    "imm", "surf", "clear", "sync", "flip", "other"
};
static const char *const s_split_kind[PBD_N] = { "array", "inline", "imm" };
static const char *const s_split_vk[VKS_N] = {
    "vs", "surface", "stages", "fs", "prim", "vpc", "tex", "hdrz", "ubo", "gather",
    "tset", "enc", "pso", "cmd"
};
static const char *const s_split_vkx[VKX_N] = { "texbind", "cube", "rttex", "sampler" };

void nv2a_split_flip(uint32_t flip)
{
    static int tried;
    struct nv2a_split *s = nv2a_split, keep;
    uint64_t tick, ns;
    double us;
    int i;

    if (!tried) {
        const char *e = recomp_env(RENV_PB_SPLIT);
        char path[1024];
        const char *colon;
        unsigned rate = 4;
        tried = 1;
        if (!e || !*e || !strcmp(e, "0") || !strcmp(e, "1"))
            return;
        snprintf(path, sizeof path, "%s", e);
        colon = strrchr(e, ':');
        if (colon && colon[1] >= '0' && colon[1] <= '9' && !strchr(colon, '/')
                && !strchr(colon, '\\')) {
            rate = (unsigned)atoi(colon + 1);
            path[colon - e] = 0;
        }
        s_split_out = fopen(path, "w");
        s = (struct nv2a_split *)calloc(1, sizeof *s);
        if (!s_split_out || !s) {
            fprintf(stderr, "  [GPU] pb_split: cannot write %s\n", path);
            free(s);
            return;
        }
        s->rate = rate ? rate : 1;
        s->rng = 0x9E3779B9u;
        s_split_tick0 = nv2a_split_tick();
        s_split_ns0 = rt_now();
        fprintf(s_split_out, "flip,t_ms,ns_per_tick,rate");
        for (i = 0; i < PBS_N; i++)
            fprintf(s_split_out, ",h_%s,w_%s,ht_%s,us_%s", s_split_cls[i], s_split_cls[i],
                    s_split_cls[i], s_split_cls[i]);
        fprintf(s_split_out, ",draws,draws_timed");
        for (i = 0; i < VKS_N; i++)
            fprintf(s_split_out, ",vk_%s_us", s_split_vk[i]);
        for (i = 0; i < VKX_N; i++)
            fprintf(s_split_out, ",x_%s_n,x_%s_us", s_split_vkx[i], s_split_vkx[i]);
        for (i = 0; i < PBD_N; i++)
            fprintf(s_split_out, ",d_%s,v_%s,d_%s_us", s_split_kind[i], s_split_kind[i],
                    s_split_kind[i]);
        fprintf(s_split_out, ",rehash,rehash_kb,rehash_us,up,up_new,up_kb,up_us,own,own_kb,"
                "own_us,cube_copies,syncs,sync_us\n");
        fprintf(stderr, "  [GPU] pb_split: one line per flip into %s, 1 in %u timed\n",
                path, s->rate);
        nv2a_split = s;
        return;             /* the first line is the next flip's */
    }
    if (!s)
        return;
    tick = nv2a_split_tick();
    ns = rt_now();
    us = tick > s_split_tick0 ? (double)(ns - s_split_ns0) / (double)(tick - s_split_tick0) / 1e3
                              : 0.0;
    fprintf(s_split_out, "%u,%.3f,%.6f,%u", flip, ns / 1e6, us * 1e3, s->rate);
    for (i = 0; i < PBS_N; i++)
        fprintf(s_split_out, ",%u,%u,%u,%.1f", s->hdr[i], s->words[i], s->hdr_timed[i],
                (double)s->hdr_ticks[i] * us);
    fprintf(s_split_out, ",%u,%u", s->draws, s->draws_timed);
    for (i = 0; i < VKS_N; i++)
        fprintf(s_split_out, ",%.1f", (double)s->vk_ticks[i] * us);
    for (i = 0; i < VKX_N; i++)
        fprintf(s_split_out, ",%u,%.1f", s->vkx_calls[i], (double)s->vkx_ticks[i] * us);
    for (i = 0; i < PBD_N; i++)
        fprintf(s_split_out, ",%u,%u,%.1f", s->kd[i], s->kv[i], (double)s->kd_ns[i] / 1e3);
    fprintf(s_split_out, ",%u,%u,%.1f,%u,%u,%u,%.1f,%u,%u,%.1f,%u,%u,%.1f\n", s->rehash,
            s->rehash_kb, (double)s->rehash_ticks * us, s->up, s->up_new, s->up_kb,
            (double)s->up_ticks * us, s->own_hash, s->own_kb, (double)s->own_ticks * us,
            s->cube_copies, s->syncs, (double)s->sync_ticks * us);
    if ((flip & 63u) == 0)
        fflush(s_split_out);
    /* The open header (FLIP_STALL's, now) and the sampler carry over. */
    keep = *s;
    memset(s, 0, sizeof *s);
    s->rate = keep.rate;
    s->rng = keep.rng;
    s->open_t0 = keep.open_t0;
    s->open_cls = keep.open_cls;
    s->draw_t = keep.draw_t;
}

/* ---- Texture stages and register combiners ----------------------------
 *
 * Per batch, each of the four stages is decoded from the texture registers
 * the title last wrote (s_tex_reg), and given a texture-shader mode from
 * SET_SHADER_STAGE_PROGRAM. Per pixel, the stages are sampled into T0..T3 and
 * the general combiners then the final combiner run on them, after xemu's
 * psh.c. That is what decides whether a texel is modulated by oD0, added to
 * it, ignored, or used only for its alpha -- which a fixed MODULATE got wrong
 * for every intro batch whose oD0 is zero.
 *
 * Each stage samples nearest or bilinear (SET_TEXTURE_FILTER), with mips
 * (stage_sample_mip); cube maps by face; a swizzled volume under PROJECT3D
 * at (s, t, r) / q, nearest or trilinear (sample_volume_live). Modes with no
 * sampler of their own read the texture as 2D at (s, t); the report counts
 * them. */
static Texture s_stage_tex[4];
static int     s_stage_mode[4];         /* 0 none, 1 2D, 4 pass-through, other */
static int     s_stage_shadow[4];       /* a shadow buffer: nv2a_tex_depth_kind */
static uint32_t s_stage_zv_level[4];    /* a cube map's level for the zero direction */
static int     s_stage_zv_lin[4];       /* and its MIN filter's tent */
static int     s_stage_shadow_ref[4];   /* and PROJECT3D: r / q is the reference */
static float   s_stage_scale[4][3];     /* normalised -> texels, s t p */
static uint32_t s_stage_depth[4];       /* a volume's stored depth */
static uint32_t s_stage_addr_p[4];      /* and its p (r) address mode */
static int     s_stage_volume[4];       /* dims 3, PROJECT3D, not cube */
static int     s_stage_tent[4];         /* bilinear: SET_TEXTURE_FILTER asks TENT */

/* Mip selection, per stage (stage_lod). A stage mipmaps when its texture
 * has more than one level (nv2a_stage_decode with NV2A_STAGE_MIPS, as the
 * GPU paths count them) and MIN asks for a mip mode; it is never a cube
 * map or a volume. Level 0 of such a stage is the same texture
 * s_stage_tex holds. */
#define MIP_MAX_LEVELS 16
typedef struct {
    int      mip;                       /* 0 off, 1 nearest level, 2 blend two */
    int      sel;                       /* no mips, but MIN and MAG differ: the LOD picks */
    int      mag_lin, min_lin;          /* bilinear within a level */
    uint32_t levels;
    float    lod_min, lod_max, bias;
    uint32_t off[MIP_MAX_LEVELS];       /* byte offset of each level */
} StageMip;
static StageMip s_stage_mip[4];
static uint32_t s_stage_aniso[4];       /* the most an anisotropic filter stretches, 1 none */

/* The screen-space derivatives a triangle's pixels need for their LOD
 * (lod_tri_setup): for each mipmapped stage, those of the perspective
 * numerators of s, t and q (tc[3]) and of their shared denominator. */
typedef struct {
    int   on;                           /* some stage mipmaps */
    float qx, qy;                       /* d(sum la/w)/dx, /dy */
    float nx[4][4], ny[4][4];           /* d(sum la*t[k]/w)/dx, /dy, k = s,t,q,r */
} LodTri;

/* RECOMP_TEX_LOG=1: every distinct texture a program-mode batch samples,
 * per stage, with the raw format word decoded (dimensionality, cube map, mip
 * levels, log2 sizes), the pitch and image rect, whether the format is
 * swizzled, and whether sample_tex can decode it at all. A line on first
 * sight and the table, with batch counts, in the report. */
#define TEX_LOG_MAX 1024
static struct {
    uint32_t offset, fmtw, ctl1, rect, width, height, pitch, color;
    uint32_t stages, batches;
    int      decodes;
} s_tex_log[TEX_LOG_MAX];
static int s_tex_log_count;
static uint32_t s_tex_log_overflow;

static int tex_log_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_TEX_LOG);
        on = e && e[0] && e[0] != '0';
    }
    return on;
}

static int sample_tex(const Texture *t, uint32_t u, uint32_t v, uint32_t *argb);

static void tex_log_line(const char *tag, int i)
{
    uint32_t f = s_tex_log[i].fmtw;
    fprintf(stderr, "  [TEXLOG] %s 0x%08X fmt 0x%02X %s %ux%u pitch %u"
                    " (fmtword 0x%08X: dim %u cube %u mips %u log2 %u,%u,%u dma %u;"
                    " ctl1 0x%08X rect 0x%08X) stages 0x%X decode %s batches %u\n",
            tag, s_tex_log[i].offset, s_tex_log[i].color,
            d3d8_format_dxt_block_bytes(s_tex_log[i].color) ? "dxt"
                : d3d8_format_is_swizzled(s_tex_log[i].color) ? "swz" : "lin",
            s_tex_log[i].width, s_tex_log[i].height, s_tex_log[i].pitch, f,
            (f >> 4) & 0xF, (f >> 2) & 1, (f >> 16) & 0xF, (f >> 20) & 0xF,
            (f >> 24) & 0xF, (f >> 28) & 0xF, f & 3, s_tex_log[i].ctl1,
            s_tex_log[i].rect, s_tex_log[i].stages,
            s_tex_log[i].decodes ? "ok" : "UNHANDLED", s_tex_log[i].batches);
}

static void tex_log_note(int stage, const Texture *t, uint32_t fmtw,
                         uint32_t ctl1, uint32_t rect)
{
    int i;
    uint32_t dummy;
    if (!tex_log_on())
        return;
    if (nv2a_tex_size_from_format(t->color)) {
        /* A swizzled or compressed texture has no pitch or image rect; the
         * registers keep whatever a linear one last left there. */
        ctl1 = rect = 0;
    }
    for (i = 0; i < s_tex_log_count; i++)
        if (s_tex_log[i].offset == t->offset && s_tex_log[i].fmtw == fmtw
                && s_tex_log[i].ctl1 == ctl1
                && s_tex_log[i].width == t->width
                && s_tex_log[i].height == t->height) {
            s_tex_log[i].batches++;
            s_tex_log[i].stages |= 1u << stage;
            return;
        }
    if (s_tex_log_count >= TEX_LOG_MAX) {
        s_tex_log_overflow++;
        return;
    }
    i = s_tex_log_count++;
    s_tex_log[i].offset = t->offset; s_tex_log[i].fmtw = fmtw;
    s_tex_log[i].ctl1 = ctl1; s_tex_log[i].rect = rect;
    s_tex_log[i].width = t->width; s_tex_log[i].height = t->height;
    s_tex_log[i].pitch = ctl1 >> 16; s_tex_log[i].color = t->color;
    s_tex_log[i].stages = 1u << stage; s_tex_log[i].batches = 1;
    s_tex_log[i].decodes = t->valid && sample_tex(t, 0, 0, &dummy);
    tex_log_line("new", i);
}

/* And the render targets program-mode batches draw into, the same way:
 * offset, SET_SURFACE_FORMAT, pitch and clip, with the bytes per pixel the
 * rasteriser derives from them (pitch / clip width) beside the one the format
 * names. */
#define SURF_LOG_MAX 64
static struct { uint32_t offset, format, pitch, cx, cy, cw, ch, batches; } s_surf_log[SURF_LOG_MAX];
static int s_surf_log_count;

static uint32_t surface_bpp(void);

static uint32_t surf_fmt_bpp(uint32_t format)
{
    switch (format & 0xF) {
    case 0x1: case 0x2: case 0x3: return 2;    /* X1R5G5B5 x2, R5G6B5 */
    case 0x4: case 0x5: case 0x6: case 0x7:
    case 0x8: case 0xC: return 4;              /* X8R8G8B8 x2, X1A7.., A8R8G8B8, A8B8G8R8 */
    case 0x9: return 1;                        /* B8 */
    case 0xA: case 0xB: return 2;              /* G8B8 */
    default:  return 0;
    }
}

static void surf_log_line(const char *tag, int i)
{
    uint32_t f = s_surf_log[i].format;
    fprintf(stderr, "  [SURFLOG] %s 0x%08X fmt 0x%08X (colour %u zeta %u type %u aa %u"
                    " log2 %ux%u) pitch %u clip %ux%u+%u+%u -> bpp %u by pitch,"
                    " %u by format; batches %u\n", tag,
            s_surf_log[i].offset, f, f & 0xF, (f >> 4) & 0xF, (f >> 8) & 0xF,
            (f >> 12) & 0xF, (f >> 16) & 0xFF, (f >> 24) & 0xFF,
            s_surf_log[i].pitch, s_surf_log[i].cw, s_surf_log[i].ch,
            s_surf_log[i].cx, s_surf_log[i].cy,
            s_surf_log[i].cw ? s_surf_log[i].pitch / s_surf_log[i].cw : 0,
            surf_fmt_bpp(f), s_surf_log[i].batches);
}

static void surf_log_note(void)
{
    int i;
    if (!tex_log_on())
        return;
    for (i = 0; i < s_surf_log_count; i++)
        if (s_surf_log[i].offset == s_gpu.color_offset
                && s_surf_log[i].format == s_gpu.format
                && s_surf_log[i].pitch == s_gpu.pitch
                && s_surf_log[i].cx == s_gpu.clip_x && s_surf_log[i].cy == s_gpu.clip_y
                && s_surf_log[i].cw == s_gpu.clip_w && s_surf_log[i].ch == s_gpu.clip_h) {
            s_surf_log[i].batches++;
            return;
        }
    if (s_surf_log_count >= SURF_LOG_MAX)
        return;
    i = s_surf_log_count++;
    s_surf_log[i].offset = s_gpu.color_offset; s_surf_log[i].format = s_gpu.format;
    s_surf_log[i].pitch = s_gpu.pitch;
    s_surf_log[i].cx = s_gpu.clip_x; s_surf_log[i].cy = s_gpu.clip_y;
    s_surf_log[i].cw = s_gpu.clip_w; s_surf_log[i].ch = s_gpu.clip_h;
    s_surf_log[i].batches = 1;
    surf_log_line("new", i);
}

static void tex_log_report(void)
{
    int i, k;
    if (!tex_log_on())
        return;
    for (i = 0; i < s_surf_log_count; i++)
        surf_log_line("surf", i);
    fprintf(stderr, "[TEXLOG] %d distinct textures sampled by program-mode"
                    " batches%s\n", s_tex_log_count,
            s_tex_log_overflow ? " (table full, more not listed)" : "");
    /* Per format: how many textures and batches, and whether it decodes.
     * RECOMP_TEX_LOG=2 lists every texture as well. */
    for (k = 0; k < 256; k++) {
        uint32_t ntex = 0, nb = 0, bad = 0;
        for (i = 0; i < s_tex_log_count; i++)
            if (s_tex_log[i].color == (uint32_t)k) {
                ntex++; nb += s_tex_log[i].batches; bad += !s_tex_log[i].decodes;
            }
        if (ntex)
            fprintf(stderr, "[TEXLOG] format 0x%02X %s: %u textures, %u stage-batches,"
                            " %u not decodable\n", k,
                    d3d8_format_dxt_block_bytes((uint32_t)k) ? "dxt"
                        : d3d8_format_is_swizzled((uint32_t)k) ? "swz" : "lin",
                    ntex, nb, bad);
    }
    if (recomp_env(RENV_TEX_LOG)[0] == '2')
        for (i = 0; i < s_tex_log_count; i++)
            tex_log_line("tex", i);
    for (k = 0; k < 256; k++)
        if (s_tex_fail[k])
            fprintf(stderr, "[TEXLOG] format 0x%02X: %llu texels refused"
                            " (no decoder)\n", k,
                    (unsigned long long)s_tex_fail[k]);
}

/* Bilinear when SET_TEXTURE_FILTER asks for a linear filter, magnifying or
 * minifying (as upstream 13c64d3; linear as the GPU backends read it,
 * nv2a_tex_filter_linear). A 64x32 sky gradient stretched over the screen
 * is blocks with nearest texels and a gradient with four.
 * A stage that mipmaps (stage_mip_build) picks MAG or MIN per pixel from
 * its LOD instead.
 * RECOMP_DEBUG=pb_bilinear=0 samples nearest whatever the filter says. */
static int pb_bilinear(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_PB_BILINEAR);
        on = !(e && e[0] == '0');
    }
    return on;
}

static int tex_filter_tent(uint32_t filter)
{
    return pb_bilinear()
        && (nv2a_tex_filter_linear(filter, 1) || nv2a_tex_filter_linear(filter, 0));
}

/* RECOMP_DEBUG=pb_mips=0: level 0 only, whatever MIN asks (A/B). */
static int pb_mips(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_PB_MIPS);
        on = !(e && e[0] == '0');
    }
    return on;
}

static void stage_mip_build(int n, const struct nv2a_stage *st)
{
    StageMip *m = &s_stage_mip[n];
    uint32_t l;

    m->mip = 0;
    m->sel = 0;
    /* One level (or an own border, level 0 only) with MIN and MAG asking
     * different filters: the LOD still chooses between them, as the GPU
     * samplers do (> 0 minifies) [verified: Texture_border
     * 2D_BorderTex_SZ, MIN_TENT_TENT_LOD with MAG_BOX_LOD0 magnified is
     * point sampled on the Xbox]. */
    if (st->mode != 0 && st->mode != 4 && st->dims != 3
            && (st->levels < 2 || st->inset_w || st->cube)
            && nv2a_tex_filter_linear(st->filter, 1) != nv2a_tex_filter_linear(st->filter, 0)
            && pb_bilinear()) {
        m->sel = 1;
        m->lod_min = (float)st->lod_min;
        m->lod_max = (float)st->lod_max;
        m->bias = nv2a_tex_lod_bias(st->filter);
        m->mag_lin = nv2a_tex_filter_linear(st->filter, 1);
        m->min_lin = nv2a_tex_filter_linear(st->filter, 0);
        return;
    }
    /* nv2a_tex_level_offset walks a 2D chain; a volume texture's levels
     * are each a stack of slices, so its offsets past level 0 would land
     * mid-slice. Such a stage samples level 0, as before mips. */
    if (!pb_mips() || st->levels < 2 || st->cube || st->dims == 3
            || st->mode == 0 || st->mode == 4
            || !nv2a_tex_size_from_format(st->color))
        return;
    m->mip = nv2a_tex_filter_mip(st->filter);
    if (!m->mip)
        return;
    m->levels = st->levels < MIP_MAX_LEVELS ? st->levels : MIP_MAX_LEVELS;
    m->lod_min = (float)st->lod_min;
    m->lod_max = (float)st->lod_max;
    m->bias = nv2a_tex_lod_bias(st->filter);
    m->mag_lin = pb_bilinear() && nv2a_tex_filter_linear(st->filter, 1);
    m->min_lin = pb_bilinear() && nv2a_tex_filter_linear(st->filter, 0);
    for (l = 0; l < m->levels; l++)
        m->off[l] = nv2a_tex_level_offset(st->color, st->width, st->height, l);
}

static void dot_stages_build(void);
static int vsh_rc_active(void);

/* Per stage, nv2a_tex_signed_mask: bit 3 A, 2 R, 1 G, 0 B. */
static uint8_t s_stage_sign[4];

/* A stage's filtered value with its signed channels back in [-1, 1]: the
 * offset byte less 128, * 2/255 (-128 at -1), as the combiner GLSL
 * (d3d8_combiners_glsl.c tex_signed) [measured: nxdk_pgraph_tests_golden_results
 * Texture_signed_component_tests/NegativeEncoding, 7F reads 254 and 81 -254;
 * hw_goldens texsigned_NegativeEncoding]. The filter ran on the offset bytes, so on the signed values
 * [measured: nxdk_pgraph_tests_golden_results Texture_signed_component_tests/
 * FilterDomain, 7F/81 tent-filtered as signed runs smoothly from +1 to -1]. */
static void stage_signed_fix(int n, float o[4])
{
    static const int ch[4] = { 2, 1, 0, 3 };   /* mask bit -> RGBA */
    int k;
    for (k = 0; k < 4; k++)
        if (s_stage_sign[n] & (1u << k)) {
            float v = (o[ch[k]] * 255.0f - 128.0f) / 127.5f;
            o[ch[k]] = v < -1.0f ? -1.0f : v;
        }
}

static void vsh_build_stages(void)
{
    int n;
    for (n = 0; n < 4; n++) {
        const uint32_t *r = &s_tex_reg[(0x40u * n) / 4];
        Texture *t = &s_stage_tex[n];
        struct nv2a_stage st;
        int from_fmt;

        /* With NV2A_STAGE_MIPS only levels and the LOD clamps differ. */
        nv2a_stage_decode(n, r, &s_tex_set[(0x40u * n) / 4], s_vsh.shader_set,
                          s_vsh.shader_prog, dma_resolve, NV2A_STAGE_MIPS, &st);
        memset(t, 0, sizeof *t);
        t->offset = st.offset;
        t->width  = st.width;
        t->height = st.height;
        t->pitch  = st.pitch;
        t->color  = st.color;
        t->addr_u = st.addr_u;
        t->addr_v = st.addr_v;
        t->palette = st.palette;
        t->pal_len = st.pal_len;
        t->filter = st.filter;
        t->face_stride = st.cube ? nv2a_tex_face_stride(st.color, st.width, st.height,
                                                        st.pitch, st.fmt_levels) : 0;
        t->valid  = st.valid;
        /* BO-45 on the CPU path, as the GPU backends (nv2a_tex_signed_xor):
         * the signed channels offset by 128 before the filter, so it runs
         * on the signed values, and taken back after (stage_signed_fix).
         * With the combiners only; cube maps too, as there. */
        s_stage_sign[n] = vsh_rc_active() ? nv2a_tex_signed_mask(st.filter) : 0;
        t->sign_xor = nv2a_tex_signed_xor(s_stage_sign[n]);
        /* The border colour, likewise with the combiners, on every stage
         * that samples (as the GLSL's tex_border): a cube face's edge too.
         * A texture's own border texels: the image is width x height, the
         * coordinates the format's size (nv2a_inset_dim). */
        s_stage_volume[n] = st.dims == 3 && st.mode == 2 && !st.cube;
        s_stage_depth[n] = st.depth;
        s_stage_addr_p[n] = st.addr_p;
        if (vsh_rc_active() && st.mode != 0 && st.mode != 4 && st.mode != 5) {
            t->border_bits = nv2a_stage_border_bits(&st)
                           & (s_stage_volume[n] ? 0xBu : 3u);
            t->border = st.border;
        }
        t->inset = st.inset_w ? 4u : 0u;
        s_stage_tent[n] = tex_filter_tent(st.filter);
        s_vsh.stage_mode_seen[n][st.raw_mode]++;
        s_stage_mode[n] = st.mode;
        /* A depth format under PROJECT2D / PROJECT3D: a shadow buffer
         * (shadow_sample), as the GPU paths' tex_shadow. */
        s_stage_shadow[n] = (st.raw_mode == 1 || st.raw_mode == 2) && !st.cube
                          && (st.mode == 1 || st.mode == 2)
                          ? nv2a_tex_depth_kind(t->color) : 0;
        s_stage_shadow_ref[n] = st.raw_mode == 2;
        if (st.mode != 0 && st.mode != 4 && st.mode != 5)
            tex_log_note(n, t, r[0x04 / 4], r[0x10 / 4], r[0x1C / 4]);
        from_fmt = nv2a_tex_size_from_format(t->color);
        s_stage_scale[n][0] = from_fmt ? (float)(st.inset_w ? st.inset_w : t->width) : 1.0f;
        s_stage_scale[n][1] = from_fmt ? (float)(st.inset_h ? st.inset_h : t->height) : 1.0f;
        s_stage_scale[n][2] = from_fmt ? (float)(st.inset_d ? st.inset_d : st.depth) : 1.0f;
        stage_mip_build(n, &st);
        s_stage_aniso[n] = 1;
        if ((st.mode == 1 || st.mode == 2) && !st.cube && !s_stage_shadow[n] && !s_stage_volume[n])
            s_stage_aniso[n] = nv2a_stage_aniso(&st, s_stage_mip[n].mip && s_stage_mip[n].min_lin);
        /* The zero direction (0, 0, 0) of a cube map: face +X at s = t = 0,
         * the last level a mip MIN mode reaches, filtered as MIN asks
         * [verified: Texture_cubemap CubemapZeroVectorFilters golden]. */
        s_stage_zv_level[n] = st.cube && nv2a_tex_filter_mip(st.filter) && !st.inset_w
                              && st.levels > 1 ? (st.lod_max < st.levels - 1u ? st.lod_max
                                                  : st.levels - 1u) : 0u;
        s_stage_zv_lin[n] = pb_bilinear() && nv2a_tex_filter_linear(st.filter, 0);
    }
    dot_stages_build();
}

static void rc_unpack(uint32_t c, float o[4])
{
    nv2a_argb_to_float4(c, o);
}

static float clamp01(float x) { return x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x; }

/* The combiner registers as nv2a_combiner.c takes them; rc_load copies them
 * from s_vsh before a triangle (reference path) or a batch (plan). */
static Nv2aCombiner s_rc;

static void rc_load(void)
{
    memcpy(s_rc.color_icw, s_vsh.rc_cicw, sizeof s_rc.color_icw);
    memcpy(s_rc.alpha_icw, s_vsh.rc_aicw, sizeof s_rc.alpha_icw);
    memcpy(s_rc.color_ocw, s_vsh.rc_cocw, sizeof s_rc.color_ocw);
    memcpy(s_rc.alpha_ocw, s_vsh.rc_aocw, sizeof s_rc.alpha_ocw);
    memcpy(s_rc.factor0, s_vsh.rc_f0, sizeof s_rc.factor0);
    memcpy(s_rc.factor1, s_vsh.rc_f1, sizeof s_rc.factor1);
    s_rc.final0 = s_vsh.rc_fcw0;
    s_rc.final1 = s_vsh.rc_fcw1;
    s_rc.final_c0 = s_vsh.rc_sf[0];
    s_rc.final_c1 = s_vsh.rc_sf[1];
    s_rc.control = s_vsh.rc_ctl;
    s_rc.stage_program = s_vsh.shader_prog;
}

/* General combiners then the final combiner, on r[] (register-code indexed);
 * the result is written to out[4] as r,g,b,a. */
static void rc_eval(float r[16][4], float out[4])
{
    nv2a_rc_eval_regs(&s_rc, r, out, NULL);
}

static int vsh_rc_active(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_PB_RC);
        on = !(e && e[0] == '0');
    }
    return on && s_vsh.rc_set && (s_vsh.rc_ctl & 0xFF);
}

static int alpha_test_pass(float a)
{
    uint32_t v = (uint32_t)(clamp01(a) * 255.0f + 0.5f), ref = s_vsh.atest_ref;
    return nv2a_cmp_test_u(nv2a_cmp_from_gl(s_vsh.atest_func), v, ref);
}

/* Texel (iu, iv), already wrapped, of `t` as floats; black, opaque, when
 * the texture cannot be read. */
static void texel_live(const Texture *t, int iu, int iv, float o[4])
{
    uint32_t texel;
    if (sample_tex(t, (uint32_t)iu, (uint32_t)iv, &texel))
        rc_unpack(texel ^ t->sign_xor, o);
    else
        o[0] = o[1] = o[2] = 0.0f, o[3] = 1.0f;
}

/* The four taps' weights, the same expression for the live and cached
 * samplers so their results agree bit for bit. */
static void bilerp(const float c[4][4], float wu, float wv, float o[4])
{
    int j;
    for (j = 0; j < 4; j++)
        o[j] = (c[0][j] * (1.0f - wu) + c[1][j] * wu) * (1.0f - wv)
             + (c[2][j] * (1.0f - wu) + c[3][j] * wu) * wv;
}

/* Bilinear setup: the top-left tap and the weights, at texel centres, for
 * coordinates scaled to texels by (sw, sh). */
static void tent_setup(float sw, float sh, float s, float t, int *iu, int *iv,
                       float *wu, float *wv)
{
    float fu = s * sw - 0.5f, fv = t * sh - 0.5f;
    /* within an int, NaN too: any texel will do out there */
    fu = fu > -1.0e9f ? (fu < 1.0e9f ? fu : 1.0e9f) : -1.0e9f;
    fv = fv > -1.0e9f ? (fv < 1.0e9f ? fv : 1.0e9f) : -1.0e9f;
    *iu = (int)floorf(fu);
    *iv = (int)floorf(fv);
    *wu = nv2a_tent_weight(fu - (float)*iu);
    *wv = nv2a_tent_weight(fv - (float)*iv);
}

/* Texture `tx` at coordinates s, t scaled to texels by (sw, sh): bilinear
 * (lin) or nearest, read live. */
/* Texel (iu, iv), not yet wrapped: the border colour outside the texture on
 * a border axis (nv2a_stage_border_bits; as written, not offset for a
 * signed channel: Texture_signed_component_tests/BorderSigned), else the
 * wrapped texel. */
static void tap_live(const Texture *tx, int iu, int iv, float o[4])
{
    if (tx->border_bits
            && (((tx->border_bits & 1u) && (iu < 0 || iu >= (int)tx->width))
                || ((tx->border_bits & 2u) && (iv < 0 || iv >= (int)tx->height)))) {
        rc_unpack(tx->border, o);
        return;
    }
    texel_live(tx, wrap_signed(iu + (int)tx->inset, tx->width, tx->addr_u),
               wrap_signed(iv + (int)tx->inset, tx->height, tx->addr_v), o);
}

static void sample_2d_live(const Texture *tx, float sw, float sh, int lin,
                           float s, float t, float o[4])
{
    int iu, iv;
    if (lin) {
        float wu, wv, c[4][4];
        int k;
        tent_setup(sw, sh, s, t, &iu, &iv, &wu, &wv);
        for (k = 0; k < 4; k++)
            tap_live(tx, iu + (k & 1), iv + (k >> 1), c[k]);
        bilerp(c, wu, wv, o);
        return;
    }
    tap_live(tx, (int)floorf(s * sw), (int)floorf(t * sh), o);
}

/* A texel (iu, iv, iw) of a volume, already wrapped, as floats; black,
 * opaque, when it cannot be read. */
static void texel_volume_live(const Texture *t, int iu, int iv, int iw,
                              uint32_t depth, float o[4])
{
    uint32_t texel;
    if (sample_tex_3d(t, (uint32_t)iu, (uint32_t)iv, (uint32_t)iw,
                      depth, &texel))
        rc_unpack(texel ^ t->sign_xor, o);
    else
        o[0] = o[1] = o[2] = 0.0f, o[3] = 1.0f;
}

/* As tap_live, with a p (r) axis: the border colour outside the texture on
 * any bordered axis (border_bits bit 3 for p), else the texel, the own-border
 * inset on all three axes [verified: hw_goldens texborder_3D_BorderTex_SZ_*,
 * a w x h x 4 volume with its own border texels: each quad shows slice
 * floor(p * 4) + 4, p 1.0 the border slice after the texture's four; the
 * Vulkan paths' sampler3D (d3d8_combiners_glsl.c inset_coord) agrees]. The
 * trilinear taps of sample_volume_live are the GPU sampler's [guess: no
 * golden filters a volume]. */
static void tap_volume_live(const Texture *tx, uint32_t depth, uint32_t addr_p,
                            int iu, int iv, int iw, float o[4])
{
    if (tx->border_bits
            && (((tx->border_bits & 1u) && (iu < 0 || iu >= (int)tx->width))
                || ((tx->border_bits & 2u) && (iv < 0 || iv >= (int)tx->height))
                || ((tx->border_bits & 8u) && (iw < 0 || iw >= (int)depth)))) {
        rc_unpack(tx->border, o);
        return;
    }
    texel_volume_live(tx,
        wrap_signed(iu + (int)tx->inset, tx->width, tx->addr_u),
        wrap_signed(iv + (int)tx->inset, tx->height, tx->addr_v),
        wrap_signed(iw + (int)tx->inset, depth, addr_p), depth, o);
}

static void sample_volume_live(const Texture *tx, uint32_t depth, uint32_t addr_p,
                               float sw, float sh, float sd, int lin,
                               float s, float t, float r, float o[4])
{
    int iu, iv, iw;
    if (lin) {
        float wu, wv, wr, fr, c0[4][4], c1[4][4], a[4], b[4];
        int k, j;
        tent_setup(sw, sh, s, t, &iu, &iv, &wu, &wv);
        fr = r * sd - 0.5f;
        iw = (int)floorf(fr);
        wr = nv2a_tent_weight(fr - (float)iw);
        for (k = 0; k < 4; k++) {
            tap_volume_live(tx, depth, addr_p, iu + (k & 1), iv + (k >> 1),
                            iw, c0[k]);
            tap_volume_live(tx, depth, addr_p, iu + (k & 1), iv + (k >> 1),
                            iw + 1, c1[k]);
        }
        bilerp(c0, wu, wv, a);
        bilerp(c1, wu, wv, b);
        for (j = 0; j < 4; j++)
            o[j] = a[j] * (1.0f - wr) + b[j] * wr;
        return;
    }
    tap_volume_live(tx, depth, addr_p, (int)floorf(s * sw),
                    (int)floorf(t * sh), (int)floorf(r * sd), o);
}

/* Stage n's texture `tx` (the stage's own, or one cube face of it) at
 * normalised (swizzled, DXT) or texel (linear) coordinates s, t. */
/* A shadow buffer (s_stage_shadow): each of the four bilinear taps'
 * depth -- the word as an integer, or e8m16 / e4m12 for a float depth
 * format -- compared under SET_SHADOW_COMPARE_FUNC with the reference r / q
 * (PROJECT3D; PROJECT2D compares with 0), clamped to the format's range,
 * and the results weighted: 0..1 in every channel (xemu psh.c
 * psh_append_shadowmap; the GPU paths' tex_shadow in
 * d3d8_combiners_glsl.c, whose taps clamp to the edge). */
static void shadow_sample(int n, const float tc[4], float o[4])
{
    const Texture *tx = &s_stage_tex[n];
    const int kind = s_stage_shadow[n], fl = nv2a_tex_depth_float(tx->color);
    const uint32_t func = s_vsh.shadow_func & 7u;
    const float q = tc[3] != 0.0f ? tc[3] : 1.0f;
    const float zmax = kind == 2 ? (fl ? NV2A_ZMAX_F24 : 16777215.0f)
                                 : (fl ? NV2A_ZMAX_F16 : 65535.0f);
    float ref = 0.0f, lit = 0.0f, wu, wv;
    int iu, iv, k;

    if (func == 0 || func == 7) {
        o[0] = o[1] = o[2] = o[3] = func ? 1.0f : 0.0f;
        return;
    }
    if (s_stage_shadow_ref[n]) {
        ref = tc[2] / q;
        ref = ref > 0.0f ? (ref < zmax ? ref : zmax) : 0.0f;
    }
    tent_setup(s_stage_scale[n][0], s_stage_scale[n][1], tc[0] / q, tc[1] / q,
               &iu, &iv, &wu, &wv);
    for (k = 0; k < 4; k++) {
        int u = iu + (k & 1), v = iv + (k >> 1);
        uint32_t texel = 0, w;
        float d, wt;
        u = u < 0 ? 0 : u >= (int)tx->width ? (int)tx->width - 1 : u;
        v = v < 0 ? 0 : v >= (int)tx->height ? (int)tx->height - 1 : v;
        if (tx->inset) {                   /* own border: clamp to the image inside it */
            const int lw = (int)s_stage_scale[n][0], lh = (int)s_stage_scale[n][1];
            u = (u < lw ? u : lw - 1) + (int)tx->inset;
            v = (v < lh ? v : lh - 1) + (int)tx->inset;
        }
        if (!sample_tex(tx, (uint32_t)u, (uint32_t)v, &texel))
            texel = 0;
        w = kind == 2 ? texel & 0xFFFFFFu : (texel >> 8) & 0xFFFFu;
        d = fl ? (kind == 2 ? nv2a_f24_to_float(w) : nv2a_f16_to_float(w)) : (float)w;
        wt = ((k & 1) ? wu : 1.0f - wu) * ((k >> 1) ? wv : 1.0f - wv);
        if (nv2a_cmp_test_f(func, d, ref))
            lit += wt;
    }
    o[0] = o[1] = o[2] = o[3] = lit;
}

static void stage_sample_2d(int n, const Texture *tx, float s, float t, float o[4])
{
    sample_2d_live(tx, s_stage_scale[n][0], s_stage_scale[n][1], s_stage_tent[n],
                   s, t, o);
}

/* A triangle's LodTri. la, lb, lc are the edge functions over the area,
 * linear in the pixel position; their per-pixel steps, over 1/w, give the
 * derivatives of the perspective numerators and of their sum (the pixel's
 * ps). Both rasterisers call this with the same operands. */
static void lod_tri_setup(const XfVert *a, const XfVert *b, const XfVert *c,
                          float area, const float inv_w[3], LodTri *L)
{
    const XfVert *v[3];
    float dx[3], dy[3];
    int n, i, j;
    static const int comp[4] = { 0, 1, 3, 2 };

    L->on = 0;
    for (n = 0; n < 4; n++)
        L->on |= s_stage_mip[n].mip != 0 || s_stage_mip[n].sel || s_stage_aniso[n] > 1;
    if (!L->on)
        return;
    v[0] = a; v[1] = b; v[2] = c;
    /* la = w1 / area, w1 = (c.x - b.x)(py - b.y) - (c.y - b.y)(px - b.x);
     * lb from w2 (a, c), lc from w0 (b, a). Each times its 1/w. */
    dx[0] = -(c->y - b->y) / area * inv_w[0]; dy[0] = (c->x - b->x) / area * inv_w[0];
    dx[1] = -(a->y - c->y) / area * inv_w[1]; dy[1] = (a->x - c->x) / area * inv_w[1];
    dx[2] = -(b->y - a->y) / area * inv_w[2]; dy[2] = (b->x - a->x) / area * inv_w[2];
    L->qx = dx[0] + dx[1] + dx[2];
    L->qy = dy[0] + dy[1] + dy[2];
    for (n = 0; n < 4; n++) {
        if (!s_stage_mip[n].mip && !s_stage_mip[n].sel && s_stage_aniso[n] < 2)
            continue;
        for (j = 0; j < 4; j++) {
            float sx = 0.0f, sy = 0.0f;
            for (i = 0; i < 3; i++) {
                sx += dx[i] * v[i]->t[n][comp[j]];
                sy += dy[i] * v[i]->t[n][comp[j]];
            }
            L->nx[n][j] = sx;
            L->ny[n][j] = sy;
        }
    }
}

/* Stage n's LOD at a pixel whose interpolated coordinate is tc and whose
 * perspective sum is q: the coordinate's screen derivatives from the
 * quotient rule, d(N/q) = (dN - (N/q) dq) / q, again through the projective
 * divide for a 2D projective stage, in level-0 texels. */
static float stage_lod(int n, const LodTri *L, const float tc[4], float q)
{
    const StageMip *m = &s_stage_mip[n];
    float iq, sx, sy, tx, ty;

    if (q == 0.0f)
        return m->lod_min;
    iq = 1.0f / q;
    sx = (L->nx[n][0] - tc[0] * L->qx) * iq;
    sy = (L->ny[n][0] - tc[0] * L->qy) * iq;
    tx = (L->nx[n][1] - tc[1] * L->qx) * iq;
    ty = (L->ny[n][1] - tc[1] * L->qy) * iq;
    if (s_stage_mode[n] == 1 && tc[3] != 0.0f && tc[3] != 1.0f) {
        float rx = (L->nx[n][2] - tc[3] * L->qx) * iq;
        float ry = (L->ny[n][2] - tc[3] * L->qy) * iq;
        float ir = 1.0f / tc[3], ps = tc[0] * ir, pt = tc[1] * ir;
        sx = (sx - ps * rx) * ir; sy = (sy - ps * ry) * ir;
        tx = (tx - pt * rx) * ir; ty = (ty - pt * ry) * ir;
    }
    sx *= s_stage_scale[n][0]; sy *= s_stage_scale[n][0];
    tx *= s_stage_scale[n][1]; ty *= s_stage_scale[n][1];
    return nv2a_tex_lod(sx * sx + tx * tx, sy * sy + ty * ty, m->bias,
                       m->lod_min, m->lod_max);
}

/* A cube map stage's LOD at direction tc: the face coordinates' screen
 * derivatives, s = (sc / ma + 1) / 2 on the face nv2a_cube_face picks,
 * from the direction's (the r row of LodTri too). */
static float cube_lod(int n, const LodTri *L, const float tc[4], float q)
{
    const StageMip *m = &s_stage_mip[n];
    static const int row[3] = { 0, 1, 3 };      /* LodTri rows of s, t, r */
    float d[2][3], ax = fabsf(tc[0]), ay = fabsf(tc[1]), az = fabsf(tc[2]);
    float iq, ma, sc, tcf, g[2][2];
    int k, im, is, it, ss, ts;

    if (q == 0.0f)
        return m->lod_min;
    iq = 1.0f / q;
    for (k = 0; k < 3; k++) {
        d[0][k] = (L->nx[n][row[k]] - tc[k] * L->qx) * iq;
        d[1][k] = (L->ny[n][row[k]] - tc[k] * L->qy) * iq;
    }
    if (ax >= ay && ax >= az) {            /* as nv2a_cube_face */
        im = 0; is = 2; it = 1; ss = tc[0] > 0 ? -1 : 1; ts = -1;
    } else if (ay >= az) {
        im = 1; is = 0; it = 2; ss = 1; ts = tc[1] > 0 ? 1 : -1;
    } else {
        im = 2; is = 0; it = 1; ss = tc[2] > 0 ? 1 : -1; ts = -1;
    }
    ma = fabsf(tc[im]);
    if (ma == 0.0f)
        return m->lod_max;
    sc = ss * tc[is];
    tcf = ts * tc[it];
    for (k = 0; k < 2; k++) {
        float dma = tc[im] < 0.0f ? -d[k][im] : d[k][im];
        g[k][0] = 0.5f * (ss * d[k][is] * ma - sc * dma) / (ma * ma) * s_stage_scale[n][0];
        g[k][1] = 0.5f * (ts * d[k][it] * ma - tcf * dma) / (ma * ma) * s_stage_scale[n][1];
    }
    return nv2a_tex_lod(g[0][0] * g[0][0] + g[0][1] * g[0][1],
                        g[1][0] * g[1][0] + g[1][1] * g[1][1], m->bias, m->lod_min, m->lod_max);
}

/* The two levels' samples, blended by f (trilinear); the same expression
 * for the live and cached samplers. */
static void mip_blend(float o[4], const float o1[4], float f)
{
    int j;
    for (j = 0; j < 4; j++)
        o[j] = o[j] * (1.0f - f) + o1[j] * f;
}

/* Level l of stage n's (mipmapped, so swizzled or DXT) texture. */
static void stage_level_tex(int n, uint32_t l, Texture *lt)
{
    *lt = s_stage_tex[n];
    lt->offset += s_stage_mip[n].off[l];
    lt->width = nv2a_tex_level_dim(lt->width, l);
    lt->height = nv2a_tex_level_dim(lt->height, l);
}

/* A mipmapped stage at (s, t), read live: the LOD picks MAG or MIN and the
 * level(s). */
static void stage_sample_mip(int n, float lod, float s, float t, float o[4])
{
    const StageMip *m = &s_stage_mip[n];
    float f, o1[4];
    int lin = lod > 0.0f ? m->min_lin : m->mag_lin;
    uint32_t l0, l1;
    Texture lt;

    nv2a_tex_mip_levels(m->mip, lod, m->levels, &l0, &l1, &f);
    stage_level_tex(n, l0, &lt);
    sample_2d_live(&lt, (float)lt.width, (float)lt.height, lin, s, t, o);
    if (f > 0.0f) {
        stage_level_tex(n, l1, &lt);
        sample_2d_live(&lt, (float)lt.width, (float)lt.height, lin, s, t, o1);
        mip_blend(o, o1, f);
    }
}

/* The anisotropic filter: up to N samples along the pixel's footprint
 * instead of one [verified: hw_goldens aniso_Anisotropy-2/4/8, a point-sampled
 * floor of a one-level texture, all but 0.3-0.9% of its pixels to 2 levels;
 * the tap weights also nxdk_pgraph_tests texture_anisotropy_tests.cpp's
 * AnisoTaps descriptions].
 *
 * The footprint is the coordinate's change across the pixel's 2x2 quad, in
 * level-0 texels: its axes the two differences, the minor one at least a
 * texel; r = major / minor, no more than N. Then an even count of taps, n =
 * 2 ceil(r / 2), 1/r of the major axis apart and centred on the pixel, each
 * weighted 1/r but the two outermost, which share the rest; two taps alone
 * (r up to 2) stand r - 1 minors apart. The level is the minor axis's,
 * major / r [guess: no golden has mips with it; as every other sampler].
 * Returns the count (1: not stretched), ds/dt the step from the centre in
 * coordinates of tap k at off[k]. px: bit 0 x's lowest bit, bit 1 y's. */
#define ANISO_TAPS 16      /* the console's most is 8; RECOMP_GFX_ANISO goes to 16 */
#define QUAD_PX(x, y) (((unsigned)(x) & 1u) | ((unsigned)(y) & 1u) << 1)
static int aniso_taps(int n, const LodTri *L, const float tc[4], float q, unsigned px,
                      float off[ANISO_TAPS], float wt[ANISO_TAPS], float step[2], float *rho)
{
    const int proj = s_stage_mode[n] == 1 && tc[3] != 0.0f;
    const float s0 = proj ? tc[0] / tc[3] : tc[0], t0 = proj ? tc[1] / tc[3] : tc[1];
    float d[2][2], len[2], major, minor, r, end;
    int i, k, m, maj;

    /* (and a coordinate whose taps would not fit an int as texels: one) */
    if (q == 0.0f || !(fabsf(s0 * s_stage_scale[n][0]) < 1.0e8f)
            || !(fabsf(t0 * s_stage_scale[n][1]) < 1.0e8f))
        return 1;
    for (i = 0; i < 2; i++) {
        /* the quad's other pixel along x, then y */
        const float sg = (px >> i) & 1u ? -1.0f : 1.0f;
        const float *dn = i ? L->ny[n] : L->nx[n];
        const float den = proj ? tc[3] * q + sg * dn[2] : q + sg * (i ? L->qy : L->qx);
        if (den == 0.0f)
            return 1;
        d[i][0] = sg * ((tc[0] * q + sg * dn[0]) / den - s0);
        d[i][1] = sg * ((tc[1] * q + sg * dn[1]) / den - t0);
        {
            const float a = d[i][0] * s_stage_scale[n][0], b = d[i][1] * s_stage_scale[n][1];
            len[i] = a * a + b * b;
        }
    }
    maj = len[1] >= len[0];
    major = sqrtf(len[maj]);
    minor = sqrtf(len[!maj]);
    if (minor < 1.0f)
        minor = 1.0f;
    r = major / minor;
    if (!(r > 1.0f) || !(major < 1.0e8f))
        return 1;
    if (r > (float)s_stage_aniso[n])
        r = (float)s_stage_aniso[n];
    if (r > (float)ANISO_TAPS)
        r = (float)ANISO_TAPS;
    m = 2 * (int)ceilf(r * 0.5f);
    end = (r - (float)(m - 2)) / (2.0f * r);
    for (k = 0; k < m; k++) {
        off[k] = m == 2 ? (k ? 0.5f : -0.5f) * (r - 1.0f) : (float)k - 0.5f * (float)(m - 1);
        wt[k] = k == 0 || k == m - 1 ? end : 1.0f / r;
    }
    step[0] = d[maj][0] / r;
    step[1] = d[maj][1] / r;
    *rho = major / r;
    return m;
}

/* Stage n at the interpolated coordinate tc. L and q (the pixel's
 * perspective sum, ps) give a mipmapped stage its LOD; with L NULL it
 * samples level 0. */
/* Texture-shader mode 5, CLIPPLANE (xemu psh.c; upstream 13c64d3). The
 * stage carries no texture: each coordinate component is a user clip plane
 * distance, and SET_SHADER_CLIP_PLANE_MODE (0x17F8) picks per stage and
 * component whether the pixel dies at >= 0 or at < 0. Returns 1 if this
 * pixel is killed; the stage's register reads 0 either way. */
static int stage_clip_kills(int n, const float tc[4])
{
    int j;
    for (j = 0; j < 4; j++) {
        int ge = (s_vsh.clip_plane_mode >> (n * 4 + j)) & 1;
        if (ge ? tc[j] >= 0.0f : tc[j] < 0.0f)
            return 1;
    }
    return 0;
}

/* Returns 0 when the stage kills the pixel (CLIPPLANE), else 1 with the
 * stage's value in o. */
static void stage_sample_st(int n, float lod, float s, float t, float o[4]);

static int stage_sample(int n, const float tc[4], float q, const LodTri *L, unsigned px,
                        float o[4])
{
    int mode = s_stage_mode[n];
    float s, t;

    /* No texture reads (0, 0, 0, 1), as xemu's psh.c (and GL's unbound
     * sampler, for a stage whose texture is off): titles use its alpha as a
     * constant 1, e.g. a water combiner weighting its reflections by the
     * alpha of a stage left off goes black at 0. CLIPPLANE still reads 0. */
    if (mode == 0) { o[0] = o[1] = o[2] = 0.0f; o[3] = 1.0f; return 1; }
    if (mode == 4) {                       /* pass-through: the coordinate */
        int k;
        for (k = 0; k < 4; k++) o[k] = clamp01(tc[k]);
        return 1;
    }
    if (mode == 5) {                       /* clip plane: no texture */
        o[0] = o[1] = o[2] = o[3] = 0.0f;
        return !stage_clip_kills(n, tc);
    }
    if (mode == 3 && s_stage_tex[n].face_stride
            && tc[0] == 0.0f && tc[1] == 0.0f && tc[2] == 0.0f) {   /* zero direction */
        Texture f = s_stage_tex[n];
        uint32_t l = s_stage_zv_level[n];
        f.offset += nv2a_tex_level_offset(f.color, f.width, f.height, l);
        f.width = nv2a_tex_level_dim(f.width, l);
        f.height = nv2a_tex_level_dim(f.height, l);
        sample_2d_live(&f, (float)f.width, (float)f.height, s_stage_zv_lin[n], 0.0f, 0.0f, o);
        return 1;
    }
    if (mode == 3 && s_stage_tex[n].face_stride) {   /* cube map */
        Texture f = s_stage_tex[n];
        f.offset += nv2a_cube_face(tc, &s, &t) * f.face_stride;
        if (L && s_stage_mip[n].sel) {     /* MIN or MAG, by the face's LOD */
            const StageMip *m = &s_stage_mip[n];
            sample_2d_live(&f, s_stage_scale[n][0], s_stage_scale[n][1],
                           cube_lod(n, L, tc, q) > 0.0f ? m->min_lin : m->mag_lin, s, t, o);
            return 1;
        }
        stage_sample_2d(n, &f, s, t, o);
        return 1;
    }
    if (mode == 3) {                       /* cube map mode, 2D texture */
        nv2a_cube_2d(tc, &s, &t);
        stage_sample_2d(n, &s_stage_tex[n], s, t, o);
        return 1;
    }
    if (s_stage_shadow[n]) {
        shadow_sample(n, tc, o);
        return 1;
    }
    if (s_stage_volume[n]) {               /* 3D projective: (s, t, r) / q */
        float vs = tc[0], vt = tc[1], vr = tc[2];
        if (tc[3] != 0.0f && tc[3] != 1.0f) {
            vs /= tc[3]; vt /= tc[3]; vr /= tc[3];
        }
        sample_volume_live(&s_stage_tex[n], s_stage_depth[n], s_stage_addr_p[n],
                           s_stage_scale[n][0], s_stage_scale[n][1],
                           s_stage_scale[n][2], s_stage_tent[n],
                           vs, vt, vr, o);
        return 1;
    }
    s = tc[0]; t = tc[1];
    if (mode == 1 && tc[3] != 0.0f && tc[3] != 1.0f) {   /* 2D projective */
        s /= tc[3]; t /= tc[3];
    }
    if (L && s_stage_aniso[n] > 1) {
        float off[ANISO_TAPS], wt[ANISO_TAPS], step[2], rho, c[4];
        int m = aniso_taps(n, L, tc, q, px, off, wt, step, &rho), k, j;
        if (m > 1) {
            const float lod = nv2a_tex_lod(rho * rho, 0.0f, s_stage_mip[n].bias,
                                           s_stage_mip[n].lod_min, s_stage_mip[n].lod_max);
            o[0] = o[1] = o[2] = o[3] = 0.0f;
            for (k = 0; k < m; k++) {
                stage_sample_st(n, lod, s + off[k] * step[0], t + off[k] * step[1], c);
                for (j = 0; j < 4; j++)
                    o[j] += wt[k] * c[j];
            }
            return 1;
        }
    }
    stage_sample_st(n, L && (s_stage_mip[n].mip || s_stage_mip[n].sel) ? stage_lod(n, L, tc, q) : 0.0f,
                    s, t, o);
    return 1;
}

/* One sample of a 2D stage n at the divided coordinate, its LOD known. */
static void stage_sample_st(int n, float lod, float s, float t, float o[4])
{
    if (s_stage_mip[n].mip && !s_stage_tex[n].inset) {   /* own border: level 0 */
        stage_sample_mip(n, lod, s, t, o);
        return;
    }
    if (s_stage_mip[n].sel) {
        const StageMip *m = &s_stage_mip[n];
        sample_2d_live(&s_stage_tex[n], s_stage_scale[n][0], s_stage_scale[n][1],
                       lod > 0.0f ? m->min_lin : m->mag_lin, s, t, o);
        return;
    }
    stage_sample_2d(n, &s_stage_tex[n], s, t, o);
}

/* ---- The texture shader's dot-product modes ------------------------------
 *
 * As the combiner GLSL (d3d8_combiners_glsl.c, after xemu psh.c; the modes
 * in d3d8_combiners_parse.h's NV2ATextureMode): a dot stage's dot is its
 * coordinate . its input stage's colour as SET_DOT_RGBMAPPING maps it.
 * DOTPRODUCT and DOT_ZW read 0 (DOT_ZW sets the pixel's depth: dotzw_z),
 * DOT_ST samples 2D at (the previous dot, its
 * own), and the stage-3 modes look up n = (dot1, dot2, dot3) or its
 * reflection in a cube map (a 2D texture at the face coordinates); STR_3D,
 * there being no volumes here, samples 2D at n.xy, as xemu does for a 2D
 * texture. BRDF reads 0. Nearest or bilinear as the stage asks, level 0. */
static int s_stage_dot[4];              /* fs_select's mode for a dot stage, else -1 */
static int s_dot_batch;                 /* some stage has one */
static int s_dotzw = -1;                /* the DOT_ZW stage (2 or 3), else -1 */

static void dot_stages_build(void)
{
    struct nv2a_stage st;
    int n;

    s_dot_batch = 0;
    s_dotzw = -1;
    for (n = 0; n < 4; n++) {
        int raw = (int)((s_vsh.shader_prog >> (5 * n)) & 0x1F), m = -1;
        if (!s_vsh.shader_set)
            raw = n == 0;
        memset(&st, 0, sizeof st);
        st.raw_mode = raw;
        st.mode = s_stage_mode[n];
        st.cube = s_stage_tex[n].face_stride != 0;
        if (raw == 17 && (n == 1 || n == 2))
            m = 17;
        else if (raw == 9 && n >= 2)
            m = 9;
        else
            m = nv2a_stage_dot_mode(&st, n, 0);
        s_stage_dot[n] = m;
        s_dot_batch |= m >= 0;
        if (m == 10)
            s_dotzw = n;
    }
}

/* SET_DOT_RGBMAPPING's map of a colour byte x (as 0..1), xemu psh.c's
 * dotmap_*: 1 -1..1 D3D, 2 GL, 3 two's complement; HILO_1 (4) two 16-bit
 * values (a:r, g:b) and 1; the rest [0, 1] as is. */
static float dot_map1(float x, unsigned m)
{
    x *= 255.0f;
    if (m == 1) return (x - 128.0f) / 127.0f;
    if (m == 2) return x >= 128.0f ? (x - 255.5f) / 127.5f : (x + 0.5f) / 127.5f;
    return x >= 128.0f ? (x - 256.0f) / 127.0f : x / 127.0f;
}

static float dot_stage(const float t[4], const float c[4], unsigned m)
{
    float v[3];
    int k;
    if (m >= 1 && m <= 3) {
        for (k = 0; k < 3; k++)
            v[k] = dot_map1(c[k], m);
    } else if (m == 4) {
        v[0] = (float)((unit_byte(c[3]) << 8) | unit_byte(c[0])) / 65535.0f;
        v[1] = (float)((unit_byte(c[1]) << 8) | unit_byte(c[2])) / 65535.0f;
        v[2] = 1.0f;
    } else {
        for (k = 0; k < 3; k++)
            v[k] = c[k];
    }
    return t[0] * v[0] + t[1] * v[1] + t[2] * v[2];
}

static int dot_input(int n)
{
    uint32_t in = (s_vsh.shader_ctl >> (n == 2 ? 16 : 20)) & 0xFu;
    return n == 1 ? 0 : (int)in < n ? (int)in : n - 1;
}

/* Stage n's cube (or a 2D texture on it) at direction d; a zero direction
 * reads the +X face's texel (0, 0) (nv2a_cube_face). */
static void dot_cube(int n, const float d[3], float o[4])
{
    float s, t;
    if (s_stage_tex[n].face_stride) {
        Texture f = s_stage_tex[n];
        f.offset += nv2a_cube_face(d, &s, &t) * f.face_stride;
        stage_sample_2d(n, &f, s, t, o);
    } else {
        nv2a_cube_2d(d, &s, &t);
        stage_sample_2d(n, &s_stage_tex[n], s, t, o);
    }
}

/* Stage n of a dot batch from all four coordinates tcs and the registers
 * sampled so far; dot[] holds the dots of the stages before. Returns 0 when
 * the stage is not a dot stage (stage_sample's). */
static int dot_sample(int n, const float tcs[4][4], float r[16][4], float dot[4],
                      float o[4])
{
    int m = s_stage_dot[n];
    float d[3];

    if (m < 0)
        return 0;
    o[0] = o[1] = o[2] = o[3] = 0.0f;
    if (m == 8)                                     /* BRDF: not implemented */
        return 1;
    dot[n] = dot_stage(tcs[n], r[8 + dot_input(n)], (s_vsh.shader_ctl >> (4 * (n - 1))) & 7u);
    switch (m) {
    case 9:                                         /* DOT_ST */
        stage_sample_2d(n, &s_stage_tex[n], s_stage_dot[n - 1] == 17 ? dot[n - 1] : 0.0f,
                        dot[n], o);
        stage_signed_fix(n, o);
        return 1;
    case 11: case 20: {                             /* DOT_RFLCT_DIFF, stage 2 */
        int in3 = dot_input(3);
        d[0] = dot[1]; d[1] = dot[2];
        d[2] = dot_stage(tcs[3], r[8 + (in3 >= n ? 0 : in3)], (s_vsh.shader_ctl >> 8) & 7u);
        break;
    }
    case 12: case 21: case 18: case 23: {           /* DOT_RFLCT_SPEC(_CONST) */
        float e[3], nn, ne;
        int k;
        if (m == 12 || m == 21) {
            e[0] = tcs[1][3]; e[1] = tcs[2][3]; e[2] = tcs[3][3];
        } else {
            memcpy(e, s_vsh.eye_vec, sizeof e);
        }
        nn = dot[1] * dot[1] + dot[2] * dot[2] + dot[3] * dot[3];
        ne = dot[1] * e[0] + dot[2] * e[1] + dot[3] * e[2];
        for (k = 0; k < 3; k++)
            d[k] = nn > 0.0f ? 2.0f * dot[1 + k] * ne / nn - e[k] : 0.0f;
        break;
    }
    case 14: case 22:                               /* DOT_STR_CUBE */
        d[0] = dot[1]; d[1] = dot[2]; d[2] = dot[3];
        break;
    case 24:                                        /* DOT_STR_3D: 2D at n.xy */
        stage_sample_2d(n, &s_stage_tex[n], dot[1], dot[2], o);
        stage_signed_fix(n, o);
        return 1;
    default:                                        /* DOTPRODUCT, DOT_ZW */
        return 1;
    }
    if (s_stage_mode[n]) {
        dot_cube(n, d, o);
        stage_signed_fix(n, o);
    } else
        o[3] = 1.0f;                                /* no texture: as NONE */
    return 1;
}

/* DOT_ZW: the pixel's depth (z / zmax, as the depth buffer holds it) from
 * the dots of the DOT_ZW stage and the one before (nv2a_dotzw_depth). The
 * depth and stencil tests then run after the texture shader, on it. */
static float dotzw_z(const float dots[4])
{
    return nv2a_dotzw_depth(dots[s_dotzw - 1], dots[s_dotzw], vsh_zmax(),
                            !(s_vsh.control0 & NV2A_CONTROL0_Z_FLOAT));
}

static void raster_tri_xf(const XfVert *a, const XfVert *b, const XfVert *c,
                          int textured)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = surface_bpp();
    float area, inv_w[3];
    int minx, maxx, miny, maxy, x, y, use_z, use_s, use_rc, late_z, n;
    LodTri lod;
    ZPlane zpl;
    FixTri ft;
    struct nv2a_win_clip wc;
    const int stip = s_vsh.stipple_en != 0;   /* polygon stipple */
    const XfVert *fv = s_vsh.shade_mode == 0x1D00u ? (s_flat_pv ? s_flat_pv : a) : NULL;

    if (bpp != 4 && bpp != 2)
        return;
    if (!a->ok || !b->ok || !c->ok) {
        s_vsh.tris_clipped++;
        return;
    }
    area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (area == 0.0f || !fixtri_setup(&ft, a->x, a->y, b->x, b->y, c->x, c->y))
        return;
    if (s_vsh.cull_enable) {
        /* area > 0 is clockwise as displayed (y down). FRONT_FACE CW means a
         * clockwise triangle faces the viewer. */
        int cw = area > 0.0f;
        int front = (s_vsh.front_face == 0x900) ? cw : !cw;
        if (recomp_env(RENV_PB_CULL_FLIP))
            front = !front;
        if ((s_vsh.cull_face == 0x405 && !front)
         || (s_vsh.cull_face == 0x404 && front)
         || s_vsh.cull_face == 0x408) {
            s_vsh.tris_culled++;
            return;
        }
    }
    if (!surface_begin_batch(mem))
        return;
    use_z = s_vsh.depth_enable && vsh_zbuf_ready();
    use_s = vsh_stencil_ready();
    use_rc = vsh_rc_active();
    if (use_rc)
        rc_load();
    late_z = use_rc && s_dotzw >= 0;

    minx = (int)floorf(fminf(a->x, fminf(b->x, c->x)));
    maxx = (int)ceilf (fmaxf(a->x, fmaxf(b->x, c->x)));
    miny = (int)floorf(fminf(a->y, fminf(b->y, c->y)));
    maxy = (int)ceilf (fmaxf(a->y, fmaxf(b->y, c->y)));
    {   /* the surface clip and the window clip's box (nv2a_draw_rect_wc) */
        uint32_t dr[4];
        if (!nv2a_draw_rect_wc(&s_gpu, dr, &wc)) {
            dr[0] = dr[1] = 0; dr[2] = dr[3] = 0;
        }
        if (minx < (int)dr[0]) minx = (int)dr[0];
        if (miny < (int)dr[1]) miny = (int)dr[1];
        if (maxx > (int)dr[2]) maxx = (int)dr[2];
        if (maxy > (int)dr[3]) maxy = (int)dr[3];
    }
    if (minx >= maxx || miny >= maxy) {
        s_gpu.tris_skipped_offscreen++;
        return;
    }

    inv_w[0] = 1.0f / a->w; inv_w[1] = 1.0f / b->w; inv_w[2] = 1.0f / c->w;
    if (!nv2a_tex_perspective(s_vsh.control0))    /* screen-linear (affine) */
        inv_w[0] = inv_w[1] = inv_w[2] = 1.0f;
    lod_tri_setup(a, b, c, area, inv_w, &lod);
    zplane_setup(a, b, c, &zpl);

    for (y = miny; y < maxy; y++) {
        for (x = minx; x < maxx; x++) {
            float px = (float)x + 0.5f, py = (float)y + 0.5f;
            float w0 = (b->x - a->x) * (py - a->y) - (b->y - a->y) * (px - a->x);
            float w1 = (c->x - b->x) * (py - b->y) - (c->y - b->y) * (px - b->x);
            float w2 = (a->x - c->x) * (py - c->y) - (a->y - c->y) * (px - c->x);
            float la, lb, lc, pa, pb, pc, ps, col[4], z = 0.0f;
            float *zp = NULL;
            uint8_t *sp = NULL;
            uint32_t argb, zs_op = 0;
            int k, zs = 0;

            if (!fixtri_in(&ft, x, y) || (s_rprim.kind && !rprim_covers(x, y)))
                continue;
            if (wc.mode && !nv2a_win_clip_pass(&wc, (uint32_t)x, (uint32_t)y))
                continue;
            if (stip && !nv2a_stipple_pass(s_vsh.stipple, (uint32_t)x, (uint32_t)y))
                continue;
            /* w1 is opposite a, w2 opposite b, w0 opposite c. */
            la = w1 / area; lb = w2 / area; lc = w0 / area;

            if (use_z) {
                z = zclamp_px(zplane_at(&zpl, px, py, lb, lc));
                zp = &s_zbuf[(size_t)y * s_zbuf_w + (size_t)x];
            }
            if (use_s)
                sp = &s_sbuf[(size_t)y * s_zbuf_w + (size_t)x];
            if ((use_z || use_s) && !late_z
                    && (zs = zs_early(use_s, use_z, z, zp, sp, &zs_op)) == 1)
                continue;

            /* Perspective-correct weights. */
            pa = la * inv_w[0]; pb = lb * inv_w[1]; pc = lc * inv_w[2];
            ps = pa + pb + pc;
            if (ps != 0.0f) { pa /= ps; pb /= ps; pc /= ps; }

            if (fv)
                memcpy(col, fv->d0, sizeof col);
            else
                for (k = 0; k < 4; k++)
                    col[k] = pa * a->d0[k] + pb * b->d0[k] + pc * c->d0[k];

            if (use_rc) {
                float r[16][4], tc[4], tcs[4][4], dots[4];
                memset(r, 0, sizeof r);
                memcpy(r[4], col, sizeof col);
                if (fv)
                    memcpy(r[5], fv->d1, sizeof r[5]);
                else
                    for (k = 0; k < 4; k++)
                        r[5][k] = pa * a->d1[k] + pb * b->d1[k] + pc * c->d1[k];
                rc_unpack(s_vsh.fog_color, r[3]);
                { float t_ = r[3][0]; r[3][0] = r[3][2]; r[3][2] = t_; } /* RGBA */
                /* the factor of the interpolated distance (vsh_fog_factor) */
                r[3][3] = s_vsh.fog_enable
                        ? clamp01(vsh_fog_factor(nv2a_fog_interp(pa, a->fog, pb, b->fog, pc, c->fog)))
                        : 1.0f;
                if (s_dot_batch)
                    for (n = 0; n < 4; n++) {
                        for (k = 0; k < 4; k++)
                            tcs[n][k] = pa * a->t[n][k] + pb * b->t[n][k] + pc * c->t[n][k];
                        dots[n] = 0.0f;
                    }
                for (n = 0; n < 4; n++) {
                    if (s_dot_batch && dot_sample(n, tcs, r, dots, r[8 + n]))
                        continue;
                    if (!s_stage_mode[n]) {
                        /* NONE reads (0, 0, 0, 1): see stage_sample */
                        r[8 + n][0] = r[8 + n][1] = r[8 + n][2] = 0.0f;
                        r[8 + n][3] = 1.0f;
                        continue;
                    }
                    for (k = 0; k < 4; k++)
                        tc[k] = pa * a->t[n][k] + pb * b->t[n][k] + pc * c->t[n][k];
                    if (!stage_sample(n, tc, ps, &lod, QUAD_PX(x, y), r[8 + n]))
                        break;                 /* CLIPPLANE killed the pixel */
                    if (s_stage_sign[n] && s_stage_mode[n] != 4 && s_stage_mode[n] != 5)
                        stage_signed_fix(n, r[8 + n]);
                }
                if (n < 4)
                    continue;
                r[12][3] = r[8][3];
                rc_eval(r, col);
                if (late_z) {
                    z = dotzw_z(dots);
                    if ((use_z || use_s)
                            && (zs = zs_early(use_s, use_z, z, zp, sp, &zs_op)) == 1)
                        continue;
                }
            } else if (textured) {
                float tc[4], tx[4];
                for (k = 0; k < 4; k++)
                    tc[k] = pa * a->t[0][k] + pb * b->t[0][k] + pc * c->t[0][k];
                if (s_stage_mode[0]) {
                    if (!stage_sample(0, tc, ps, &lod, QUAD_PX(x, y), tx))
                        continue;
                    for (k = 0; k < 4; k++)
                        col[k] *= tx[k];
                }
            }
            /* CONTROL0's colour-space conversion: after the final combiner,
             * before the alpha test (nv2a_csc_mode). */
            nv2a_csc_apply(nv2a_csc_mode(s_vsh.control0), col);
            if (s_vsh.atest_enable && !alpha_test_pass(col[3])) {
                s_vsh.a_rejected++;
                continue;
            }
            if (zs == 2) {                 /* failed stencil or depth */
                stencil_apply(sp, zs_op);
                continue;
            }
            if (use_s)
                stencil_apply(sp, s_vsh.stencil_op[2]);
            if (use_z && s_vsh.depth_mask)
                *zp = z;
            argb = ((uint32_t)(clamp01(col[3]) * 255.0f + 0.5f) << 24)
                 | ((uint32_t)(clamp01(col[0]) * 255.0f + 0.5f) << 16)
                 | ((uint32_t)(clamp01(col[1]) * 255.0f + 0.5f) <<  8)
                 |  (uint32_t)(clamp01(col[2]) * 255.0f + 0.5f);
            put_pixel(mem, bpp, x, y, argb);
        }
    }
    s_vsh.tris++;
    s_gpu.tris_drawn++;
    s_gpu.drawn_offset = s_gpu.color_offset;
    surf_mark_written();
}

/* ---- RECOMP_PB_FAST: the same arithmetic, reordered --------------------
 *
 * Three fast paths for raster_tri_xf, on by default; RECOMP_PB_FAST=0 keeps
 * the reference loop above. Each one moves work out of the pixel loop without
 * changing a single operation that produces a pixel, so the two paths agree
 * bit for bit -- RECOMP_PB_FAST_AB=1 checks exactly that, per batch.
 *
 *  (a) Decoded-texture cache. A bound texture is decoded to ARGB8888 once, in
 *      8x8 tiles on first touch, through sample_tex itself (so the decode is
 *      the reference decode). Key and invalidation follow nv2a_pb_state.h:
 *      offset + format + width + height + pitch; a new flip generation
 *      re-fingerprints the texture and drops the tiles if it changed. (The
 *      shared policy says first and last page; that misses a letterboxed
 *      movie, see tc_fingerprint, so this hashes every byte.) Texels are widened to floats through a 256-entry table holding
 *      exactly what rc_unpack computes.
 *  (b) Combiner setup hoisted. rc_eval re-decodes every input word per pixel
 *      and copies the 256-byte register file twice per stage. The plan below
 *      is decoded once per batch; per pixel the registers are evaluated in
 *      place (every input of a stage is read before any output is written,
 *      which is what the nr copy guaranteed), and only registers something
 *      writes are reset between pixels.
 *  (c) Edge setup per row. Coverage is the fixed-point test (FixTri), whose
 *      edge functions are linear integers, so each row's columns are solved
 *      exactly (fixtri_row) and the columns outside are never visited.
 *      Inside, the float edge functions for the weights are the reference
 *      expressions with their per-triangle operands hoisted, which leaves the
 *      rounding where it was. With all three w == 1 (the pretransformed
 *      passthrough quads) the 1/w weights are skipped, and the normalising
 *      divide is skipped whenever its divisor is exactly 1.
 *
 * ponytail: a texture rewritten between two batches of one flip is not seen
 * (the policy's known gap); RECOMP_PB_FAST_AB reports it if it ever happens.
 */
static int s_fast_force = -1;            /* -1: env; 0/1: A/B override */

static int pb_fast(void)
{
    static int on = -1;
    if (s_fast_force >= 0)
        return s_fast_force;
    if (on < 0) {
        const char *e = recomp_env(RENV_PB_FAST);
        on = !(e && e[0] == '0');
    }
    return on;
}

static float s_u8f[256];                 /* k / 255.0f, as rc_unpack has it */

static void fast_init_tables(void)
{
    static int done;
    int k;
    if (done)
        return;
    for (k = 0; k < 256; k++)
        s_u8f[k] = (float)k / 255.0f;
    done = 1;
}

static void rc_unpack_fast(uint32_t c, float o[4])
{
    o[0] = s_u8f[(c >> 16) & 0xFF];
    o[1] = s_u8f[(c >>  8) & 0xFF];
    o[2] = s_u8f[ c        & 0xFF];
    o[3] = s_u8f[ c >> 24        ];
}

/* (a) ------------------------------------------------------------------- */
#define TC_ENTRIES   32
#define TC_TILE_LOG  3
#define TC_MAX_TEXELS (2048u * 2048u)

typedef struct {
    uint32_t offset, color, width, height, pitch;   /* key */
    uint32_t levels;                    /* held, not keyed: see tc_bind */
    uint32_t gen, used;
    uint32_t wseq;                      /* s_surf_wr_seq when last validated */
    uint64_t fp;
    uint32_t *texels;                   /* level 0, then each further level */
    uint8_t  *tile_ok;                  /* level 0's tiles, then the next's */
    uint32_t tiles, cap_texels, cap_tiles;
    /* Per level: size, first texel, first tile, tiles per row, byte offset
     * in guest memory from level 0. */
    uint32_t lw[MIP_MAX_LEVELS], lh[MIP_MAX_LEVELS];
    uint32_t ltex[MIP_MAX_LEVELS], ltile[MIP_MAX_LEVELS], ltx[MIP_MAX_LEVELS];
    uint32_t lbyte[MIP_MAX_LEVELS];
    int      live;
} TexCacheEntry;

static TexCacheEntry  s_tc[TC_ENTRIES];
static TexCacheEntry *s_stage_tc[4];
static int            s_fast_serial;    /* this batch draws on one thread */
static uint32_t       s_tc_clock;
static uint64_t       s_tc_tiles_filled, s_tc_refp, s_tc_dropped, s_tc_binds;
static uint64_t       s_tc_builds;      /* entries (re)built: a bind that missed */
static uint64_t       s_tc_feedback;    /* binds read live: texture is the target */

/* Bytes the sampler can read for this texture's first `levels` levels, 0
 * if it is not cacheable: not P8, whose palette is not in the key. */
static uint32_t tc_extent(const Texture *t, uint32_t levels)
{
    uint32_t n;
    if (!t->valid || !t->width || !t->height || t->color == NV2A_TEX_P8
            || (uint64_t)t->width * t->height > TC_MAX_TEXELS)
        return 0;
    n = nv2a_tex_extent(t->color, t->width, t->height, t->pitch, levels);
    /* A texture that is not all guest memory is not cached (fuzz_pb: the
     * fingerprint hashed an unmapped page past an offset near 4 GB). */
    return n && guest_span_ok(t->offset, n) ? n : 0;
}

/* The cached levels a stage samples: its mip chain, or level 0. */
static uint32_t stage_tc_levels(int n)
{
    return s_stage_mip[n].mip ? s_stage_mip[n].levels : 1u;
}

/* The texture's bytes, all of them.
 *
 * nv2a_pb_state.h's policy fingerprints the first and the last page, and
 * RECOMP_PB_FAST_AB showed that is not enough for one title: its attract
 * movie (YUY2, 1024x512) is letterboxed, so its first and last
 * pages are black bars that never change while the picture between them
 * does, and the cache kept showing an old frame. Hashing everything costs
 * ~0.1 ms per megabyte per flip, and the textures here total about that. */
static uint64_t tc_fingerprint(const Texture *t, uint32_t bytes)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset() + t->offset;
    return nv2a_tex_hash(mem, bytes, NV2A_TEX_HASH_SEED);
}

static TexCacheEntry *tc_bind(const Texture *t, uint32_t levels)
{
    uint32_t bytes = tc_extent(t, levels), gen = s_gpu.flips, i, l, tiles, texels;
    TexCacheEntry *e = NULL, *victim = &s_tc[0];
    uint64_t t0;

    if (!bytes)
        return NULL;
    /* YUY2/UYVY are movie frames, which the title's decoder thread rewrites
     * whenever it likes -- including between this bind and the draw, which
     * no per-flip or per-surface check can see (FAST_AB caught one: a whole
     * 1024x512 frame replaced mid-batch). They change every frame anyway, so
     * a cached copy buys nothing; read them live. */
    if (t->color == 0x24 || t->color == 0x25)
        return NULL;
    t0 = rt_now();
    s_tc_binds++;
    /* The level count is not part of the key: an entry holds level 0 first,
     * so one with the whole chain also serves a level-0-only bind of the
     * same texture (a stage that stops mipmapping, or another stage that
     * never did). One that holds fewer levels than asked is rebuilt in its
     * own slot, so the texture never has two entries duplicating level 0. */
    for (i = 0; i < TC_ENTRIES; i++) {
        TexCacheEntry *c = &s_tc[i];
        if (c->live && c->offset == t->offset && c->color == t->color
                && c->width == t->width && c->height == t->height
                && c->pitch == t->pitch) {
            if (c->levels >= levels)
                e = c;
            else
                victim = c;
            break;
        }
        if (!c->live || (victim->live && c->used < victim->used))
            victim = c;
    }
    if (e) {
        /* Re-check every level the entry holds, not only those asked for:
         * its fingerprint covers them all. */
        bytes = tc_extent(t, e->levels);
        if (e->gen != gen
                || surf_written_since(t->offset, t->offset + bytes) > e->wseq) {
            uint64_t fp = tc_fingerprint(t, bytes);
            s_tc_refp++;
            if (fp != e->fp) {
                memset(e->tile_ok, 0, e->tiles);
                e->fp = fp;
                s_tc_dropped++;
            }
            e->gen = gen;
            e->wseq = s_surf_wr_seq;
        }
    } else {
        e = victim;
        e->live = 0;
        s_tc_builds++;
        texels = tiles = 0;
        for (l = 0; l < levels; l++) {
            uint32_t w = nv2a_tex_level_dim(t->width, l), h = nv2a_tex_level_dim(t->height, l);
            e->lw[l] = w; e->lh[l] = h;
            e->ltex[l] = texels; e->ltile[l] = tiles;
            e->ltx[l] = (w + 7u) >> TC_TILE_LOG;
            e->lbyte[l] = nv2a_tex_level_offset(t->color, t->width, t->height, l);
            texels += w * h;
            tiles += e->ltx[l] * ((h + 7u) >> TC_TILE_LOG);
        }
        if (e->cap_texels < texels) {
            uint32_t *n = (uint32_t *)realloc(e->texels, (size_t)texels * 4u);
            if (!n) { s_rt.tex += rt_now() - t0; return NULL; }
            e->texels = n;
            e->cap_texels = texels;
        }
        if (e->cap_tiles < tiles) {
            uint8_t *n = (uint8_t *)realloc(e->tile_ok, tiles);
            if (!n) { s_rt.tex += rt_now() - t0; return NULL; }
            e->tile_ok = n;
            e->cap_tiles = tiles;
        }
        e->offset = t->offset; e->color = t->color;
        e->width = t->width; e->height = t->height; e->pitch = t->pitch;
        e->levels = levels;
        e->tiles = tiles;
        memset(e->tile_ok, 0, tiles);
        e->fp = tc_fingerprint(t, bytes);
        e->gen = gen;
        e->wseq = s_surf_wr_seq;
        e->live = 1;
    }
    e->used = ++s_tc_clock;
    s_rt.tex += rt_now() - t0;
    return e;
}

void nv2a_pb_exec_tc_stats(struct nv2a_pb_tc_stats *out)
{
    uint32_t i;
    memset(out, 0, sizeof *out);
    for (i = 0; i < TC_ENTRIES; i++)
        out->entries += s_tc[i].live != 0;
    out->binds = s_tc_binds;
    out->builds = s_tc_builds;
    /* Every counted bind either found an entry or built one. */
    out->hits = s_tc_binds - s_tc_builds;
    out->dropped = s_tc_dropped;
}

/* A tile's ready flag, read and published across raster threads: the
 * texels a filled flag guards must be visible before the flag is. */
#if defined(_MSC_VER) && !defined(__clang__)
static inline int tile_ready(const uint8_t *f)
{
    return ReadAcquire8((const volatile CHAR *)f);    /* winnt.h, any arch */
}
static inline void tile_publish(uint8_t *f)
{
    WriteRelease8((volatile CHAR *)f, 1);
}
#else
static inline int tile_ready(const uint8_t *f)
{
    return __atomic_load_n(f, __ATOMIC_ACQUIRE);
}
static inline void tile_publish(uint8_t *f)
{
    __atomic_store_n(f, (uint8_t)1, __ATOMIC_RELEASE);
}
#endif

/* Tile fills from raster threads take turns; the executor thread alone
 * binds, drops and resizes entries, between triangles. */
#if defined(_WIN32)
static SRWLOCK s_tc_lock = SRWLOCK_INIT;
#define TC_LOCK()   AcquireSRWLockExclusive(&s_tc_lock)
#define TC_UNLOCK() ReleaseSRWLockExclusive(&s_tc_lock)
#else
static pthread_mutex_t s_tc_lock = PTHREAD_MUTEX_INITIALIZER;
#define TC_LOCK()   pthread_mutex_lock(&s_tc_lock)
#define TC_UNLOCK() pthread_mutex_unlock(&s_tc_lock)
#endif

static void tc_fill_locked(TexCacheEntry *e, const Texture *t, uint32_t l,
                           uint32_t tile);

/* Tile `tile` (index within level l) of level l of entry e, whose level 0
 * is texture t. */
static void tc_fill(TexCacheEntry *e, const Texture *t, uint32_t l, uint32_t tile)
{
    TC_LOCK();
    if (!e->tile_ok[e->ltile[l] + tile])    /* another thread may have */
        tc_fill_locked(e, t, l, tile);
    TC_UNLOCK();
}

static void tc_fill_locked(TexCacheEntry *e, const Texture *t, uint32_t l,
                           uint32_t tile)
{
    uint32_t w = e->lw[l], h = e->lh[l];
    uint32_t x0 = (tile % e->ltx[l]) << TC_TILE_LOG;
    uint32_t y0 = (tile / e->ltx[l]) << TC_TILE_LOG;
    uint32_t x1 = x0 + 8u < w ? x0 + 8u : w;
    uint32_t y1 = y0 + 8u < h ? y0 + 8u : h;
    uint32_t x, y, *out = e->texels + e->ltex[l];
    uint64_t t0 = rt_now();
    Texture lt = *t;

    lt.offset += e->lbyte[l];
    lt.width = w;
    lt.height = h;
    for (y = y0; y < y1; y++)
        for (x = x0; x < x1; x++) {
            uint32_t texel = 0;
            sample_tex(&lt, x, y, &texel); /* cacheable formats always decode */
            out[(size_t)y * w + x] = texel;
        }
    tile_publish(&e->tile_ok[e->ltile[l] + tile]);
    s_tc_tiles_filled++;
    s_rt.tex += rt_now() - t0;
}

/* Texel (iu, iv) of level l, already wrapped, from the cache. */
static inline void texel_cached(TexCacheEntry *e, int n, uint32_t l, int iu, int iv,
                                float o[4])
{
    uint32_t tile = ((uint32_t)iv >> TC_TILE_LOG) * e->ltx[l] + ((uint32_t)iu >> TC_TILE_LOG);
    if (!tile_ready(&e->tile_ok[e->ltile[l] + tile]))
        tc_fill(e, &s_stage_tex[n], l, tile);
    rc_unpack_fast(e->texels[e->ltex[l] + (size_t)iv * e->lw[l] + (uint32_t)iu]
                   ^ s_stage_tex[n].sign_xor, o);
}

/* Level l of the stage-n entry e at (s, t), bilinear (lin) or nearest: the
 * live sampler's arithmetic on cached texels. Level 0 keeps the stage's
 * scale (texels for a linear texture); a further level is always swizzled
 * or DXT, so normalised.
 *
 * A bilinear tap whose weights are both 0 -- a pixel centre on a texel
 * centre, as in a 1:1 screen quad -- is that one texel: the four-tap blend
 * of the live sampler gives exactly it (the other taps are weighted by an
 * exact 0), so the other three are not read. */
static inline void fast_level(TexCacheEntry *e, int n, uint32_t l, int lin,
                              float s, float t, float o[4])
{
    const Texture *tx = &s_stage_tex[n];
    uint32_t w = e->lw[l], h = e->lh[l];
    float sw = l ? (float)w : s_stage_scale[n][0];
    float sh = l ? (float)h : s_stage_scale[n][1];
    int iu, iv;

    if (lin) {
        float wu, wv, c[4][4];
        int k;
        int u[2], v[2];
        tent_setup(sw, sh, s, t, &iu, &iv, &wu, &wv);
        u[0] = wrap_signed(iu, w, tx->addr_u);
        v[0] = wrap_signed(iv, h, tx->addr_v);
        if (wu == 0.0f && wv == 0.0f) {
            texel_cached(e, n, l, u[0], v[0], o);
            return;
        }
        u[1] = wrap_signed(iu + 1, w, tx->addr_u);
        v[1] = wrap_signed(iv + 1, h, tx->addr_v);
        if (u[1] == u[0] + 1 && v[1] == v[0] + 1
                && (u[0] & 7) != 7 && (v[0] & 7) != 7) {
            /* all four in one tile: one check, adjacent texels */
            uint32_t tile = ((uint32_t)v[0] >> TC_TILE_LOG) * e->ltx[l]
                          + ((uint32_t)u[0] >> TC_TILE_LOG);
            const uint32_t *p0;
            if (!tile_ready(&e->tile_ok[e->ltile[l] + tile]))
                tc_fill(e, tx, l, tile);
            p0 = &e->texels[e->ltex[l] + (size_t)v[0] * w + (uint32_t)u[0]];
            rc_unpack_fast(p0[0] ^ tx->sign_xor, c[0]);
            rc_unpack_fast(p0[1] ^ tx->sign_xor, c[1]);
            rc_unpack_fast(p0[w] ^ tx->sign_xor, c[2]);
            rc_unpack_fast(p0[w + 1] ^ tx->sign_xor, c[3]);
        } else {
            for (k = 0; k < 4; k++)
                texel_cached(e, n, l, u[k & 1], v[k >> 1], c[k]);
        }
        bilerp(c, wu, wv, o);
        return;
    }
    iu = wrap_signed((int)floorf(s * sw), w, tx->addr_u);
    iv = wrap_signed((int)floorf(t * sh), h, tx->addr_v);
    texel_cached(e, n, l, iu, iv, o);
}

/* stage_sample, reading texels from the cache when the stage has an entry.
 * A cube stage has none (fast_batch_setup) and samples live. */
static int stage_sample_fast(int n, const float tc[4], float q, const LodTri *L, unsigned px,
                             float o[4])
{
    TexCacheEntry *e = s_stage_tc[n];
    int mode = s_stage_mode[n];
    float s, t;

    if (!e || mode == 0 || mode == 4 || mode == 5 || s_stage_tex[n].border_bits
            || s_stage_tex[n].inset || s_stage_shadow[n] || s_stage_mip[n].sel
            || s_stage_volume[n])
        return stage_sample(n, tc, q, L, px, o);   /* a border, a volume, a shadow: live taps */
    if (L && s_stage_aniso[n] > 1) {               /* so does a stretched footprint */
        float off[ANISO_TAPS], wt[ANISO_TAPS], step[2], rho;
        if (aniso_taps(n, L, tc, q, px, off, wt, step, &rho) > 1)
            return stage_sample(n, tc, q, L, px, o);
    }
    s = tc[0]; t = tc[1];
    if (mode == 1 && tc[3] != 0.0f && tc[3] != 1.0f) {   /* 2D projective */
        s /= tc[3]; t /= tc[3];
    } else if (mode == 3) {                /* cube map mode, 2D texture */
        nv2a_cube_2d(tc, &s, &t);
        fast_level(e, n, 0, s_stage_tent[n], s, t, o);
        return 1;
    }
    if (s_stage_mip[n].mip) {              /* as stage_sample_mip */
        const StageMip *m = &s_stage_mip[n];
        float lod = stage_lod(n, L, tc, q), f, o1[4];
        int lin = lod > 0.0f ? m->min_lin : m->mag_lin;
        uint32_t l0, l1;
        nv2a_tex_mip_levels(m->mip, lod, m->levels, &l0, &l1, &f);
        fast_level(e, n, l0, lin, s, t, o);
        if (f > 0.0f) {
            fast_level(e, n, l1, lin, s, t, o1);
            mip_blend(o, o1, f);
        }
        return 1;
    }
    fast_level(e, n, 0, s_stage_tent[n], s, t, o);
    return 1;
}

/* (b) -------------------------------------------------------------------
 *
 * The combiner plan (nv2a_rc_plan_build, nv2a_combiner.c): decoded once per
 * batch, evaluated per pixel in place, bit-identical to rc_eval. */
static Nv2aRcPlan s_rcp;

static void rc_plan_build(void)
{
    float fog[4];

    /* What the reference loop builds before sampling: fog in r3, RGBA. */
    rc_load();
    rc_unpack(s_vsh.fog_color, fog);
    { float t_ = fog[0]; fog[0] = fog[2]; fog[2] = t_; }
    fog[3] = 1.0f;
    nv2a_rc_plan_build(&s_rcp, &s_rc, fog, s_vsh.fog_enable);
}

/* (c) ------------------------------------------------------------------- */

/* Everything a triangle's pixels need, computed once per triangle, so the
 * pixel loop can run over any subset of rows on any thread. */
typedef struct {
    const XfVert *a, *b, *c;
    uint8_t *mem;
    uint32_t bpp;
    float area, inv_w[3];
    ZPlane zp;
    float e0dx, e0dy, e1dx, e1dy, e2dx, e2dy;
    int minx, maxx, miny, maxy, use_z, use_s, use_rc, textured, unit_w;
    LodTri lod;
    struct nv2a_win_clip wc;            /* mode != 0: tested per pixel */
    int stip;                           /* polygon stipple on */
    const XfVert *fv;                   /* flat shading: this vertex's colours */
    FixTri ft;                          /* coverage (fixtri_row) */
    int rprim;                          /* s_rprim applies */
} FastTri;

/* Index of the lowest set bit of a non-zero word. */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static inline int ctz32(uint32_t v)
{
    unsigned long i;
    _BitScanForward(&i, v);
    return (int)i;
}
#else
static inline int ctz32(uint32_t v) { return __builtin_ctz(v); }
#endif

/* Rows y0, y0 + step, ... < maxy of triangle T. */
static void fast_rows(const FastTri *T, int y0, int step)
{
    const XfVert *a = T->a, *b = T->b, *c = T->c;
    const float area = T->area;
    const float e0dx = T->e0dx, e0dy = T->e0dy, e1dx = T->e1dx, e1dy = T->e1dy;
    const float e2dx = T->e2dx, e2dy = T->e2dy;
    const int minx = T->minx, maxx = T->maxx, use_z = T->use_z, use_s = T->use_s;
    const int use_rc = T->use_rc, late_z = use_rc && s_dotzw >= 0;
    float r[16][4];
    int x, y, n;

    if (use_rc)
        memcpy(r, s_rcp.tmpl, sizeof r);

    for (y = y0; y < T->maxy; y += step) {
        float py = (float)y + 0.5f;
        float p0 = py - a->y, p1 = py - b->y, p2 = py - c->y;
        int lo, hi;

        /* The columns the triangle covers: exact (fixtri_row). */
        fixtri_row(&T->ft, y, minx, maxx, &lo, &hi);
        if (hi <= lo)
            continue;

        for (x = lo; x < hi; x++) {
            float px = (float)x + 0.5f;
            float w0 = e0dx * p0 - e0dy * (px - a->x);
            float w1 = e1dx * p1 - e1dy * (px - b->x);
            float w2 = e2dx * p2 - e2dy * (px - c->x);
            float la, lb, lc, pa, pb, pc, ps, col[4], z = 0.0f;
            float *zp = NULL;
            uint8_t *sp = NULL;
            uint32_t argb, zs_op = 0;
            int k, zs = 0;

            if (T->rprim && !rprim_covers(x, y))
                continue;
            if (T->wc.mode && !nv2a_win_clip_pass(&T->wc, (uint32_t)x, (uint32_t)y))
                continue;
            if (T->stip && !nv2a_stipple_pass(s_vsh.stipple, (uint32_t)x, (uint32_t)y))
                continue;
            la = w1 / area; lb = w2 / area; lc = w0 / area;

            if (use_z) {
                z = zclamp_px(zplane_at(&T->zp, px, py, lb, lc));
                zp = &s_zbuf[(size_t)y * s_zbuf_w + (size_t)x];
            }
            if (use_s)
                sp = &s_sbuf[(size_t)y * s_zbuf_w + (size_t)x];
            if ((use_z || use_s) && !late_z
                    && (zs = zs_early(use_s, use_z, z, zp, sp, &zs_op)) == 1)
                continue;

            if (T->unit_w) {
                pa = la; pb = lb; pc = lc;           /* x * (1/1) == x */
            } else {
                pa = la * T->inv_w[0]; pb = lb * T->inv_w[1]; pc = lc * T->inv_w[2];
            }
            ps = pa + pb + pc;
            if (ps != 0.0f && ps != 1.0f) { pa /= ps; pb /= ps; pc /= ps; }

            if (T->fv)
                memcpy(col, T->fv->d0, sizeof col);
            else
                for (k = 0; k < 4; k++)
                    col[k] = pa * a->d0[k] + pb * b->d0[k] + pc * c->d0[k];

            if (use_rc) {
                float tc[4], tcs[4][4], dots[4];
                uint32_t d = s_rcp.dirty;
                while (d) {
                    int reg = ctz32(d);
                    memcpy(r[reg], s_rcp.tmpl[reg], sizeof r[reg]);
                    d &= d - 1;
                }
                memcpy(r[4], col, sizeof col);
                if (T->fv)
                    memcpy(r[5], T->fv->d1, sizeof r[5]);
                else
                    for (k = 0; k < 4; k++)
                        r[5][k] = pa * a->d1[k] + pb * b->d1[k] + pc * c->d1[k];
                if (s_rcp.fog_var)
                    r[3][3] = clamp01(vsh_fog_factor(nv2a_fog_interp(pa, a->fog, pb, b->fog, pc, c->fog)));
                if (s_dot_batch)
                    for (n = 0; n < 4; n++) {
                        for (k = 0; k < 4; k++)
                            tcs[n][k] = pa * a->t[n][k] + pb * b->t[n][k] + pc * c->t[n][k];
                        dots[n] = 0.0f;
                    }
                for (n = 0; n < 4; n++) {
                    if (s_dot_batch && dot_sample(n, tcs, r, dots, r[8 + n]))
                        continue;
                    if (!s_stage_mode[n]) {
                        /* NONE reads (0, 0, 0, 1): see stage_sample */
                        r[8 + n][0] = r[8 + n][1] = r[8 + n][2] = 0.0f;
                        r[8 + n][3] = 1.0f;
                        continue;
                    }
                    for (k = 0; k < 4; k++)
                        tc[k] = pa * a->t[n][k] + pb * b->t[n][k] + pc * c->t[n][k];
                    if (!stage_sample_fast(n, tc, ps, &T->lod, QUAD_PX(x, y), r[8 + n]))
                        break;                 /* CLIPPLANE killed the pixel */
                    if (s_stage_sign[n] && s_stage_mode[n] != 4 && s_stage_mode[n] != 5)
                        stage_signed_fix(n, r[8 + n]);
                }
                if (n < 4)
                    continue;
                r[12][3] = r[8][3];
                nv2a_rc_plan_eval(&s_rcp, r, col);
                if (late_z) {
                    z = dotzw_z(dots);
                    if ((use_z || use_s)
                            && (zs = zs_early(use_s, use_z, z, zp, sp, &zs_op)) == 1)
                        continue;
                }
            } else if (T->textured) {
                float tc[4], tx[4];
                for (k = 0; k < 4; k++)
                    tc[k] = pa * a->t[0][k] + pb * b->t[0][k] + pc * c->t[0][k];
                if (s_stage_mode[0]) {
                    if (!stage_sample_fast(0, tc, ps, &T->lod, QUAD_PX(x, y), tx))
                        continue;
                    for (k = 0; k < 4; k++)
                        col[k] *= tx[k];
                }
            }
            nv2a_csc_apply(nv2a_csc_mode(s_vsh.control0), col);   /* as raster_tri_xf */
            if (s_vsh.atest_enable && !alpha_test_pass(col[3])) {
                if (t_cnt) t_cnt->a_rejected++; else s_vsh.a_rejected++;
                continue;
            }
            if (zs == 2) {                 /* failed stencil or depth */
                stencil_apply(sp, zs_op);
                continue;
            }
            if (use_s)
                stencil_apply(sp, s_vsh.stencil_op[2]);
            if (use_z && s_vsh.depth_mask)
                *zp = z;
            argb = ((uint32_t)(clamp01(col[3]) * 255.0f + 0.5f) << 24)
                 | ((uint32_t)(clamp01(col[0]) * 255.0f + 0.5f) << 16)
                 | ((uint32_t)(clamp01(col[1]) * 255.0f + 0.5f) <<  8)
                 |  (uint32_t)(clamp01(col[2]) * 255.0f + 0.5f);
            put_pixel(T->mem, T->bpp, x, y, argb);
        }
    }
}

/* Worker threads for big triangles (upstream's xf_rows_parallel, on Win32
 * and POSIX threads).
 *
 * A full-screen pass is two triangles of 300,000 pixels through the
 * combiners, and it splits cleanly by row: a pixel reads and writes only its
 * own colour, depth and stencil, so interleaved rows on N threads need no
 * locking and give the same pixels as one thread. What they share is
 * handled apart: the counters go to a per-thread RasterCount (t_cnt) merged
 * afterwards, in the order one thread would have produced them; a texture
 * cache tile is filled under s_tc_lock and published with a release store.
 * A batch that samples the surface it draws into reads pixels other rows
 * write, so it stays on one thread (s_fast_serial), as does the reference
 * rasteriser. Small triangles stay on the executor thread, where waking
 * workers would cost more than it saves.
 * RECOMP_RASTER_THREADS=<n> sets the count (1 = off); the default leaves a
 * few cores for the title and the host. */
#define NV_RASTER_MAX_THREADS 16
#define NV_RASTER_MT_MIN_PIXELS 8192

static struct {
    int n;                                  /* threads incl. the caller */
    const FastTri *tri;
    /* One slot per thread, 128 bytes apart so no two threads' counters
     * share a cache line however the array happens to be aligned. */
    union { RasterCount c; char pad[128]; } cnt[NV_RASTER_MAX_THREADS];
#if defined(_WIN32)
    HANDLE start[NV_RASTER_MAX_THREADS], done;
    volatile LONG pending;
#else
    pthread_mutex_t mu;
    pthread_cond_t go, done;
    unsigned gen;
    int pending;
#endif
} s_pool;

/* Thread k's share: rows miny + k, miny + k + n, ... */
static void raster_share(int k)
{
    RasterCount *cn = &s_pool.cnt[k].c;
    memset(cn, 0, sizeof *cn);
    cn->pixel_max = s_gpu.pixel_max;
    cn->max_y = -1;
    t_cnt = cn;
    fast_rows(s_pool.tri, s_pool.tri->miny + k, s_pool.n);
    t_cnt = NULL;
}

#if defined(_WIN32)
static DWORD WINAPI raster_worker(LPVOID arg)
{
    int k = (int)(intptr_t)arg;
    for (;;) {
        WaitForSingleObject(s_pool.start[k], INFINITE);
        raster_share(k);
        if (InterlockedDecrement(&s_pool.pending) == 0)
            SetEvent(s_pool.done);
    }
    return 0;
}
#else
static void *raster_worker(void *arg)
{
    int k = (int)(intptr_t)arg;
    unsigned seen = 0;
    pthread_mutex_lock(&s_pool.mu);
    for (;;) {
        while (s_pool.gen == seen)
            pthread_cond_wait(&s_pool.go, &s_pool.mu);
        seen = s_pool.gen;
        pthread_mutex_unlock(&s_pool.mu);
        raster_share(k);
        pthread_mutex_lock(&s_pool.mu);
        if (--s_pool.pending == 0)
            pthread_cond_signal(&s_pool.done);
    }
    return NULL;
}
#endif

static int raster_pool_size(void)
{
    static int init;
    if (!init) {
        const char *e = recomp_env(RENV_RASTER_THREADS);
        int n, k, ncpu;
#if defined(_WIN32)
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        ncpu = (int)si.dwNumberOfProcessors;
#else
        ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
        init = 1;
        n = e ? atoi(e) : ncpu - 4;
        if (n < 1) n = 1;
        if (n > NV_RASTER_MAX_THREADS) n = NV_RASTER_MAX_THREADS;
#if defined(_WIN32)
        if (n > 1 && !(s_pool.done = CreateEventA(NULL, FALSE, FALSE, NULL)))
            n = 1;
        if (n > 1) {
            for (k = 0; k < n - 1; k++) {
                HANDLE h = NULL;
                s_pool.start[k] = CreateEventA(NULL, FALSE, FALSE, NULL);
                if (s_pool.start[k])
                    h = CreateThread(NULL, 0, raster_worker, (LPVOID)(intptr_t)k, 0, NULL);
                if (!h) { n = k + 1; break; }   /* workers 0..k-1 and the caller */
                CloseHandle(h);
            }
        }
#else
        if (n > 1) {
            pthread_mutex_init(&s_pool.mu, NULL);
            pthread_cond_init(&s_pool.go, NULL);
            pthread_cond_init(&s_pool.done, NULL);
            for (k = 0; k < n - 1; k++) {
                pthread_t th;
                if (pthread_create(&th, NULL, raster_worker, (void *)(intptr_t)k)) {
                    n = k + 1;
                    break;
                }
                pthread_detach(th);
            }
        }
#endif
        s_pool.n = n;
        if (n > 1)
            fprintf(stderr, "[GPU] raster: %d threads for triangles of %d+ pixels\n",
                    n, NV_RASTER_MT_MIN_PIXELS);
    }
    return s_pool.n;
}

/* The per-thread counters into the globals, as one thread would have left
 * them: sums, and the brightest pixel -- the first one, in raster order, of
 * the brightest colour, which is the one on the lowest row. */
static void raster_merge(int n)
{
    int k, best = -1;
    for (k = 0; k < n; k++) {
        const RasterCount *cn = &s_pool.cnt[k].c;
        s_gpu.pixels += cn->pixels;
        s_zpass_count += cn->zpass;
        s_vsh.z_rejected += cn->z_rejected;
        s_vsh.a_rejected += cn->a_rejected;
        if (cn->max_y < 0)
            continue;                      /* never beat the starting value */
        if (best < 0
                || (cn->pixel_max & 0x00FFFFFFu) > (s_pool.cnt[best].c.pixel_max & 0x00FFFFFFu)
                || ((cn->pixel_max & 0x00FFFFFFu) == (s_pool.cnt[best].c.pixel_max & 0x00FFFFFFu)
                    && cn->max_y < s_pool.cnt[best].c.max_y))
            best = k;
    }
    if (best >= 0)
        s_gpu.pixel_max = s_pool.cnt[best].c.pixel_max;
}

static void fast_rows_parallel(const FastTri *T)
{
    int n, k;
    long px = (long)(T->maxx - T->minx) * (T->maxy - T->miny);

    if (s_fast_serial || px < NV_RASTER_MT_MIN_PIXELS
            || (n = raster_pool_size()) <= 1 || T->maxy - T->miny < n) {
        fast_rows(T, T->miny, 1);
        return;
    }
    s_pool.tri = T;
#if defined(_WIN32)
    s_pool.pending = n - 1;
    for (k = 0; k < n - 1; k++)
        SetEvent(s_pool.start[k]);
    raster_share(n - 1);
    WaitForSingleObject(s_pool.done, INFINITE);
#else
    pthread_mutex_lock(&s_pool.mu);
    s_pool.pending = n - 1;
    s_pool.gen++;
    pthread_cond_broadcast(&s_pool.go);
    pthread_mutex_unlock(&s_pool.mu);
    raster_share(n - 1);
    pthread_mutex_lock(&s_pool.mu);
    while (s_pool.pending)
        pthread_cond_wait(&s_pool.done, &s_pool.mu);
    pthread_mutex_unlock(&s_pool.mu);
#endif
    (void)k;
    raster_merge(n);
}

static void raster_tri_xf_fast(const XfVert *a, const XfVert *b, const XfVert *c,
                               int textured)
{
    FastTri T;
    float area;
    int minx, maxx, miny, maxy;

    T.mem = (uint8_t *)xbox_GetMemoryOffset();
    T.bpp = surface_bpp();
    if (T.bpp != 4 && T.bpp != 2)
        return;
    if (!a->ok || !b->ok || !c->ok) {
        s_vsh.tris_clipped++;
        return;
    }
    area = (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
    if (area == 0.0f || !fixtri_setup(&T.ft, a->x, a->y, b->x, b->y, c->x, c->y))
        return;
    T.rprim = s_rprim.kind != 0;
    if (s_vsh.cull_enable) {
        int cw = area > 0.0f;
        int front = (s_vsh.front_face == 0x900) ? cw : !cw;
        if (recomp_env(RENV_PB_CULL_FLIP))
            front = !front;
        if ((s_vsh.cull_face == 0x405 && !front)
         || (s_vsh.cull_face == 0x404 && front)
         || s_vsh.cull_face == 0x408) {
            s_vsh.tris_culled++;
            return;
        }
    }
    if (!surface_begin_batch(T.mem))
        return;
    T.use_z = s_vsh.depth_enable && vsh_zbuf_ready();
    T.stip = s_vsh.stipple_en != 0;
    T.fv = s_vsh.shade_mode == 0x1D00u ? (s_flat_pv ? s_flat_pv : a) : NULL;
    T.use_s = vsh_stencil_ready();
    T.use_rc = vsh_rc_active();
    T.textured = textured;

    minx = (int)floorf(fminf(a->x, fminf(b->x, c->x)));
    maxx = (int)ceilf (fmaxf(a->x, fmaxf(b->x, c->x)));
    miny = (int)floorf(fminf(a->y, fminf(b->y, c->y)));
    maxy = (int)ceilf (fmaxf(a->y, fmaxf(b->y, c->y)));
    {   /* the surface clip and the window clip's box (nv2a_draw_rect_wc) */
        uint32_t dr[4];
        if (!nv2a_draw_rect_wc(&s_gpu, dr, &T.wc)) {
            dr[0] = dr[1] = 0; dr[2] = dr[3] = 0;
        }
        if (minx < (int)dr[0]) minx = (int)dr[0];
        if (miny < (int)dr[1]) miny = (int)dr[1];
        if (maxx > (int)dr[2]) maxx = (int)dr[2];
        if (maxy > (int)dr[3]) maxy = (int)dr[3];
    }
    if (minx >= maxx || miny >= maxy) {
        s_gpu.tris_skipped_offscreen++;
        return;
    }

    T.a = a; T.b = b; T.c = c;
    T.area = area;
    T.minx = minx; T.maxx = maxx; T.miny = miny; T.maxy = maxy;
    T.inv_w[0] = 1.0f / a->w; T.inv_w[1] = 1.0f / b->w; T.inv_w[2] = 1.0f / c->w;
    T.unit_w = a->w == 1.0f && b->w == 1.0f && c->w == 1.0f;
    if (!nv2a_tex_perspective(s_vsh.control0)) {  /* screen-linear (affine) */
        T.inv_w[0] = T.inv_w[1] = T.inv_w[2] = 1.0f;
        T.unit_w = 1;
    }
    lod_tri_setup(a, b, c, area, T.inv_w, &T.lod);
    zplane_setup(a, b, c, &T.zp);
    T.e0dx = b->x - a->x; T.e0dy = b->y - a->y;
    T.e1dx = c->x - b->x; T.e1dy = c->y - b->y;
    T.e2dx = a->x - c->x; T.e2dy = a->y - c->y;

    fast_rows_parallel(&T);

    s_vsh.tris++;
    s_gpu.tris_drawn++;
    s_gpu.drawn_offset = s_gpu.color_offset;
    surf_mark_written();
}

/* Per-batch setup for the fast path: cache entries for the sampled stages and
 * the combiner plan. */
static void fast_batch_setup(void)
{
    int n;
    s_fast_serial = 0;
    uint32_t lo = s_gpu.color_offset ? dma_resolve(s_gpu.color_offset) : 0;
    uint32_t hi = lo + (s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch;
    fast_init_tables();
    for (n = 0; n < 4; n++) {
        int mode = s_stage_mode[n];
        const Texture *t = &s_stage_tex[n];
        uint32_t lv = stage_tc_levels(n);
        s_stage_tc[n] = (mode != 0 && mode != 4 && mode != 5
                         && !(mode == 3 && t->face_stride))
                      ? tc_bind(t, lv) : NULL;
        /* A stage reading the surface this batch draws into sees its own
         * earlier pixels: the reference sampler reads memory as it changes,
         * a cached copy would not. A title fade can draw the two back
         * buffers with themselves as texture, and from the cache it
         * came out one step darker on ~4000 pixels per pass. Read those
         * live, like the reference does. */
        if (s_stage_tc[n] && lo && t->offset < hi
                && lo < t->offset + tc_extent(t, lv)) {
            s_stage_tc[n] = NULL;
            s_tc_feedback++;
        }
        /* Any stage that may read the target -- cached or not -- would see
         * pixels other rows are writing: draw that batch on one thread. */
        if (mode != 0 && mode != 4 && lo && t->valid && t->offset < hi
                && lo < t->offset + (t->face_stride ? 6u * t->face_stride
                        : nv2a_tex_extent(t->color, t->width, t->height, t->pitch, lv)))
            s_fast_serial = 1;
    }
    if (vsh_rc_active())
        rc_plan_build();
}

#define NV097_SET_TEXTURE_CONTROL0_M 0x1B0C

/* ---- Clipping -----------------------------------------------------------
 *
 * The XDK epilogue leaves oPos as (x/w * scale + offset, ..., w): screen
 * pixels, already divided, with the clip-space w beside them. Multiplying
 * back by w gives (x*w, y*w, z*w, w), which is an affine image of clip space
 * (the viewport offset times w is linear in w), so a point on an edge in clip
 * space is the same linear blend here, and Sutherland-Hodgman can run on it
 * directly. The divide's reciprocal is rcc, which keeps the sign, so this
 * holds for w < 0 too.
 *
 * Planes, in order:
 *   w >= CLIP_W_EPS                     the near plane the hardware clips to
 *   -CLIP_GUARD <= x, y <= CLIP_GUARD   a guard band, so a vertex just in
 *                                       front of the eye does not hand the
 *                                       edge functions 1e8-pixel operands
 *   clip_min <= z <= clip_max           SET_ZMIN_MAX_CONTROL's ZCLAMP_EN
 *                                       CULL: the NV2A culls fragments whose
 *                                       depth is outside SET_CLIP_MIN/MAX
 *                                       (raw window units; [0, zmax] until
 *                                       set), depth test on or off; screen z
 *                                       is affine in x, y, so clipping here
 *                                       is exactly that cull. W-buffered
 *                                       (CONTROL0 bit 16) the depth is w:
 *                                       clip_min <= w <= clip_max, affine in
 *                                       clip space too. CLAMP: no plane; the
 *                                       depth is clamped to the range per
 *                                       pixel (s_zclamp) [verified: hw_goldens
 *                                       zminmax_Ctrl_*, depth test off]
 *
 * Before any plane, CULL_NEAR_FAR (bit 0) drops a triangle whose three
 * window z are all below clip_min or all above clip_max -- z even when
 * W-buffered, and under CLAMP too [verified: zminmax_Ctrl_NEARFAR_ZCLAMP,
 * _WBuf_NEARFAR_ZCULL drop whole quads by z; per triangle, not per quad,
 * guess]. CULL_IGNORE_W (bit 8) changed nothing in those scenes.
 *
 * A triangle with all three vertices inside every plane goes to the
 * rasteriser untouched, so nothing that drew before changes by a bit. Only
 * the vertices clipping creates are interpolated; the polygon is fanned from
 * its first vertex, which keeps its winding, so culling still sees the
 * triangle's real facing. Attributes blend linearly in clip space, exactly as
 * the hardware's clipper does.
 *
 * RECOMP_PB_CLIP=0 restores the old rule (drop any triangle with a vertex at
 * w <= 0 or beyond 1e6 pixels), for before/after comparisons.
 */
#define CLIP_W_EPS  1.0e-5f
#define CLIP_GUARD  16384.0f
#define CLIP_MAXV   16

typedef struct { XfVert v; float h[4]; } ClipVert;

static uint64_t s_clip_tris, s_clip_out, s_clip_gone, s_clip_unusable;
static uint64_t s_clip_why[4];
static uint64_t s_clip_origin;     /* clipped tris with all three at screen (0, 0) */      /* tris clipped: some w<=0, all w<=0, guard, z */

static int clip_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_PB_CLIP);
        on = !(e && e[0] == '0');
    }
    return on;
}

static float clip_dist(const ClipVert *p, int plane)
{
    switch (plane) {
    case 0:  return p->h[3] - CLIP_W_EPS;
    case 1:  return p->h[0] + CLIP_GUARD * p->h[3];
    case 2:  return CLIP_GUARD * p->h[3] - p->h[0];
    case 3:  return p->h[1] + CLIP_GUARD * p->h[3];
    case 4:  return CLIP_GUARD * p->h[3] - p->h[1];
    case 5:  return s_zr_w ? p->h[3] - s_zr_lo : p->h[2] - s_zr_lo * p->h[3];
    default: return s_zr_w ? s_zr_hi - p->h[3] : s_zr_hi * p->h[3] - p->h[2];
    }
}

static int clip_inside_all(const XfVert *v, int nplanes)
{
    if (!(v->w >= CLIP_W_EPS))
        return 0;
    if (fabsf(v->x) > CLIP_GUARD || fabsf(v->y) > CLIP_GUARD)
        return 0;
    if (nplanes > 5) {
        const float d = s_zr_w ? v->w : v->z;
        if (!(d >= s_zr_lo && d <= s_zr_hi))
            return 0;
    }
    return 1;
}

static void clip_lerp(const ClipVert *a, const ClipVert *b, float t, ClipVert *o,
                      int plane)
{
    int k, n;
    if (!(t >= 0.0f)) t = 0.0f;
    if (t > 1.0f)     t = 1.0f;
    o->v.fog = a->v.fog + t * (b->v.fog - a->v.fog);
    for (k = 0; k < 4; k++) {
        o->h[k] = a->h[k] + t * (b->h[k] - a->h[k]);
        o->v.d0[k] = a->v.d0[k] + t * (b->v.d0[k] - a->v.d0[k]);
        o->v.d1[k] = a->v.d1[k] + t * (b->v.d1[k] - a->v.d1[k]);
        for (n = 0; n < 4; n++)
            o->v.t[n][k] = a->v.t[n][k] + t * (b->v.t[n][k] - a->v.t[n][k]);
    }
    /* Put the new vertex exactly on the plane. The blend alone can miss by
     * more than the plane's own margin: w = 1e-5 between w = -168 and w = 415
     * is below a float's resolution there, and came out as 8e-15 or 0, which
     * the divide below turned into NaN. */
    switch (plane) {
    case 0: o->h[3] = CLIP_W_EPS;               break;
    case 1: o->h[0] = -CLIP_GUARD * o->h[3];    break;
    case 2: o->h[0] =  CLIP_GUARD * o->h[3];    break;
    case 3: o->h[1] = -CLIP_GUARD * o->h[3];    break;
    case 4: o->h[1] =  CLIP_GUARD * o->h[3];    break;
    case 5:
        if (s_zr_w) o->h[3] = s_zr_lo; else o->h[2] = s_zr_lo * o->h[3];
        break;
    default:
        if (s_zr_w) o->h[3] = s_zr_hi; else o->h[2] = s_zr_hi * o->h[3];
        break;
    }
    o->v.w = o->h[3];
    o->v.x = o->h[0] / o->h[3];
    o->v.y = o->h[1] / o->h[3];
    o->v.z = o->h[2] / o->h[3];
    o->v.ok = 1;
}

/* SET_TEXTURE_ADDRESS's CYLWRAP bits (nv2a_cylwrap_mask): stage n's
 * coordinate component k wraps around a cylinder, so each triangle's b and c
 * take the value within half a unit of a's (+-1), the short way round the
 * seam, before anything is interpolated. Returns whether it changed any. */
static int cylwrap_tri(const XfVert **a, const XfVert **b, const XfVert **c,
                       XfVert *va, XfVert *vb, XfVert *vc)
{
    int n, k, any = 0;
    for (n = 0; n < 4; n++) {
        const uint32_t m = nv2a_cylwrap_mask(s_tex_reg[(0x40u * n + 0x08u) / 4]);
        for (k = 0; k < 4; k++) {
            float ta;
            if (!(m & (1u << k)))
                continue;
            if (!any) {
                *va = **a; *vb = **b; *vc = **c;
                *a = va; *b = vb; *c = vc;
                any = 1;
            }
            ta = va->t[n][k];
            vb->t[n][k] = nv2a_cylwrap_near(vb->t[n][k], ta);
            vc->t[n][k] = nv2a_cylwrap_near(vc->t[n][k], ta);
        }
    }
    return any;
}

/* SET_LIGHT_TWO_SIDE_ENABLE: a triangle facing away from the viewer takes
 * oB0/oB1 for its colours (and its flat vertex's) [verified: hw goldens
 * Lighting_Two_Sided]. Facing as culling decides it (raster_tri_xf), from
 * the homogeneous positions, so a triangle crossing w = 0 is judged as its
 * visible part is. Returns whether it swapped them into va..vc (and fv). */
static int two_side_tri(const XfVert **a, const XfVert **b, const XfVert **c,
                        XfVert *va, XfVert *vb, XfVert *vc, XfVert *fv)
{
    const XfVert *p = *a, *q = *b, *r = *c;
    double ax = (double)p->x * p->w, ay = (double)p->y * p->w, aw = p->w;
    double bx = (double)q->x * q->w, by = (double)q->y * q->w, bw = q->w;
    double cx = (double)r->x * r->w, cy = (double)r->y * r->w, cw = r->w;
    double det = ax * (by * cw - bw * cy) - ay * (bx * cw - bw * cx) + aw * (bx * cy - by * cx);
    int front;

    if (!s_vsh.two_side || det == 0.0 || det != det)
        return 0;
    front = (s_vsh.front_face == 0x900) ? det > 0.0 : det < 0.0;
    if (recomp_env(RENV_PB_CULL_FLIP))
        front = !front;
    if (front)
        return 0;
    *va = *p; *vb = *q; *vc = *r;
    memcpy(va->d0, p->b0, sizeof va->d0); memcpy(va->d1, p->b1, sizeof va->d1);
    memcpy(vb->d0, q->b0, sizeof vb->d0); memcpy(vb->d1, q->b1, sizeof vb->d1);
    memcpy(vc->d0, r->b0, sizeof vc->d0); memcpy(vc->d1, r->b1, sizeof vc->d1);
    *a = va; *b = vb; *c = vc;
    if (s_flat_pv) {
        *fv = *s_flat_pv;
        memcpy(fv->d0, s_flat_pv->b0, sizeof fv->d0);
        memcpy(fv->d1, s_flat_pv->b1, sizeof fv->d1);
        s_flat_pv = fv;
    }
    return 1;
}

static void clip_tri_one(const XfVert *a, const XfVert *b, const XfVert *c,
                         int textured, int fast);

/* Whether the batch's triangles take a W-buffered polygon offset slope, and a
 * triangle's (nv2a_wbuf_slope), in raw w; x and y at the surface's stored
 * size, as vsh_transform leaves them. */
static int wbuf_slope_on(void)
{
    return s_vsh.poly_offset && s_vsh.poly_factor != 0.0f && s_vsh.depth_enable
        && (s_vsh.control0 & (1u << 16)) && s_vsh.clip_max > 0.0f;
}

static float wbuf_slope_offset(float ax, float ay, float aw, float bx, float by, float bw,
                               float cx, float cy, float cw)
{
    const float x[3] = { ax, bx, cx }, y[3] = { ay, by, cy }, w[3] = { aw, bw, cw };
    struct nv2a_win_clip wc;
    uint32_t dr[4];

    if (!nv2a_draw_rect_wc(&s_gpu, dr, &wc))
        return 0.0f;
    return s_vsh.poly_factor * nv2a_wbuf_slope(x, y, w, dr);
}

static void clip_tri(const XfVert *a, const XfVert *b, const XfVert *c,
                     int textured, int fast)
{
    XfVert bv[4];
    const XfVert *pv = s_flat_pv;

    if (s_vsh.two_side && a->ok && b->ok && c->ok
            && two_side_tri(&a, &b, &c, &bv[0], &bv[1], &bv[2], &bv[3])) {
        clip_tri_one(a, b, c, textured, fast);
        s_flat_pv = pv;
        return;
    }
    clip_tri_one(a, b, c, textured, fast);
}

static void clip_tri_one(const XfVert *a, const XfVert *b, const XfVert *c,
                         int textured, int fast)
{
    static ClipVert buf[2][CLIP_MAXV];
    const XfVert *in3[3];
    ClipVert *src = buf[0], *dst = buf[1];
    XfVert cw[3];
    int nplanes = s_zr_cull ? 7 : 5;
    int n = 3, plane, i, k;

    if (!a->ok || !b->ok || !c->ok) {
        s_clip_unusable++;
        s_vsh.tris_clipped++;
        return;
    }
    if (textured)
        cylwrap_tri(&a, &b, &c, &cw[0], &cw[1], &cw[2]);
    s_wtri_off = s_zr_w && !s_wtri_seg && wbuf_slope_on() ? wbuf_slope_offset(a->x, a->y, a->w, b->x, b->y, b->w,
                                                               c->x, c->y, c->w) : 0.0f;
    if (!clip_enabled()) {
        /* The old rule. */
        if (!(a->w > 0.0f && b->w > 0.0f && c->w > 0.0f
              && fabsf(a->x) < 1.0e6f && fabsf(a->y) < 1.0e6f
              && fabsf(b->x) < 1.0e6f && fabsf(b->y) < 1.0e6f
              && fabsf(c->x) < 1.0e6f && fabsf(c->y) < 1.0e6f)) {
            s_vsh.tris_clipped++;
            return;
        }
        if (fast) raster_tri_xf_fast(a, b, c, textured);
        else      raster_tri_xf(a, b, c, textured);
        return;
    }
    if (s_zr_nearfar && a->ok && b->ok && c->ok
            && ((a->z < s_zr_lo && b->z < s_zr_lo && c->z < s_zr_lo)
                || (a->z > s_zr_hi && b->z > s_zr_hi && c->z > s_zr_hi))) {
        s_zr_nearfar_culled++;              /* CULL_NEAR_FAR */
        s_vsh.tris_clipped++;
        return;
    }
    if (clip_inside_all(a, nplanes) && clip_inside_all(b, nplanes)
            && clip_inside_all(c, nplanes)) {
        if (fast) raster_tri_xf_fast(a, b, c, textured);
        else      raster_tri_xf(a, b, c, textured);
        return;
    }

    s_clip_tris++;
    {
        int behind = (a->w < CLIP_W_EPS) + (b->w < CLIP_W_EPS) + (c->w < CLIP_W_EPS);
        if (behind == 3)      s_clip_why[1]++;
        else if (behind)      s_clip_why[0]++;
        else if (fabsf(a->x) > CLIP_GUARD || fabsf(a->y) > CLIP_GUARD
              || fabsf(b->x) > CLIP_GUARD || fabsf(b->y) > CLIP_GUARD
              || fabsf(c->x) > CLIP_GUARD || fabsf(c->y) > CLIP_GUARD)
                              s_clip_why[2]++;
        else                  s_clip_why[3]++;
    }
    if (a->x == 0.0f && a->y == 0.0f && b->x == 0.0f && b->y == 0.0f
            && c->x == 0.0f && c->y == 0.0f)
        s_clip_origin++;
    in3[0] = a; in3[1] = b; in3[2] = c;
    for (i = 0; i < 3; i++) {
        src[i].v = *in3[i];
        src[i].h[0] = in3[i]->x * in3[i]->w;
        src[i].h[1] = in3[i]->y * in3[i]->w;
        src[i].h[2] = in3[i]->z * in3[i]->w;
        src[i].h[3] = in3[i]->w;
    }

    for (plane = 0; plane < nplanes && n >= 3; plane++) {
        float d[CLIP_MAXV];
        int m = 0, any_out = 0;
        for (i = 0; i < n; i++) {
            d[i] = clip_dist(&src[i], plane);
            any_out |= !(d[i] >= 0.0f);
        }
        if (!any_out)
            continue;
        for (i = 0; i < n && m < CLIP_MAXV - 1; i++) {
            const ClipVert *p = &src[i], *q = &src[(i + 1) % n];
            float dp = d[i], dq = d[(i + 1) % n];
            int pin = dp >= 0.0f, qin = dq >= 0.0f;
            if (pin)
                dst[m++] = *p;
            if (pin != qin)
                clip_lerp(p, q, dp / (dp - dq), &dst[m++], plane);
        }
        n = m;
        { ClipVert *t = src; src = dst; dst = t; }
    }
    if (recomp_env(RENV_CLIP_TRACE)) {
        static int shown;
        /* Skip the triangles a program put wholly at the screen origin; they
         * have no area either way and drown out the rest. */
        int origin = a->x == 0.0f && a->y == 0.0f && b->x == 0.0f
                  && b->y == 0.0f && c->x == 0.0f && c->y == 0.0f;
        if (!origin && shown++ < 60) {
            fprintf(stderr, "  [CLIP] in (%.1f %.1f %.4g w %.4g) (%.1f %.1f %.4g w %.4g)"
                            " (%.1f %.1f %.4g w %.4g) -> %d verts:",
                    a->x, a->y, a->z, a->w, b->x, b->y, b->z, b->w,
                    c->x, c->y, c->z, c->w, n);
            for (k = 0; k < n; k++)
                fprintf(stderr, " (%.1f %.1f %.4g w %.4g)", src[k].v.x,
                        src[k].v.y, src[k].v.z, src[k].v.w);
            fprintf(stderr, "\n");
        }
    }
    if (n < 3) {
        s_clip_gone++;
        s_vsh.tris_clipped++;
        return;
    }
    for (k = 1; k + 1 < n; k++) {
        s_clip_out++;
        if (fast) raster_tri_xf_fast(&src[0].v, &src[k].v, &src[k + 1].v, textured);
        else      raster_tri_xf(&src[0].v, &src[k].v, &src[k + 1].v, textured);
    }
}

/* ── Polygon line and point modes, on the CPU ─────────────────────────────
 *
 * SET_FRONT/BACK_POLYGON_MODE (nv2a_poly_mode): a polygon facing the viewer
 * takes the front mode, one facing away the back mode, after culling. Each
 * primitive (triangle, quad, the whole polygon) is walked as the console
 * sees it: a quad's or polygon's outline has no diagonal, and in TRIANGLES,
 * QUADS and POLYGON an edge (a point) is drawn when the flag of the vertex
 * it starts at is on (nv2a_prim_edge_flags; Edge_flag goldens). Facing is
 * the sign of the polygon's area on screen, the rule raster_tri_xf culls
 * by. Lines and points, these and the POINTS / LINES / LINE_STRIP /
 * LINE_LOOP primitives, cover the hardware's pixels (nv2a_line_covers, a
 * point the square of its size; s_rprim), drawn as a quad a little larger by
 * the triangle rasterisers with culling and the polygon stipple off (lines
 * and points are not stippled); the attributes are interpolated between the
 * two ends, the colour flat from the provoking vertex under FLAT. A
 * primitive with a vertex the program could not place is not drawn as a
 * line or point (the fill path clips it). */
typedef struct {
    int  (*xy)(void *ctx, uint32_t i, float *x, float *y);
    void (*fill)(void *ctx, uint32_t a, uint32_t b, uint32_t c, uint32_t pv);
    void (*line)(void *ctx, uint32_t a, uint32_t b, uint32_t pv);
    void (*point)(void *ctx, uint32_t a, uint32_t pv);
    void *ctx;
} PolyOps;

static int poly_modes_on(void)
{
    return nv2a_prim_is_poly(s_gpu.prim)
        && (nv2a_poly_mode(s_vsh.poly_mode_front) != NV2A_POLY_FILL
         || nv2a_poly_mode(s_vsh.poly_mode_back) != NV2A_POLY_FILL);
}

/* The batch's n vertices, by position (s_draw_edge's numbering). */
static void poly_walk(uint32_t n, const PolyOps *o)
{
    static uint32_t *pl;
    static uint32_t pl_cap;
    const uint32_t prim = s_gpu.prim;
    const int flags = nv2a_prim_edge_flags(prim), first = s_vsh.flat_first != 0;
    const int edge_all = nv2a_edge_flag(&s_vsh);
    const int pmf = nv2a_poly_mode(s_vsh.poly_mode_front);
    const int pmb = nv2a_poly_mode(s_vsh.poly_mode_back);
    uint32_t vl4[4], *vl = vl4, m, i, i0 = 0, step, last, k;

    switch (prim) {
    case NV_PRIM_TRIANGLES:      m = 3; step = 3; last = 2; break;
    case NV_PRIM_TRIANGLE_STRIP: m = 3; step = 1; last = 2; break;
    case NV_PRIM_TRIANGLE_FAN:   m = 3; step = 1; last = 1; i0 = 1; break;
    case NV_PRIM_QUADS:          m = 4; step = 4; last = 3; break;
    case NV_PRIM_QUAD_STRIP:     m = 4; step = 2; last = 3; break;
    case NV_PRIM_POLYGON:
        if (n < 3)
            return;
        if (n > pl_cap) {
            uint32_t *g = (uint32_t *)realloc(pl, (size_t)n * sizeof *g);
            if (!g)
                return;
            pl = g;
            pl_cap = n;
        }
        for (k = 0; k < n; k++)
            pl[k] = k;
        vl = pl;
        m = n;
        step = n;
        last = n - 1;
        break;
    default:
        return;
    }
    for (i = i0; i + last < n; i += step) {
        float area = 0.0f, x0, y0, x1, y1;
        uint32_t pv = nv2a_provoking(prim, i, first);
        int cw, front, mode, ok = 1;

        switch (prim) {
        case NV_PRIM_TRIANGLE_STRIP:     /* odd triangles turned back */
            vl4[0] = (i & 1) ? i + 1 : i;
            vl4[1] = (i & 1) ? i : i + 1;
            vl4[2] = i + 2;
            break;
        case NV_PRIM_TRIANGLE_FAN:
            vl4[0] = 0; vl4[1] = i; vl4[2] = i + 1;
            break;
        case NV_PRIM_QUAD_STRIP:
            /* from i + 1: the fill's fan takes the v1-v2 diagonal */
            vl4[0] = i + 1; vl4[1] = i + 3; vl4[2] = i + 2; vl4[3] = i;
            break;
        case NV_PRIM_POLYGON:
            break;
        default:
            for (k = 0; k < m; k++)
                vl4[k] = i + k;
            break;
        }
        for (k = 0; k < m && ok; k++) {
            ok = o->xy(o->ctx, vl[k], &x0, &y0) && o->xy(o->ctx, vl[(k + 1) % m], &x1, &y1);
            area += x0 * y1 - x1 * y0;
        }
        if (!ok || area == 0.0f || area != area)
            continue;
        cw = area > 0.0f;
        front = (s_vsh.front_face == 0x900) ? cw : !cw;
        if (recomp_env(RENV_PB_CULL_FLIP))
            front = !front;
        if (s_vsh.cull_enable && ((s_vsh.cull_face == 0x405 && !front)
                               || (s_vsh.cull_face == 0x404 && front)
                               || s_vsh.cull_face == 0x408)) {
            s_vsh.tris_culled++;
            continue;
        }
        mode = front ? pmf : pmb;
        for (k = 0; k < m; k++) {
            int on = !flags || (s_draw_edge ? s_draw_edge[vl[k]] != 0 : edge_all);
            if (mode == NV2A_POLY_FILL) {
                if (k + 2 < m)
                    o->fill(o->ctx, vl[0], vl[k + 1], vl[k + 2], pv);
            } else if (!on) {
                continue;
            } else if (mode == NV2A_POLY_LINE) {
                o->line(o->ctx, vl[k], vl[(k + 1) % m], pv);
            } else {
                o->point(o->ctx, vl[k], pv);
            }
        }
    }
}

/* The quad, a0 b0 b1 a1 in cx, cy, that holds the line from p to q of width
 * w (pixels; q == p: the point of side w around p), with s_rprim set to the
 * pixels it covers. Positions in pixels of the stored surface, snapped to
 * 1/16 (nv2a_snap16). Returns 0 when there is nothing to draw. */
#define RPRIM_MAX_COORD 16777216.0f       /* 2^24 px: fix16 x 16 x AA x4 stays in int64 */

static int rprim_quad(float px, float py, float qx, float qy, int point, float w,
                      float cx[4], float cy[4])
{
    if (!(w > 0.0f) || !(w < RPRIM_MAX_COORD))
        return 0;
    /* A position that is not finite, or millions of pixels off the surface
     * (a vertex at w ~ 0), has no 1/16-pixel fixed-point form: llrintf gave
     * INT64_MIN and the AA scale overflowed (fuzz_pb, UBSan). Not drawn. */
    if (!(fabsf(px) < RPRIM_MAX_COORD && fabsf(py) < RPRIM_MAX_COORD
          && fabsf(qx) < RPRIM_MAX_COORD && fabsf(qy) < RPRIM_MAX_COORD))
        return 0;
    if (point) {
        float r = w * 0.5f + RPRIM_MARGIN;
        cx[0] = px - r; cy[0] = py - r;
        cx[1] = px + r; cy[1] = py - r;
        cx[2] = px + r; cy[2] = py + r;
        cx[3] = px - r; cy[3] = py + r;
        s_rprim.kind = 2;
        s_rprim.ax = fix16(px); s_rprim.ay = fix16(py);
        s_rprim.lw = fix16(w);
        return 1;
    }
    if (!nv2a_line_quad(px, py, qx, qy, w, 0.0f, RPRIM_MARGIN, cx, cy))
        return 0;                        /* no length */
    s_rprim.kind = 1;
    s_rprim.ax = fix16(px); s_rprim.ay = fix16(py);
    s_rprim.bx = fix16(qx); s_rprim.by = fix16(qy);
    s_rprim.lw = (int64_t)llrintf(w * 8.0f);
    return 1;
}

/* A point's size in pixels, as the GPU paths have it (nv2a_vp_consts_fill,
 * d3d8_vsh_glsl.c [verified there against xemu]): SET_POINT_SIZE; a
 * program's own oPts.x under POINT_PARAMS_ENABLE; the fixed-function
 * formula on the eye distance its program leaves in oPts.x; at least 1. */
static float point_size_px(float opts)
{
    float size = (float)s_vsh.point_size / 8.0f, ps;
    int prog = (s_vsh.mode & 3u) != 0 && !s_vsh.ff_prog;
    const float *pp = s_vsh.point_params;

    ps = prog ? (size <= 0.0f ? 1.0f : size) : (size < 1.0f ? 1.0f : size);
    if (s_vsh.point_params_en && prog) {
        ps = opts;
    } else if (s_vsh.point_params_en && s_vsh.ff_prog) {
        float d = opts, mn = fminf(pp[7], 63.875f), mx = fminf(pp[3] + mn, 63.875f);
        ps = (1.0f / sqrtf(pp[0] + pp[1] * d + pp[2] * d * d) + pp[6]) * pp[3] + pp[7];
        ps = ps < mn ? mn : ps > mx ? mx : ps;
    }
    return ps >= 1.0f ? ps : 1.0f;       /* NaN too */
}

/* The program path's operations (raster_batch_vsh_one). */
typedef struct {
    const XfVert *xv;
    int textured, fast;
} XfPolyCtx;

static int xf_poly_xy(void *ctx, uint32_t i, float *x, float *y)
{
    const XfVert *v = &((const XfPolyCtx *)ctx)->xv[i];
    *x = v->x;
    *y = v->y;
    return v->ok && v->w > 0.0f;
}

static void xf_poly_fill(void *ctx, uint32_t a, uint32_t b, uint32_t c, uint32_t pv)
{
    const XfPolyCtx *C = (const XfPolyCtx *)ctx;
    s_flat_pv = &C->xv[pv];
    clip_tri(&C->xv[a], &C->xv[b], &C->xv[c], C->textured, C->fast);
}

/* A line from a to b (b == a: a point) as two triangles, culling and the
 * stipple off. */
static void xf_seg(const XfVert *va, const XfVert *vb, int point, const XfVert *pv,
                   int textured, int fast)
{
    XfVert q[4];
    float cx[4], cy[4];
    int k, cull = s_vsh.cull_enable;
    uint32_t stip = s_vsh.stipple_en, two = s_vsh.two_side;

    if (!va->ok || !vb->ok || !(va->w > 0.0f) || !(vb->w > 0.0f))
        return;
    if (!rprim_quad(va->x, va->y, vb->x, vb->y, point,
                    point ? va->psize : nv2a_line_width(&s_vsh), cx, cy))
        return;
    for (k = 0; k < 4; k++) {
        q[k] = (k == 0 || k == 3) ? *va : *vb;
        q[k].x = cx[k];
        q[k].y = cy[k];
    }
    s_flat_pv = pv;
    s_vsh.cull_enable = 0;
    s_vsh.stipple_en = 0;
    s_vsh.two_side = 0;                 /* a line or point has no back [guess] */
    s_wtri_seg = 1;
    clip_tri(&q[0], &q[1], &q[2], textured, fast);
    clip_tri(&q[0], &q[2], &q[3], textured, fast);
    s_wtri_seg = 0;
    s_vsh.cull_enable = cull;
    s_vsh.stipple_en = stip;
    s_vsh.two_side = two;
    s_rprim.kind = 0;
}

static void xf_poly_seg(const XfPolyCtx *C, uint32_t a, uint32_t b, uint32_t pv)
{
    xf_seg(&C->xv[a], &C->xv[b], a == b, &C->xv[pv], C->textured, C->fast);
}

static void xf_poly_line(void *ctx, uint32_t a, uint32_t b, uint32_t pv)
{
    xf_poly_seg((const XfPolyCtx *)ctx, a, b, pv);
}

static void xf_poly_point(void *ctx, uint32_t a, uint32_t pv)
{
    xf_poly_seg((const XfPolyCtx *)ctx, a, a, pv);
}

static void raster_batch_vsh_one(void)
{
    /* One transformed vertex per index, grown to the largest batch so far
     * rather than sized to NV_MAX_INDICES (60 MB at 120 bytes an index). */
    static XfVert *xv;
    static uint32_t xv_cap;
    uint32_t i, n = s_gpu.idx_count, a;
    uint32_t before = s_gpu.tris_drawn, plen;
    int textured, fast = pb_fast();

    if (n > xv_cap) {
        XfVert *grown = (XfVert *)realloc(xv, (size_t)n * sizeof *xv);
        if (!grown) {
            s_xv_fail++;
            return;
        }
        xv = grown;
        xv_cap = n;
    }

    s_vsh.batches_prog++;
    surf_log_note();
    plen = vsh_note_program();
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].size)
            s_vsh.fmt_seen[a][s_gpu.attr[a].type & 7]++;

    {
        uint64_t t0 = rt_now();
        for (i = 0; i < n; i++)
            vsh_transform(s_gpu.idx[i], &xv[i]);
        s_rt.xform += rt_now() - t0;
    }
    if (recomp_env(RENV_VSH_ZLOG) && s_vsh.batches_prog < 1200 && n)
        fprintf(stderr, "  [ZLOG] batch %u colour 0x%X depth %d func 0x%X mask %d"
                        " poly %d %g %g | v0 z %g w %g tex 0x%X fmt %02X\n",
                s_vsh.batches_prog, s_gpu.color_offset, s_vsh.depth_enable,
                s_vsh.depth_func, s_vsh.depth_mask, s_vsh.poly_offset,
                s_vsh.poly_factor, s_vsh.poly_bias, xv[0].z, xv[0].w,
                s_gpu.tex.offset, s_gpu.tex.color);
    /* The first three batches of every program, whatever its length: a
     * 7-slot transform (MM3's front end) is as much 3D as a 49-slot one, and
     * the old test (more than 12 slots, six batches in all) left MM3's
     * stretched batches unseen. */
    if (recomp_env(RENV_VSH_TRACE) && s_vsh_cur >= 0
            && s_vsh_progs[s_vsh_cur].batches <= 3) {
        {
            float v[NV2A_VSH_INPUTS][4];
            fprintf(stderr, "  [VSH] 3D batch: program %08X len %u: prim %u n %u start %u"
                            " v0 type %u size %u stride %u"
                            " c58 %g %g %g %g c59 %g %g %g %g\n",
                    s_vsh_progs[s_vsh_cur].hash, plen, s_gpu.prim, n, s_vsh.start,
                    s_gpu.attr[0].type, s_gpu.attr[0].size, s_gpu.attr[0].stride,
                    s_vsh.c[58][0], s_vsh.c[58][1], s_vsh.c[58][2], s_vsh.c[58][3],
                    s_vsh.c[59][0], s_vsh.c[59][1], s_vsh.c[59][2], s_vsh.c[59][3]);
            for (i = 0; i < n && i < 6; i++) {
                vsh_inputs(s_gpu.idx[i], v);
                fprintf(stderr, "  [VSH]   v%u idx %u in v0 %g %g %g %g ->"
                                " (%g, %g, %g, w %g) ok %d\n", i, s_gpu.idx[i],
                        v[0][0], v[0][1], v[0][2], v[0][3],
                        xv[i].x, xv[i].y, xv[i].z, xv[i].w, xv[i].ok);
            }
        }
    }
    if (n)
        memcpy(s_vsh_last_d0, xv[0].d0, sizeof s_vsh_last_d0), s_vsh_last_v0 = xv[0];

    {
        uint32_t ctl0 = s_tex_reg[(NV097_SET_TEXTURE_CONTROL0_M - NV_TEX_FIRST) / 4];
        int stage_on = !s_tex_set[(NV097_SET_TEXTURE_CONTROL0_M - NV_TEX_FIRST) / 4]
                    || (ctl0 & (1u << 30));
        uint64_t t0 = rt_now();
        textured = stage_on && s_gpu.tex.valid;
        vsh_build_stages();
        if (s_stage_mode[0] && (s_stage_tex[0].color == 0x24 || s_stage_tex[0].color == 0x25))
            s_rt.yuv_batches++;
        if (fast)
            fast_batch_setup();
        if (vsh_rc_active()) s_vsh.batches_rc++; else s_vsh.batches_norc++;
        if (textured) {
            s_gpu.batches_textured++;
            note_texture_use();
        } else {
            s_gpu.batches_no_tex++;
        }
        s_rt.setup += rt_now() - t0;
    }

    /* PV: the provoking vertex of the triangle or quad at i, whose colours
     * a flat-shaded one takes (nv2a_provoking). */
#define RASTER_TRI(p, q, r_, t) clip_tri(p, q, r_, t, fast)
#define PV(i_) (s_flat_pv = &xv[nv2a_provoking(s_gpu.prim, (i_), s_vsh.flat_first != 0)])
    if (poly_modes_on()) {
        XfPolyCtx C;
        PolyOps o;
        C.xv = xv;
        C.textured = textured;
        C.fast = fast;
        o.xy = xf_poly_xy;
        o.fill = xf_poly_fill;
        o.line = xf_poly_line;
        o.point = xf_poly_point;
        o.ctx = &C;
        poly_walk(n, &o);
    } else switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < n; i += 3) {
            PV(i);
            RASTER_TRI(&xv[i], &xv[i+1], &xv[i+2], textured);
        }
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        /* Odd triangles of a strip are wound the other way; swap two of them
         * back so culling sees one winding for the whole strip. */
        for (i = 0; i + 2 < n; i++) {
            PV(i);
            if (i & 1)
                RASTER_TRI(&xv[i+1], &xv[i], &xv[i+2], textured);
            else
                RASTER_TRI(&xv[i], &xv[i+1], &xv[i+2], textured);
        }
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < n; i++) {
            PV(i);
            RASTER_TRI(&xv[0], &xv[i], &xv[i+1], textured);
        }
        break;
    case NV_PRIM_QUADS:
        for (i = 0; i + 3 < n; i += 4) {
            PV(i);
            RASTER_TRI(&xv[i], &xv[i+1], &xv[i+2], textured);
            RASTER_TRI(&xv[i], &xv[i+2], &xv[i+3], textured);
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        /* Each quad split on the v1-v2 diagonal, (i, i+1, i+2) and (i+1, i+3, i+2), as a
         * triangle strip [verified: Shade_model QuadStrip_Smooth goldens; xemu
         * glsl/geom.c emits the same pair]. */
        for (i = 0; i + 3 < n; i += 2) {
            PV(i);
            RASTER_TRI(&xv[i], &xv[i+1], &xv[i+2], textured);
            RASTER_TRI(&xv[i+1], &xv[i+3], &xv[i+2], textured);
        }
        break;
    case NV_PRIM_POINTS:
        for (i = 0; i < n; i++)
            xf_seg(&xv[i], &xv[i], 1, &xv[i], textured, fast);
        break;
    case NV_PRIM_LINES:
        for (i = 0; i + 1 < n; i += 2)
            xf_seg(&xv[i], &xv[i+1], 0,
                   &xv[nv2a_provoking(s_gpu.prim, i, s_vsh.flat_first != 0)], textured, fast);
        break;
    case NV_PRIM_LINE_STRIP:
    case NV_PRIM_LINE_LOOP:
        /* the loop closes from the last vertex to the first */
        for (i = 0; i + 1 < n; i++)
            xf_seg(&xv[i], &xv[i+1], 0,
                   &xv[nv2a_provoking(s_gpu.prim, i, s_vsh.flat_first != 0)], textured, fast);
        if (s_gpu.prim == NV_PRIM_LINE_LOOP && n > 2)
            xf_seg(&xv[n-1], &xv[0], 0, &xv[s_vsh.flat_first ? n - 1 : 0], textured, fast);
        break;
    default:
        break;
    }
    s_flat_pv = NULL;
#undef PV
#undef RASTER_TRI
    if (textured)
        s_vsh.tris_textured += s_gpu.tris_drawn - before;

    if (recomp_env(RENV_VSH_TRACE)) {
        static int shown;
        if (shown < 24 && n) {
            shown++;
            fprintf(stderr, "  [VSH] batch prim %u n %u start %u tex %d:"
                            " v0 -> (%.1f, %.1f, %.4g, w %.4g) d0 %.2f %.2f %.2f %.2f"
                            " t0 %.3f %.3f ok %d\n",
                    s_gpu.prim, n, s_vsh.start, textured,
                    xv[0].x, xv[0].y, xv[0].z, xv[0].w,
                    xv[0].d0[0], xv[0].d0[1], xv[0].d0[2], xv[0].d0[3],
                    xv[0].t[0][0], xv[0].t[0][1], xv[0].ok);
        }
    }

    if (s_gpu.tris_drawn != before && s_drawn_dumps < FB_DUMP_AFTER_DRAW) {
        s_drawn_dumps++;
        dump_surface_bmp();
    }
    /* Longer than the pretransformed passthroughs (7 and 10 slots): a real
     * transform. Dump every 400th such batch, first included, up to 12, so a
     * run that reaches 3D leaves frames of it behind. */
    if (plen > 12 && s_gpu.tris_drawn != before) {
        s_vsh.batches_3d++;
        if (s_vsh.batches_3d % 400 == 1 && s_vsh.dumps_3d < 12) {
            s_vsh.dumps_3d++;
            fprintf(stderr, "  [VSH] 3D batch %u (program len %u): dumping\n",
                    s_vsh.batches_3d, plen);
            dump_surface_bmp();
        }
    }
}

/* RECOMP_PB_FAST_AB=1: every program-mode batch twice, from the same starting
 * surface and depth buffer -- the reference loop, then RECOMP_PB_FAST -- and
 * the two compared byte for byte (colour surface), bit for bit (depth) and
 * counter for counter. The fast result is kept. Per batch rather than per
 * frame because runs are not deterministic per flip index.
 *
 * ponytail: the texture-use and program tables count each batch twice. */
static uint64_t s_fab_batches, s_fab_bad, s_fab_bad_px, s_fab_bad_z, s_fab_bad_ctr;

static void fast_ab_summary(const char *why)
{
    fprintf(stderr, "[FAST-AB] %s: %llu batches compared, %llu mismatched"
                    " (%llu px, %llu with depth, %llu with counters);"
                    " cache %llu binds, %llu refingerprints, %llu dropped,"
                    " %llu tiles decoded, %llu read live (texture is the"
                    " target)\n", why,
            (unsigned long long)s_fab_batches, (unsigned long long)s_fab_bad,
            (unsigned long long)s_fab_bad_px, (unsigned long long)s_fab_bad_z,
            (unsigned long long)s_fab_bad_ctr, (unsigned long long)s_tc_binds,
            (unsigned long long)s_tc_refp, (unsigned long long)s_tc_dropped,
            (unsigned long long)s_tc_tiles_filled,
            (unsigned long long)s_tc_feedback);
}

static void raster_batch_fast_ab(void)
{
    static uint8_t *save, *ref;
    static float *zsave, *zref;
    static uint8_t *ssave, *sref;
    static size_t cap, zcap, scap;
    static struct nv2a_pb_gpu gpu0, gpu_ref;
    static struct nv2a_pb_vsh vsh0, vsh_ref;
    uint32_t zpass0, zpass_ref;
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    size_t size = (size_t)(s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch, zn = 0, sn = 0, k;
    uint32_t bpp = surface_bpp(), bad_px = 0, first = 0;
    int dumps = s_drawn_dumps, zbad, cbad;

    if (!size || !surface_begin_batch(mem) || (bpp != 4 && bpp != 2)) {
        raster_batch_vsh_one();
        return;
    }
    if (size > cap) {
        save = (uint8_t *)realloc(save, size);
        ref  = (uint8_t *)realloc(ref, size);
        cap = save && ref ? size : 0;
        if (!cap) { raster_batch_vsh_one(); return; }
    }
    if (s_vsh.depth_enable && vsh_zbuf_ready())
        zn = (size_t)s_zbuf_w * s_zbuf_h;
    if (zn > zcap) {
        zsave = (float *)realloc(zsave, zn * sizeof(float));
        zref  = (float *)realloc(zref, zn * sizeof(float));
        zcap = zsave && zref ? zn : 0;
        if (!zcap) { raster_batch_vsh_one(); return; }
    }
    if (vsh_stencil_ready())
        sn = (size_t)s_zbuf_w * s_zbuf_h;
    if (sn > scap) {
        ssave = (uint8_t *)realloc(ssave, sn);
        sref  = (uint8_t *)realloc(sref, sn);
        scap = ssave && sref ? sn : 0;
        if (!scap) { raster_batch_vsh_one(); return; }
    }
    memcpy(save, s_surface, size);
    if (zn) memcpy(zsave, s_zbuf, zn * sizeof(float));
    if (sn) memcpy(ssave, s_sbuf, sn);
    gpu0 = s_gpu; vsh0 = s_vsh; zpass0 = s_zpass_count;

    /* reference */
    s_fast_force = 0;
    s_drawn_dumps = FB_DUMP_AFTER_DRAW;
    s_vsh.dumps_3d = 12;
    raster_batch_vsh_one();
    s_drawn_dumps = dumps;
    surface_begin_batch(mem);
    memcpy(ref, s_surface, size);
    if (zn) memcpy(zref, s_zbuf, zn * sizeof(float));
    if (sn) memcpy(sref, s_sbuf, sn);
    gpu_ref = s_gpu; vsh_ref = s_vsh; zpass_ref = s_zpass_count;

    /* fast, from the same start */
    memcpy(s_surface, save, size);
    if (zn) memcpy(s_zbuf, zsave, zn * sizeof(float));
    if (sn) memcpy(s_sbuf, ssave, sn);
    s_gpu = gpu0; s_vsh = vsh0; s_zpass_count = zpass0;
    s_fast_force = 1;
    raster_batch_vsh_one();
    s_fast_force = -1;
    surface_begin_batch(mem);

    s_fab_batches++;
    if (memcmp(ref, s_surface, size))
        for (k = 0; k + bpp <= size; k += bpp)
            if (memcmp(ref + k, s_surface + k, bpp)) {
                if (!bad_px++) first = (uint32_t)k;
            }
    zbad = (zn && memcmp(zref, s_zbuf, zn * sizeof(float)))
        || (sn && memcmp(sref, s_sbuf, sn));   /* "depth" covers stencil */
    cbad = gpu_ref.pixels != s_gpu.pixels || gpu_ref.pixel_max != s_gpu.pixel_max
        || gpu_ref.tris_drawn != s_gpu.tris_drawn
        || gpu_ref.tris_skipped_offscreen != s_gpu.tris_skipped_offscreen
        || vsh_ref.tris != s_vsh.tris || vsh_ref.tris_culled != s_vsh.tris_culled
        || vsh_ref.tris_clipped != s_vsh.tris_clipped
        || vsh_ref.z_rejected != s_vsh.z_rejected
        || vsh_ref.a_rejected != s_vsh.a_rejected
        || zpass_ref != s_zpass_count;
    if (bad_px || zbad || cbad) {
        s_fab_bad++;
        s_fab_bad_px += bad_px;
        s_fab_bad_z += zbad != 0;
        s_fab_bad_ctr += cbad != 0;
        if (s_fab_bad <= 8) {
            uint32_t rv = 0, fv = 0;
            if (bad_px) { memcpy(&rv, ref + first, bpp); memcpy(&fv, s_surface + first, bpp); }
            fprintf(stderr, "[FAST-AB] MISMATCH batch %llu flip %u prim %u n %u:"
                            " %u px differ, first (%u, %u) ref 0x%08X fast 0x%08X;"
                            " depth %s; counters %s (px %llu/%llu zrej %llu/%llu"
                            " arej %llu/%llu tris %u/%u) | tex %08X fmt %02X %ux%u"
                            " rc %d ctl 0x%X mode %d,%d,%d,%d\n",
                    (unsigned long long)s_fab_batches, s_gpu.flips, s_gpu.prim,
                    s_gpu.idx_count, bad_px,
                    (uint32_t)((first % s_gpu.pitch) / bpp), (uint32_t)(first / s_gpu.pitch),
                    rv, fv, zbad ? "DIFFERS" : "same", cbad ? "DIFFER" : "same",
                    (unsigned long long)gpu_ref.pixels, (unsigned long long)s_gpu.pixels,
                    (unsigned long long)vsh_ref.z_rejected, (unsigned long long)s_vsh.z_rejected,
                    (unsigned long long)vsh_ref.a_rejected, (unsigned long long)s_vsh.a_rejected,
                    vsh_ref.tris, s_vsh.tris,
                    s_stage_tex[0].offset, s_stage_tex[0].color,
                    s_stage_tex[0].width, s_stage_tex[0].height,
                    vsh_rc_active(), s_vsh.rc_ctl,
                    s_stage_mode[0], s_stage_mode[1], s_stage_mode[2], s_stage_mode[3]);
            {   /* Is the cached copy what memory holds now? */
                TexCacheEntry *e = s_stage_tc[0];
                uint32_t u, v, stale = 0, seen = 0, tv;
                if (e)
                    for (v = 0; v < e->height; v++)
                        for (u = 0; u < e->width; u++) {
                            uint32_t tile = (v >> TC_TILE_LOG) * e->ltx[0] + (u >> TC_TILE_LOG);
                            if (!e->tile_ok[tile]) continue;
                            seen++;
                            if (sample_tex(&s_stage_tex[0], u, v, &tv)
                                    && tv != e->texels[(size_t)v * e->width + u])
                                stale++;
                        }
                fprintf(stderr, "[FAST-AB]   target 0x%08X base 0x%08X; stage 0 cache %s,"
                                " %u of %u decoded texels stale; wseq %u written %u gen %u flips %u\n",
                        s_gpu.color_offset, s_gpu.color_base, e ? "bound" : "none",
                        stale, seen, e ? e->wseq : 0,
                        e ? surf_written_since(e->offset, e->offset + tc_extent(&s_stage_tex[0], e->levels)) : 0,
                        e ? e->gen : 0, s_gpu.flips);
            }
        }
    }
    if (s_fab_batches % 2000 == 0)
        fast_ab_summary("running");
}

static void raster_batch_vsh(void)
{
    static int ab = -1;
    if (ab < 0) {
        const char *e = recomp_env(RENV_PB_FAST_AB);
        ab = e && e[0] && e[0] != '0';
    }
    if (ab)
        raster_batch_fast_ab();
    else
        raster_batch_vsh_one();
}


static void vsh_report(void)
{
    int i;
    uint32_t a, t;

    fprintf(stderr, "[VSH] mode 0x%X (set %u) | program: %u dwords, %u loads,"
                    " %u starts, start %u | constants: %u dwords, %u loads |"
                    " viewport %u dwords, ff-matrix %u dwords\n",
            s_vsh.mode, s_vsh.mode_sets, s_vsh.prog_dwords, s_vsh.prog_loads,
            s_vsh.prog_starts, s_vsh.start, s_vsh.const_dwords,
            s_vsh.const_loads, s_vsh.vp_dwords, s_vsh.ff_matrix_dwords);
    fprintf(stderr, "[VSH] batches: %u program, %u fixed-function; %u vertices"
                    " run (%u unusable); %u tris drawn (%u textured), %u culled,"
                    " %u dropped (clipped away or unusable), %llu pixels depth-rejected%s\n",
            s_vsh.batches_prog, s_vsh.batches_fixed, s_vsh.verts_run,
            s_vsh.verts_bad, s_vsh.tris, s_vsh.tris_textured, s_vsh.tris_culled,
            s_vsh.tris_clipped, (unsigned long long)s_vsh.z_rejected,
            vsh_enabled() ? "" : "  [pb_vsh=0: path off]");
    /* Whether the title needs fixed-function skinning or lighting at all
     * (counted over every fixed-function batch), and how many of them the
     * program drew with it. */
    fprintf(stderr, "[VSH] fixed-function skinning and lighting: %u batches under"
                    " SET_SKIN_MODE, %u under SET_LIGHTING_ENABLE (%u with a local"
                    " or spot light, up to %u lights); %u drawn as the program with"
                    " them, %u with lights dropped to fit\n",
            s_ff_skin_batches, s_ff_lit_batches, s_ff_lit_local_batches,
            s_ff_lit_max_lights, s_ff_skinlit_prog_batches, s_ff_lit_dropped);
    tex_log_report();
    fprintf(stderr, "[VSH] clipping %s: %llu tris clipped (%llu partly behind"
                    " the eye, %llu wholly behind, %llu guard band, %llu z) ->"
                    " %llu drawn pieces, %llu clipped away; %llu with an unusable"
                    " vertex; %llu had all three vertices at screen (0, 0)\n",
            clip_enabled() ? "on" : "OFF (pb_clip=0)",
            (unsigned long long)s_clip_tris, (unsigned long long)s_clip_why[0],
            (unsigned long long)s_clip_why[1], (unsigned long long)s_clip_why[2],
            (unsigned long long)s_clip_why[3], (unsigned long long)s_clip_out,
            (unsigned long long)s_clip_gone, (unsigned long long)s_clip_unusable,
            (unsigned long long)s_clip_origin);
    fprintf(stderr, "[VSH] viewport offset %.2f %.2f %.2f %.2f scale %.2f %.2f"
                    " %.2f %.2f | c58 %.2f %.2f %.2f c59 %.2f %.2f %.2f |"
                    " cull %d face 0x%X front 0x%X | depth %d func 0x%X mask %d"
                    " | surface fmt 0x%X zeta 0x%X, %u clears (%u with Z),"
                    " %llu depth buffer evictions\n",
            s_vsh.vp_off[0], s_vsh.vp_off[1], s_vsh.vp_off[2], s_vsh.vp_off[3],
            s_vsh.vp_scale[0], s_vsh.vp_scale[1], s_vsh.vp_scale[2], s_vsh.vp_scale[3],
            s_vsh.c[58][0], s_vsh.c[58][1], s_vsh.c[58][2],
            s_vsh.c[59][0], s_vsh.c[59][1], s_vsh.c[59][2],
            s_vsh.cull_enable, s_vsh.cull_face, s_vsh.front_face,
            s_vsh.depth_enable, s_vsh.depth_func, s_vsh.depth_mask,
            s_gpu.format, s_vsh.zeta_offset, s_vsh.clears_seen, s_vsh.zclears,
            (unsigned long long)s_zbc.evictions);
    for (a = 0; a < NV_VERTEX_ATTRS; a++) {
        int any = 0;
        for (t = 0; t < 8; t++) any |= s_vsh.fmt_seen[a][t] != 0;
        if (!any) continue;
        fprintf(stderr, "[VSH]   v%-2u batches by type:", a);
        for (t = 0; t < 8; t++)
            if (s_vsh.fmt_seen[a][t])
                fprintf(stderr, " %s=%u",
                        t == 0 ? "ub_d3d" : t == 1 ? "s1" : t == 2 ? "f"
                        : t == 4 ? "ub_ogl" : t == 5 ? "s32k" : t == 6 ? "cmp" : "?",
                        s_vsh.fmt_seen[a][t]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "[VSH] combiners: %u batches evaluated, %u fixed MODULATE%s;"
                    " ctl 0x%X fcw 0x%08X/0x%08X; alpha test %d func 0x%X ref %u"
                    " (%llu px rejected); fog %d\n",
            s_vsh.batches_rc, s_vsh.batches_norc,
            recomp_env(RENV_PB_RC) && recomp_env(RENV_PB_RC)[0] == '0'
                ? " [pb_rc=0]" : "",
            s_vsh.rc_ctl, s_vsh.rc_fcw0, s_vsh.rc_fcw1, s_vsh.atest_enable,
            s_vsh.atest_func, s_vsh.atest_ref,
            (unsigned long long)s_vsh.a_rejected, s_vsh.fog_enable);
    for (a = 0; a < 4; a++) {
        fprintf(stderr, "[VSH]   stage %u shader modes (batches):", a);
        for (t = 0; t < 32; t++)
            if (s_vsh.stage_mode_seen[a][t])
                fprintf(stderr, " %u=%u", t, s_vsh.stage_mode_seen[a][t]);
        fprintf(stderr, "\n");
    }
    if (s_fab_batches)
        fast_ab_summary("total");
    if (s_vsh_ab_batches)
        fprintf(stderr, "[VSH] A/B vs screen-space path: %llu batches, %llu differ,"
                        " %llu px differ\n",
                (unsigned long long)s_vsh_ab_batches,
                (unsigned long long)s_vsh_ab_diff_batches,
                (unsigned long long)s_vsh_ab_diff_px);
    for (i = 0; i < s_vsh_prog_count; i++)
        fprintf(stderr, "[VSH]   program %08X start %u len %u: %u batches\n",
                s_vsh_progs[i].hash, s_vsh_progs[i].start, s_vsh_progs[i].len,
                s_vsh_progs[i].batches);
}

/* RECOMP_PB_VSH_AB=1: draw every program-mode batch twice, the old
 * screen-space way and through the vertex program, keep the program result,
 * and count the pixels where the two disagree. This is the before/after check
 * on the intro, made per batch inside one run so movie timing cannot move it. */
static int s_vsh_ab_inner;

static void raster_batch(void);

static void ab_write_bmp(const char *path, const uint8_t *surf, uint32_t bpp)
{
    uint32_t w = s_gpu.clip_x + s_gpu.clip_w, h = s_gpu.clip_y + s_gpu.clip_h, x, y;
    uint32_t row = w * 3, pad = (4 - (row & 3)) & 3, fsz = 54 + (row + pad) * h;
    uint8_t hdr[54] = {0}, px[3], z[3] = {0};
    FILE *f = fopen(path, "wb");
    if (!f)
        return;
    hdr[0] = 'B'; hdr[1] = 'M'; memcpy(hdr + 2, &fsz, 4); hdr[10] = 54;
    hdr[14] = 40; memcpy(hdr + 18, &w, 4); memcpy(hdr + 22, &h, 4);
    hdr[26] = 1; hdr[28] = 24;
    fwrite(hdr, 1, 54, f);
    for (y = h; y-- > 0; ) {
        const uint8_t *r = surf + (size_t)y * s_gpu.pitch;
        for (x = 0; x < w; x++) {
            if (bpp == 4) {
                px[0] = r[x*4]; px[1] = r[x*4+1]; px[2] = r[x*4+2];
            } else {
                uint16_t t = ((const uint16_t *)r)[x];
                px[0] = (uint8_t)((t & 0x1F) << 3);
                px[1] = (uint8_t)(((t >> 5) & 0x3F) << 2);
                px[2] = (uint8_t)((t >> 11) << 3);
            }
            fwrite(px, 1, 3, f);
        }
        fwrite(z, 1, pad, f);
    }
    fclose(f);
}

static void raster_batch_ab(void)
{
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();
    static uint8_t *save, *old;
    static size_t cap;
    size_t size = (size_t)(s_gpu.clip_y + s_gpu.clip_h) * s_gpu.pitch, k;
    uint32_t bpp = surface_bpp(), diff = 0, maxd = 0;
    int dumps = s_drawn_dumps;
    uint64_t zrej0;

    if (!size || !surface_begin_batch(mem) || (bpp != 4 && bpp != 2)) {
        raster_batch_vsh();
        return;
    }
    if (size > cap) {
        save = (uint8_t *)realloc(save, size);
        old  = (uint8_t *)realloc(old, size);
        cap = save && old ? size : 0;
        if (!cap) { raster_batch_vsh(); return; }
    }
    memcpy(save, s_surface, size);
    s_vsh_ab_inner = 1;
    s_drawn_dumps = FB_DUMP_AFTER_DRAW;
    raster_batch();                        /* old path */
    s_drawn_dumps = dumps;
    s_vsh_ab_inner = 0;
    surface_begin_batch(mem);
    memcpy(old, s_surface, size);
    memcpy(s_surface, save, size);
    zrej0 = s_vsh.z_rejected;
    raster_batch_vsh();
    surface_begin_batch(mem);
    for (k = 0; k + bpp <= size; k += bpp) {
        uint32_t d = 0, c;
        for (c = 0; c < (bpp == 4 ? 3u : 2u); c++) {
            int e = (int)s_surface[k + c] - (int)old[k + c];
            if (e < 0) e = -e;
            if ((uint32_t)e > d) d = (uint32_t)e;
        }
        if (d > 2) diff++;
        if (d > maxd) maxd = d;
    }
    s_vsh_ab_batches++;
    if (diff) {
        /* RECOMP_PB_VSH_AB_DUMP=<prefix>: both versions of the first
         * differing batch per texture, as <prefix>NNN_old/new.bmp. */
        const char *pre = recomp_env(RENV_PB_VSH_AB_DUMP);
        static uint32_t seen[16];
        static int nseen;
        int j, have = 0;
        for (j = 0; j < nseen; j++) have |= seen[j] == s_gpu.tex.offset;
        static int zdumps;
        int zd = pre && s_vsh.z_rejected != zrej0 && zdumps < 4;
        zdumps += zd;
        if ((pre && !have && nseen < 16) || zd) {
            char path[512];
            if (!have && nseen < 16)
                seen[nseen++] = s_gpu.tex.offset;
            snprintf(path, sizeof path, "%s%03llu_old.bmp", pre,
                     (unsigned long long)s_vsh_ab_batches);
            ab_write_bmp(path, old, bpp);
            snprintf(path, sizeof path, "%s%03llu_new.bmp", pre,
                     (unsigned long long)s_vsh_ab_batches);
            ab_write_bmp(path, s_surface, bpp);
        }
        s_vsh_ab_diff_batches++;
        s_vsh_ab_diff_px += diff;
        static int zshown;
        int zlog = s_vsh.z_rejected != zrej0 && zshown < 24;
        zshown += zlog;
        if (s_vsh_ab_diff_batches <= 16 || s_vsh_ab_diff_batches % 64 == 0 || zlog
                || (pre && !have && nseen <= 16 && seen[nseen - 1] == s_gpu.tex.offset))
            fprintf(stderr, "  [VSH-AB] batch %llu prim %u n %u: %u px differ"
                            " (max %u); d0 %.2f %.2f %.2f %.2f tex %08X fmt %02X"
                            " %ux%u blend %u %X/%X | z %.4g w %.4g zrej %llu"
                            " t0 %.3f %.3f | colour 0x%X zeta 0x%X; last Z clear"
                            " colour 0x%X zeta 0x%X %u batches ago\n",
                    (unsigned long long)s_vsh_ab_batches, s_gpu.prim,
                    s_gpu.idx_count, diff, maxd,
                    s_vsh_last_d0[0], s_vsh_last_d0[1], s_vsh_last_d0[2],
                    s_vsh_last_d0[3], s_gpu.tex.offset, s_gpu.tex.color,
                    s_gpu.tex.width, s_gpu.tex.height, s_gpu.blend_enable,
                    s_gpu.blend_sfactor, s_gpu.blend_dfactor,
                    s_vsh_last_v0.z, s_vsh_last_v0.w,
                    (unsigned long long)(s_vsh.z_rejected - zrej0),
                    s_vsh_last_v0.t[0][0], s_vsh_last_v0.t[0][1],
                    s_gpu.color_offset, s_vsh.zeta_offset, s_vsh.zclear_color_off,
                    s_vsh.zclear_zeta_off, s_vsh.batches_prog - s_vsh.zclear_batch);
    }
}

/* The screen-space path's polygon-mode operations (raster_batch; poly_walk,
 * raster_indexed): positions are attribute 0 as given. */
static int ff_poly_xy(void *ctx, uint32_t i, float *x, float *y)
{
    float p[4];
    (void)ctx;
    if (!fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], p))
        return 0;
    *x = p[0];
    *y = p[1];
    return 1;
}

static void ff_poly_fill(void *ctx, uint32_t a, uint32_t b, uint32_t c, uint32_t pv)
{
    (void)ctx;
    raster_indexed(s_gpu.idx[a], s_gpu.idx[b], s_gpu.idx[c], vertex_color(s_gpu.idx[pv]));
}

/* A line from a to b (b == a: a point) as two triangles, culling and the
 * stipple off (rprim_quad). */
static void ff_poly_seg(uint32_t a, uint32_t b, uint32_t pv)
{
    float pa[4], pb[4], ua[2], ub[2], ca[4], cb[4], cx[4], cy[4];
    float q[4][2], col[4][4], uv[4][2], t0[3][2], t1[3][2], c0[3][4], c1[3][4];
    uint32_t ia = s_gpu.idx[a], ib = s_gpu.idx[b], argb = vertex_color(s_gpu.idx[pv]);
    uint32_t stip = s_vsh.stipple_en;
    int cull = s_vsh.cull_enable, textured, k;

    if (!fetch_attr(&s_gpu.attr[0], ia, pa) || !fetch_attr(&s_gpu.attr[0], ib, pb))
        return;
    pa[0] = nv2a_snap16(pa[0]); pa[1] = nv2a_snap16(pa[1]);
    pb[0] = nv2a_snap16(pb[0]); pb[1] = nv2a_snap16(pb[1]);
    if (!rprim_quad(pa[0], pa[1], pb[0], pb[1], a == b,
                    a == b ? point_size_px(0.0f) : nv2a_line_width(&s_vsh), cx, cy))
        return;
    {   /* raster_tri_ff takes 1x pixels and scales them to the surface's */
        uint32_t fx, fy;
        nv2a_aa_factor(s_gpu.format, &fx, &fy);
        s_rprim.ax *= fx; s_rprim.bx *= fx;
        s_rprim.ay *= fy; s_rprim.by *= fy;
        if (s_rprim.kind == 2)
            s_rprim.lw *= fx;
    }
    textured = fetch_texcoord(ia, ua) && fetch_texcoord(ib, ub);
    if (!fetch_attr(color_attr(), ia, ca))
        ca[0] = ca[1] = ca[2] = ca[3] = 1.0f;
    if (!fetch_attr(color_attr(), ib, cb))
        cb[0] = cb[1] = cb[2] = cb[3] = 1.0f;
    for (k = 0; k < 4; k++) {
        int end = k == 1 || k == 2;
        q[k][0] = cx[k];
        q[k][1] = cy[k];
        memcpy(col[k], end ? cb : ca, sizeof col[k]);
        if (textured)
            memcpy(uv[k], end ? ub : ua, sizeof uv[k]);
    }
    memcpy(c0[0], col[0], sizeof c0[0]); memcpy(c0[1], col[1], sizeof c0[0]);
    memcpy(c0[2], col[2], sizeof c0[0]);
    memcpy(c1[0], col[0], sizeof c1[0]); memcpy(c1[1], col[2], sizeof c1[0]);
    memcpy(c1[2], col[3], sizeof c1[0]);
    if (textured) {
        memcpy(t0[0], uv[0], sizeof t0[0]); memcpy(t0[1], uv[1], sizeof t0[0]);
        memcpy(t0[2], uv[2], sizeof t0[0]);
        memcpy(t1[0], uv[0], sizeof t1[0]); memcpy(t1[1], uv[2], sizeof t1[0]);
        memcpy(t1[2], uv[3], sizeof t1[0]);
    }
    s_vsh.cull_enable = 0;
    s_vsh.stipple_en = 0;
    raster_tri_ff(q[0], q[1], q[2], (const float (*)[4])c0, argb,
                  textured ? (const float (*)[2])t0 : NULL);
    raster_tri_ff(q[0], q[2], q[3], (const float (*)[4])c1, argb,
                  textured ? (const float (*)[2])t1 : NULL);
    s_vsh.cull_enable = cull;
    s_vsh.stipple_en = stip;
    s_rprim.kind = 0;
}

static void ff_poly_line(void *ctx, uint32_t a, uint32_t b, uint32_t pv)
{
    (void)ctx;
    ff_poly_seg(a, b, pv);
}

static void ff_poly_point(void *ctx, uint32_t a, uint32_t pv)
{
    (void)ctx;
    ff_poly_seg(a, a, pv);
}

static void raster_batch(void)
{
    uint32_t i;
    uint32_t before = s_gpu.tris_drawn;

    if (s_gpu.idx_count < (nv2a_prim_is_poly(s_gpu.prim) ? 3u : 1u))
        return;
    if (!s_vsh_ab_inner && vsh_batch_active()) {
        static int ab = -1;
        if (ab < 0)
            ab = recomp_env(RENV_PB_VSH_AB) != NULL;
        if (ab)
            raster_batch_ab();
        else
            raster_batch_vsh();
        return;
    }
    if ((s_vsh.mode & 3u) != 2u)
        s_vsh.batches_fixed++;
    if (!batch_is_screen_space()) {
        s_gpu.batches_untransformed++;
        return;
    }

    /* Count why, once per batch: the texture stage cannot change inside one. */
    {
        const VertexAttr *tc = texcoord_attr();

        if (!(tc->offset && tc->stride))
            s_gpu.batches_no_uv++;
        else if (!s_gpu.tex.valid)
            s_gpu.batches_no_tex++;
        else {
            s_gpu.batches_textured++;
            note_texture_use();
        }
    }

    /* FC: the flat colour, the provoking vertex's (nv2a_provoking) of the
     * triangle or quad at i; raster_tri_ff draws it under SHADE_MODE FLAT. */
#define FC(i_) vertex_color(s_gpu.idx[nv2a_provoking(s_gpu.prim, (i_), s_vsh.flat_first != 0)])
    if (poly_modes_on()) {
        PolyOps o;
        o.xy = ff_poly_xy;
        o.fill = ff_poly_fill;
        o.line = ff_poly_line;
        o.point = ff_poly_point;
        o.ctx = NULL;
        poly_walk(s_gpu.idx_count, &o);
    } else switch (s_gpu.prim) {
    case NV_PRIM_TRIANGLES:
        for (i = 0; i + 2 < s_gpu.idx_count; i += 3)
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2], FC(i));
        break;
    case NV_PRIM_TRIANGLE_STRIP:
        for (i = 0; i + 2 < s_gpu.idx_count; i++)
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2], FC(i));
        break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:
        for (i = 1; i + 1 < s_gpu.idx_count; i++)
            raster_indexed(s_gpu.idx[0], s_gpu.idx[i], s_gpu.idx[i+1], FC(i));
        break;
    case NV_PRIM_QUADS:
        /* Independent quads, four vertices each. A batch of eight is two
         * quads, not one six-triangle fan around the first vertex; with
         * exactly four the two agreed, which is why sharing the fan arm
         * looked right. */
        for (i = 0; i + 3 < s_gpu.idx_count; i += 4) {
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2], FC(i));
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+2], s_gpu.idx[i+3], FC(i));
        }
        break;
    case NV_PRIM_QUAD_STRIP:
        /* Each vertex pair past the first closes another quad against the
         * pair before it, split on the v1-v2 diagonal, (i, i+1, i+2) and (i+1, i+3, i+2), as a
         * triangle strip [verified: Shade_model QuadStrip_Smooth goldens; xemu
         * glsl/geom.c emits the same pair]. */
        for (i = 0; i + 3 < s_gpu.idx_count; i += 2) {
            raster_indexed(s_gpu.idx[i], s_gpu.idx[i+1], s_gpu.idx[i+2], FC(i));
            raster_indexed(s_gpu.idx[i+1], s_gpu.idx[i+3], s_gpu.idx[i+2], FC(i));
        }
        break;
    case NV_PRIM_POINTS:
        for (i = 0; i < s_gpu.idx_count; i++)
            ff_poly_seg(i, i, i);
        break;
    case NV_PRIM_LINES:
        for (i = 0; i + 1 < s_gpu.idx_count; i += 2)
            ff_poly_seg(i, i + 1, nv2a_provoking(s_gpu.prim, i, s_vsh.flat_first != 0));
        break;
    case NV_PRIM_LINE_STRIP:
    case NV_PRIM_LINE_LOOP:
        for (i = 0; i + 1 < s_gpu.idx_count; i++)
            ff_poly_seg(i, i + 1, nv2a_provoking(s_gpu.prim, i, s_vsh.flat_first != 0));
        if (s_gpu.prim == NV_PRIM_LINE_LOOP && s_gpu.idx_count > 2)
            ff_poly_seg(s_gpu.idx_count - 1, 0,
                        s_vsh.flat_first ? s_gpu.idx_count - 1 : 0);
        break;
    default:
        break;
    }
#undef FC

    if (s_gpu.tris_drawn && (s_gpu.tris_drawn % 500) == 0)
        fprintf(stderr, "  [GPU] %u triangles rasterised\n", s_gpu.tris_drawn);

    /* Capture the surface while the geometry is still on it.
     *
     * The periodic report dumps too, but a title clears every frame and draws
     * in only some of them, so a report almost always lands on a surface that
     * was wiped a moment ago -- which reads as "nothing was drawn" when the
     * triangles went down correctly just before it. A few frames that actually
     * contain geometry are worth more than any number of clears. */
    if (s_gpu.tris_drawn != before && s_drawn_dumps < FB_DUMP_AFTER_DRAW) {
        s_drawn_dumps++;
        dump_surface_bmp();
    }
}

/* ── Backend hooks (nv2a_pb_state.h) ─────────────────────────────────────
 *
 * The walker decodes; a backend draws. The CPU rasteriser below is the
 * default and reads s_gpu directly, so its on_draw ignores the descriptor. */
/* Before a batch: a dirty depth buffer under an enabled texture stage, or
 * under a vertex array (a depth buffer read as vertex words, as a colour
 * target can be: nv2a_vtx_ranges), goes out to guest memory, where the
 * stage or the vertex fetch reads it. */
static void zeta_draw_sync(const struct nv2a_pb_draw *draw)
{
    int n, any = 0;
    for (n = 0; n < ZB_MAX; n++)
        any |= s_zb_out[n].dirty;
    if (!any)
        return;
    for (n = 0; n < 4; n++) {
        const uint32_t *r = &s_tex_reg[(0x40u * n) / 4];
        const uint32_t off = r[0x00 / 4];
        if (!(r[0x0C / 4] & (1u << 30)) || !off)      /* CONTROL0 ENABLE */
            continue;
        zeta_flush_range(dma_resolve(off), 0);
    }
    if (draw && !draw->inline_data) {
        for (n = 0; n < NV_VERTEX_ATTRS; n++) {
            const VertexAttr *a = &draw->attr[n];
            if (a->size && a->stride && a->offset)
                zeta_flush_range(a->offset & 0x07FFFFFFu, 0);
        }
    }
}

static void cpu_on_draw(const struct nv2a_pb_draw *draw)
{
    uint64_t t0 = rt_now();
    zeta_draw_sync(draw);
    zrange_setup();
    raster_batch();
    /* The live depth buffer is dirty if the batch could write it. */
    if (((s_vsh.depth_enable && s_vsh.depth_mask)
                || nv2a_stencil_used(s_vsh.stencil_enable, s_vsh.stencil_func,
                                     s_vsh.stencil_wmask, s_vsh.stencil_op))
            && vsh_zbuf_ready())
        zeta_mark_dirty();
    s_rt.total += rt_now() - t0;
}

/* Hand the window a copy of the frame just finished. Copying here, rather
 * than letting the window read guest memory on its own clock, is what stops
 * it showing a surface the rasteriser is still writing. */
static void cpu_on_flip(uint32_t surface, uint32_t pitch)
{
    extern void xbox_FramebufferWindowPresent(uint32_t, uint32_t);

    if (!pitch || !surface)
        return;
    xbox_FramebufferWindowSet(dma_resolve(surface), pitch);
    xbox_FramebufferWindowPresent(dma_resolve(surface), pitch);
}

static const struct nv2a_pb_backend s_cpu_backend = {
    clear_surface,                       /* on_clear  */
    vsh_clear_depth,                     /* on_zclear */
    cpu_on_draw,                         /* on_draw   */
    cpu_on_flip,                         /* on_flip   */
};
static const struct nv2a_pb_backend *s_backend = &s_cpu_backend;

static void get_report(uint32_t param)
{
    static int fixed_set = -1;
    static uint32_t fixed = 0x10000;
    uint32_t va = dma_resolve(param & 0x00FFFFFFu), value;
    uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();

    if (fixed_set < 0) {
        const char *e = recomp_env(RENV_ZPASS_FIXED);
        fixed_set = e != NULL;
        if (e)
            fixed = (uint32_t)strtoul(e, NULL, 0);
    }
    if ((param >> 24) != 1 || surface_hits_image(va, 16)) {
        note_unhandled(NV097_GET_REPORT, param);
        return;
    }
    if (!fixed_set && s_backend->on_report && s_backend->on_report(va)) {
        s_reports++;                       /* the backend completes it */
        return;
    }
    value = (fixed_set || s_backend != &s_cpu_backend) ? fixed : s_zpass_count;
    s_reports++;
    s_reports_zero += value == 0;
    if (recomp_env(RENV_ZPASS_TRACE) && s_reports <= 64)
        fprintf(stderr, "  [GPU] GET_REPORT 0x%08X -> 0x%08X count %u\n",
                param, va, value);
    nv2a_report_write(mem, va, value);
}

/* RECOMP_PB_BACKEND=null: the walker and its decode, drawing nothing. Times
 * the platform-independent part of a frame on its own (the [PB-PERF] line). */
/* Batches handed to a GPU backend that writes its frame back to guest memory
 * (writes_back): the CPU rasteriser's tris_drawn stays put under one, and
 * RECOMP_FB_DUMP_FLIPS reads "drew something" from both. */
static uint32_t s_gpu_backend_batches;
static int s_null_draw_us;  /* RECOMP_PB_NULL_DRAW_US: a backend's cost, simulated */
static void null_on_draw(const struct nv2a_pb_draw *d)
{
    uint64_t end = rt_now() + (uint64_t)s_null_draw_us * 1000u;
    (void)d;
    while (rt_now() < end) { }
}
static struct nv2a_pb_backend s_null_backend = { NULL, NULL, NULL, NULL };

void nv2a_pb_set_backend(const struct nv2a_pb_backend *backend)
{
    s_backend = backend ? backend : &s_cpu_backend;
}

const struct nv2a_pb_backend *nv2a_pb_get_backend(void) { return s_backend; }
const struct nv2a_pb_backend *nv2a_pb_cpu_backend(void) { return &s_cpu_backend; }

const struct nv2a_pb_gpu *nv2a_pb_gpu_state(void) { return &s_gpu; }
const struct nv2a_pb_vsh *nv2a_pb_vsh_state(void) { return &s_vsh; }
const uint32_t *nv2a_pb_tex_regs(void)            { return s_tex_reg; }
const uint8_t  *nv2a_pb_tex_regs_set(void)        { return s_tex_set; }
uint32_t nv2a_pb_dma_resolve(uint32_t offset)     { return dma_resolve(offset); }
const struct nv2a_pb_present *nv2a_pb_present_state(void) { return &s_present; }

/* RECOMP_TRACE=px=x,y[;x,y],px_flips=a-b,px_max=n on the CPU path: each batch
 * that changes one of the pixels prints its colour and depth before and
 * after, with the state the backends read (blend, depth, stencil, alpha test,
 * fog, texture-shader and clip-plane modes, the combiner registers and every
 * enabled stage's registers). The D3D11 backend has its own probe on the same
 * keys; this one is the reference to hold it, and Metal, against. Flips are
 * the walker's count, the "[GPU] flip N" number. */
static int s_cpx_n = -1, s_cpx_x[4], s_cpx_y[4], s_cpx_max;
static uint32_t s_cpx_f0, s_cpx_f1;

static int cpu_px_on(void)
{
    if (s_cpx_n < 0) {
        const char *e = recomp_env(RENV_D3D11_PX), *f = recomp_env(RENV_D3D11_PX_FLIPS);
        const char *m = recomp_env(RENV_D3D11_PX_MAX);
        s_cpx_n = 0;
        while (e && *e && s_cpx_n < 4) {
            int x, y;
            if (sscanf(e, "%d,%d", &x, &y) != 2)
                break;
            s_cpx_x[s_cpx_n] = x;
            s_cpx_y[s_cpx_n] = y;
            s_cpx_n++;
            e = strchr(e, ';');
            if (e) e++;
        }
        if (f) {
            unsigned a = 0, b = 0;
            int k = sscanf(f, "%u-%u", &a, &b);
            s_cpx_f0 = a;
            s_cpx_f1 = k == 2 ? b : a;
        }
        s_cpx_max = m ? atoi(m) : 400;
    }
    return s_cpx_n > 0 && s_cpx_max > 0 && s_backend == &s_cpu_backend
        && s_gpu.flips >= s_cpx_f0 && s_gpu.flips <= s_cpx_f1;
}

static uint32_t cpu_px_read(int n)
{
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    uint32_t bpp = surface_bpp();
    uint32_t x = (uint32_t)s_cpx_x[n], y = (uint32_t)s_cpx_y[n];
    const uint8_t *p;
    size_t at;

    if (!s_gpu.color_offset || (bpp != 2 && bpp != 4)
            || x >= s_gpu.clip_x + s_gpu.clip_w || y >= s_gpu.clip_y + s_gpu.clip_h)
        return 0xDEADBEEFu;
    if (surface_swizzled()) {       /* a swizzled target has no rows */
        long i = surface_swizzle_index((int)x, (int)y);
        if (i < 0)
            return 0xDEADBEEFu;
        at = (size_t)i * bpp;
    } else {
        if (!s_gpu.pitch)
            return 0xDEADBEEFu;
        at = (size_t)y * s_gpu.pitch + (size_t)x * bpp;
    }
    p = mem + dma_resolve(s_gpu.color_offset) + at;
    return bpp == 4 ? *(const uint32_t *)p : *(const uint16_t *)p;
}

static float cpu_px_z(int n)
{
    uint32_t x = (uint32_t)s_cpx_x[n], y = (uint32_t)s_cpx_y[n];
    if (!s_zbuf || x >= s_zbuf_w || y >= s_zbuf_h)
        return -1.0f;
    return s_zbuf[(size_t)y * s_zbuf_w + x];
}

static void cpu_px_report(const uint32_t before[4], const float zb[4])
{
    int n, st;
    uint32_t k;

    for (n = 0; n < s_cpx_n; n++) {
        uint32_t after = cpu_px_read(n);
        if (after == before[n] || s_cpx_max <= 0)
            continue;
        s_cpx_max--;
        fprintf(stderr, "[CPU-PX] flip %u batch %u px (%d,%d) %08X -> %08X z %.6f -> %.6f"
                        " | surf 0x%08X fmt 0x%X | prim %u n %u prog %d start %u"
                        " | blend %d %X/%X eq %X keep %08X | z %d func %X mask %d"
                        " zeta 0x%X | sten %d | atest %d %X %u | cull %d %X | fog %d %X"
                        " | shader 0x%X clip 0x%X ctl 0x%X fcw %08X/%08X | ctl0 %X\n",
                s_gpu.flips, s_gpu.draws, s_cpx_x[n], s_cpx_y[n], before[n], after,
                zb[n], cpu_px_z(n), s_gpu.color_offset, s_gpu.format, s_gpu.prim,
                s_gpu.idx_count, vsh_batch_active(), s_vsh.start, s_gpu.blend_enable,
                s_gpu.blend_sfactor, s_gpu.blend_dfactor, s_gpu.blend_equation,
                s_gpu.color_keep, s_vsh.depth_enable, s_vsh.depth_func, s_vsh.depth_mask,
                s_vsh.zeta_offset, s_vsh.stencil_enable, s_vsh.atest_enable,
                s_vsh.atest_func, s_vsh.atest_ref, s_vsh.cull_enable, s_vsh.cull_face,
                s_vsh.fog_enable, s_vsh.fog_mode, s_vsh.shader_prog, s_vsh.clip_plane_mode,
                s_vsh.rc_ctl, s_vsh.rc_fcw0, s_vsh.rc_fcw1, s_vsh.control0);
        for (k = 0; k < (s_vsh.rc_ctl & 0xF) && k < 8; k++)
            fprintf(stderr, "[CPU-PX]   rc%u ci %08X ai %08X co %08X ao %08X f0 %08X f1 %08X\n",
                    k, s_vsh.rc_cicw[k], s_vsh.rc_aicw[k], s_vsh.rc_cocw[k],
                    s_vsh.rc_aocw[k], s_vsh.rc_f0[k], s_vsh.rc_f1[k]);
        for (st = 0; st < 4; st++) {
            const uint32_t *r = &s_tex_reg[(0x40u * st) / 4];
            if (!(r[3] & 0x40000000u))      /* CONTROL0 enable */
                continue;
            fprintf(stderr, "[CPU-PX]   stage %d off %08X fmt %08X addr %08X ctl0 %08X"
                            " ctl1 %08X filt %08X rect %08X\n",
                    st, r[0], r[1], r[2], r[3], r[4], r[5], r[7]);
        }
    }
}

static void draw_primitive_now(void);

/* The composite matrix (c[0..3], CMAT0..3) is the identity: a pretransformed
 * (screen-space) batch, whose position is pixels and whose w may be its rhw. */
static int composite_is_identity(void)
{
    const float (*m)[4] = s_vsh.c;
    return m[0][0] == 1.0f && m[0][1] == 0.0f && m[0][2] == 0.0f && m[0][3] == 0.0f &&
           m[1][0] == 0.0f && m[1][1] == 1.0f && m[1][2] == 0.0f && m[1][3] == 0.0f &&
           m[2][0] == 0.0f && m[2][1] == 0.0f && m[2][2] == 1.0f && m[2][3] == 0.0f &&
           m[3][0] == 0.0f && m[3][1] == 0.0f && m[3][2] == 0.0f && m[3][3] == 1.0f;
}

/* Fixed-function batches from the title's own vertex arrays.
 *
 * Every renderer drew these as screen space: positions read as surface
 * pixels. That holds for a pretransformed batch (the identity composite),
 * but a title can draw its world in fixed-function mode, with XDK D3D's
 * composite matrix (world-view-projection-viewport) doing the transform on
 * the GPU. Maximum Chase draws its city so: 27,198 such batches in stage 1,
 * read as pixels, and the city was open sky in all three renderers [verified:
 * its cpu run's "[GPU] fixed-function batches ... 27198 others drawn as
 * screen space", 2026-11-30].
 *
 * Collapsing them on the CPU as ff_transform does for immediate and inline
 * batches is no good for a world: there is no clipping, and a strip with one
 * vertex behind the eye goes whole. So the batch runs as a vertex program
 * that does the same transform (nv2a_vsh_ff_program), which every renderer
 * draws and clips as any other: the program goes into slot 0 on, the mode
 * says PROGRAM, and both are put back after the draw. Renderers key their
 * shaders on the slots' hash, so it gets its own. RECOMP_DEBUG=pb_ff_prog=0:
 * off.
 *
 * Skinning and lighting are in the program too (xemu vsh-ff.c, through
 * nv2a_vsh_ff_program_cfg), each with its own A/B switch (pb_ff_skin=0,
 * pb_ff_light=0). The light colours and geometry are not context rows: the
 * lit program reads them from constant rows FF_LIGHT_ROW on, written for
 * this batch and put back after it, as the program slots are, since the
 * title's own programs may keep constants there. A lit program that would
 * not fit the 136 slots drops its highest lights until it does (counted). */
#define FF_LIGHT_ROW 0x60          /* past the context's last row (T3MAT, 0x5F) */

static int light_count(uint32_t mask)
{
    int i, n = 0;
    for (i = 0; i < 8; i++)
        n += ((mask >> (2 * i)) & 3u) != 0;
    return n;
}

static int ff_prog_on = -1;
/* An immediate or INLINE_ARRAY batch left untransformed for the program:
 * where its positions are, should the program not fit after all (then
 * ff_transform on the CPU, as before). n 0: none. */
static struct { uint32_t *base, stride, n, size; } s_ff_cpu_pending;
static void ff_transform(uint32_t *base, uint32_t stride, uint32_t n, uint32_t size);

/* Whether a fixed-function batch is drawn by the fixed-function program
 * (below) rather than as screen space: vertex arrays, and since branch
 * fogsuites immediate mode and INLINE_ARRAY too, whose positions then stay
 * as the title gave them (no ff_transform). Before, those two were put
 * through the composite on the CPU and drawn unlit, without texgen and
 * without fog: the Fog_gen and lighting suites' immediate-mode quads. */
static int ff_prog_routes(void)
{
    if (ff_prog_on < 0) {
        const char *e = recomp_env(RENV_PB_FF_PROG);
        ff_prog_on = !(e && e[0] == '0');
    }
    return ff_prog_on && vsh_enabled() && (s_vsh.mode & 3u) == 0 && !composite_is_identity();
}

static void draw_primitive(void)
{
    static int on = -1, skin_on = -1, light_on = -1;
    static uint32_t ffp[NV2A_VSH_SLOTS][4];
    static float saved_rows[NV2A_VSH_CONSTANTS - FF_LIGHT_ROW][4];
    static uint32_t saved[NV2A_VSH_SLOTS][4];
    uint32_t ffp_len;
    uint32_t start, mode;
    Nv2aFfpConfig cfg;

    if (on < 0) {
        const char *e;
        (void)ff_prog_routes();
        on = ff_prog_on;
        e = recomp_env(RENV_PB_FF_SKIN);
        skin_on = !(e && e[0] == '0');
        e = recomp_env(RENV_PB_FF_LIGHT);
        light_on = !(e && e[0] == '0');
    }
    /* Whether a title needs fixed-function skinning or lighting at all:
     * every fixed-function batch, whichever path draws it. */
    if ((s_vsh.mode & 3u) == 0 && s_gpu.idx_count) {
        if (s_vsh.skin_mode)
            s_ff_skin_batches++;
        if (s_vsh.lighting_en) {
            uint32_t n = (uint32_t)light_count(s_vsh.light_mask);
            s_ff_lit_batches++;
            if (s_vsh.light_mask & 0xAAAAu)            /* a local or spot light */
                s_ff_lit_local_batches++;
            if (n > s_ff_lit_max_lights)
                s_ff_lit_max_lights = n;
        }
    }
    if (!on || !vsh_enabled() || (s_vsh.mode & 3u) != 0 || !s_gpu.attr[0].size
            || !s_gpu.idx_count || composite_is_identity()) {
        draw_primitive_now();
        return;
    }
    /* Built per batch: each stage's texture coordinates as the title set
     * them up (texgen, texture matrix). A batch whose stages sample a
     * generated coordinate drew from one texel without it (Maximum Chase's
     * far road: gone on the GPU renderers, flat grey on the cpu one). */
    /* A point list under SET_POINT_PARAMS_ENABLE: the program leaves the
     * eye distance in oPts.x for the renderer's point-size formula (xemu
     * vsh-ff.c, ff_prog). */
    memset(&cfg, 0, sizeof cfg);
    cfg.texgen = (const uint32_t (*)[4])s_vsh.texgen;
    cfg.texmat_en = s_vsh.texmat_en;
    cfg.normalize = s_vsh.normalize_en != 0;
    cfg.flags = s_vsh.point_params_en && s_gpu.prim == NV_PRIM_POINTS ? NV2A_FFP_EYE_DIST : 0u;
    cfg.skin = skin_on ? s_vsh.skin_mode : 0u;
    cfg.lighting = light_on && s_vsh.lighting_en;
    cfg.lights = s_vsh.light_mask;
    cfg.color_material = s_vsh.color_material;
    cfg.light_ctl = s_vsh.light_ctl;
    cfg.specular_enable = s_vsh.spec_enable != 0;
    cfg.lrow = FF_LIGHT_ROW;
    cfg.fog_enable = s_vsh.fog_enable != 0;
    cfg.fog_gen = s_vsh.fog_gen;
    cfg.two_side = s_vsh.two_side != 0;
    cfg.infinite_viewer = s_vsh.texgen_view_model == 1u;   /* L118 */
    ffp_len = nv2a_vsh_ff_program_cfg(ffp, NV2A_VSH_SLOTS, &cfg);
    while (!ffp_len && cfg.lighting && cfg.lights) {
        int hi = 7;
        while (!((cfg.lights >> (2 * hi)) & 3u))
            hi--;
        cfg.lights &= ~(3u << (2 * hi));
        ffp_len = nv2a_vsh_ff_program_cfg(ffp, NV2A_VSH_SLOTS, &cfg);
        if (ffp_len)
            s_ff_lit_dropped++;
    }
    if (!ffp_len) {
        if (s_ff_cpu_pending.n)
            ff_transform(s_ff_cpu_pending.base, s_ff_cpu_pending.stride,
                         s_ff_cpu_pending.n, s_ff_cpu_pending.size);
        draw_primitive_now();
        return;
    }
    if (cfg.skin || cfg.lighting)
        s_ff_skinlit_prog_batches++;
    if (cfg.lighting) {
        memcpy(saved_rows, s_vsh.c[FF_LIGHT_ROW], sizeof saved_rows);
        nv2a_vsh_ff_light_rows(ff_lights(), &s_vsh.c[FF_LIGHT_ROW]);
        if (cfg.two_side)
            nv2a_vsh_ff_back_rows(ff_lights(), cfg.lights, &s_vsh.c[FF_LIGHT_ROW]);
    }
    memcpy(saved, s_vsh.prog, ffp_len * sizeof s_vsh.prog[0]);
    start = s_vsh.start;
    mode = s_vsh.mode;
    memcpy(s_vsh.prog, ffp, ffp_len * sizeof s_vsh.prog[0]);
    s_vsh.start = 0;
    s_vsh.mode = mode | 2u;
    /* The Vulkan and D3D11 renderers keep their last program while
     * prog_dwords and start are unchanged (vs_cache's memo), and both
     * programs may start at 0: a count that did not move made Maximum
     * Chase's fixed-function batches run its own program and its next
     * program batches this one (the car's occupants above the deck, the
     * near buildings gone; the cpu renderer reads the slots every time).
     * Moved on the way in and again on the way out. */
    s_vsh.prog_dwords++;
    s_ff_prog_batches++;
    s_vsh.ff_prog = 1;
    draw_primitive_now();
    s_vsh.ff_prog = 0;
    if (cfg.lighting)
        memcpy(s_vsh.c[FF_LIGHT_ROW], saved_rows, sizeof saved_rows);
    s_vsh.mode = mode;
    s_vsh.start = start;
    memcpy(s_vsh.prog, saved, ffp_len * sizeof s_vsh.prog[0]);
    s_vsh.prog_dwords++;
}

/* A W-buffered draw whose only need is the slope, on a backend that works
 * it out in a geometry shader: drawn as it is. The programs of Wreckless's
 * missions cost the Steam Deck 9 ms a frame of executor time on the CPU.
 * RECOMP_DEBUG=pb_gpu_rewrite=cpu: not used (A/B). */
static int wbuf_tri_gpu(const struct nv2a_pb_draw *d)
{
    static int on = -1;
    uint32_t dr[4], fx, fy, st;
    struct nv2a_win_clip wc;

    if (on < 0) {
        const char *e = recomp_env(RENV_PB_GPU_REWRITE);
        on = !(e && (e[0] == '0' || e[0] == 'c'));
    }
    if (!on || !s_backend->tri_slope || !d->program || !d->idx_count || !wbuf_slope_on()
            || !nv2a_prim_is_poly(d->prim) || poly_modes_on() || !s_backend->tri_slope())
        return 0;
    /* the batches tri_rewrite_draw has another reason to take */
    if (nv2a_flat_pv(&s_vsh) && (d->prim == NV_PRIM_QUADS || d->prim == NV_PRIM_QUAD_STRIP))
        return 0;
    for (st = 0; st < 4; st++)
        if ((s_tex_reg[(0x40u * st + 0x0Cu) / 4] & (1u << 30))
                && nv2a_cylwrap_mask(s_tex_reg[(0x40u * st + 0x08u) / 4]))
            return 0;
    if (!nv2a_draw_rect_wc(&s_gpu, dr, &wc))
        dr[0] = dr[1] = dr[2] = dr[3] = 0u;    /* nothing covered: no slope */
    nv2a_aa_factor(s_gpu.format, &fx, &fy);
    for (st = 0; st < 4; st++)
        s_vsh.wbuf_tri[st] = (float)dr[st];
    s_vsh.wbuf_tri[4] = (float)fx;
    s_vsh.wbuf_tri[5] = (float)fy;
    s_vsh.wbuf_tri_offset = 2;
    s_backend->on_draw(d);
    s_vsh.wbuf_tri_offset = 0;
    return 1;
}

/* Batches the GPU renderers cannot draw as they are, rewritten here before
 * the backend sees them (the cpu renderer does both itself):
 *  - CYLWRAP (cylwrap_tri): each triangle's texture coordinates on a
 *    cylinder-wrapped component moved within half a unit of its first
 *    vertex's, which no vertex stage can do, as it sees one vertex;
 *  - flat-shaded QUADS and QUAD_STRIP: the quad split as when smooth (0-2;
 *    a strip's v1-v2) with the colours of its fourth vertex on both
 *    triangles, so the other attributes interpolate as the cpu renderer's
 *    (nv2a_prim_to_list_pv splits a flat quad on the other diagonal, so
 *    that both triangles hold the provoking vertex): the triangle without
 *    the fourth vertex gets a copy of its first vertex with the fourth's
 *    colours (oD0, oD1, oB0, oB1) as its provoking one [guess: the hardware
 *    keeps one split for flat and smooth alike, as the cpu renderer does];
 *  - W-buffered with a polygon offset slope: each triangle has its own offset
 *    (nv2a_wbuf_slope; most such draws go to wbuf_tri_gpu above instead),
 *    left in oPts.y, which only point lists read
 *    (nv2a_vp_consts_fill pt_ctl.y bit 2; the host's depth bias never
 *    reaches the depth a W-buffered fragment writes).
 * The program runs on the CPU (nv2a_vsh_run_fog, the cpu renderer's own
 * transform, on a copy of the constants), its outputs are laid out a
 * triangle at a time and drawn as an inline array through
 * nv2a_vsh_passthrough_program (oX = vX), which the backend's vertex stage
 * finishes as any program (the screen-space epilogue, clip, fog per pixel,
 * back colours). Flat shading keeps its provoking vertex where TRIANGLES
 * takes it. Returns 0 when the batch is not one of these (or memory ran
 * out), for the caller to draw as it is. RECOMP_DEBUG=pb_gpu_rewrite=0:
 * off. */
static int tri_rewrite_draw(const struct nv2a_pb_draw *d)
{
    enum { F4 = NV2A_VSH_O_COUNT };
    static const uint32_t colours[4] = { NV2A_VSH_O_D0, NV2A_VSH_O_D1, NV2A_VSH_O_B0, NV2A_VSH_O_B1 };
    static float *outv, *tri, (*cc)[4];
    static uint32_t *list, *csrc, out_cap, tri_cap, list_cap;
    static uint16_t *pos, *tidx;
    static uint32_t pt[NV2A_VSH_SLOTS][4], saved[NV2A_VSH_SLOTS][4];
    static uint32_t pt_len;
    static int on = -1;
    uint32_t masks[4], any = 0, n = d->idx_count, i, k, st, nl, ntri, done;
    enum nv2a_topology topo;
    VertexAttr attr[NV_VERTEX_ATTRS];
    int pv, flatq, slope;
    uint32_t memo[1024];                   /* index & 1023 -> its place + 1 */

    if (on < 0) {
        const char *e = recomp_env(RENV_PB_GPU_REWRITE);
        on = !(e && e[0] == '0');
    }
    if (wbuf_tri_gpu(d))
        return 1;
    /* not the cpu renderer, which draws from the executor state (and may be
     * wrapped, as nvr_replay does: its on_draw tells) */
    if (n > 65535u && wbuf_slope_on() && s_backend->on_draw != s_cpu_backend.on_draw) {
        static int said;
        if (!said++)
            fprintf(stderr, "[GPU] a W-buffered draw of %u vertices goes without its polygon"
                    " offset slope (65535 at most)\n", n);
    }
    if (!on || s_backend->on_draw == s_cpu_backend.on_draw || !d->program || !n
            || n > 65535u || !nv2a_prim_is_poly(d->prim) || poly_modes_on())
        return 0;
    for (st = 0; st < 4; st++) {
        uint32_t ctl0 = s_tex_reg[(0x40u * st + 0x0Cu) / 4];
        masks[st] = (ctl0 & (1u << 30)) ? nv2a_cylwrap_mask(s_tex_reg[(0x40u * st + 0x08u) / 4]) : 0u;
        any |= masks[st];
    }
    pv = nv2a_flat_pv(&s_vsh);
    flatq = pv && (d->prim == NV_PRIM_QUADS || d->prim == NV_PRIM_QUAD_STRIP) && n >= 4;
    slope = wbuf_slope_on();
    if (!any && !flatq && !slope)
        return 0;
    if (!pt_len && !(pt_len = nv2a_vsh_passthrough_program(pt, NV2A_VSH_SLOTS)))
        return 0;
    if (n > out_cap) {
        float *a = (float *)realloc(outv, (size_t)n * F4 * 16u);
        uint32_t *b = a ? (uint32_t *)realloc(list, ((size_t)n * 3u + 6u) * 4u) : NULL;
        uint32_t *b2 = b ? (uint32_t *)realloc(csrc, ((size_t)n * 3u + 6u) * 4u) : NULL;
        uint16_t *c = b2 ? (uint16_t *)realloc(pos, (size_t)n * 2u) : NULL;
        if (a) outv = a;
        if (b) list = b;
        if (b2) csrc = b2;
        if (!c)
            return 0;
        pos = c;
        out_cap = n;
        list_cap = n * 3u + 6u;
    }
    if (!cc && !(cc = (float (*)[4])malloc(sizeof s_vsh.c)))
        return 0;
    memcpy(cc, s_vsh.c, sizeof s_vsh.c);
    /* A vertex met again in the batch (lists, strips joined) is not run again,
     * unless the program writes constants, which makes the order matter. */
    memset(memo, 0, sizeof memo);
    for (i = 0; i < n; i++) {
        float v[NV2A_VSH_INPUTS][4];
        Nv2aVshOut o;
        const uint32_t h = d->idx[i] & (sizeof memo / sizeof memo[0] - 1u);
        pos[i] = (uint16_t)i;
        if (memo[h] && d->idx[memo[h] - 1u] == d->idx[i] && !s_vsh.cxt_write) {
            memcpy(outv + (size_t)i * F4 * 4u, outv + (size_t)(memo[h] - 1u) * F4 * 4u, F4 * 16u);
            continue;
        }
        memo[h] = i + 1u;
        vsh_inputs(d->idx[i], v);
        nv2a_vsh_run_fog((const uint32_t (*)[4])s_vsh.prog, s_vsh.start, cc, s_vsh.cxt_write,
                         (const float (*)[4])v, s_vsh.fog_carry, &o);
        memcpy(outv + (size_t)i * F4 * 4u, o.o, sizeof o.o);
    }
    if (flatq) {
        /* each quad's two triangles, the provoking corner first: (i*, i+1,
         * i+2) with i* vertex i in vertex i+3's colours, and the other one
         * rotated to start at i+3 (QUADS (i, i+2, i+3), QUAD_STRIP (i+1,
         * i+3, i+2); rotation keeps the winding) */
        uint32_t step = d->prim == NV_PRIM_QUADS ? 4u : 2u;
        nl = 0;
        for (i = 0; i + 3 < n; i += step) {
            uint32_t t1[3] = { i, i + 1, i + 2 };
            uint32_t t2[3];
            if (d->prim == NV_PRIM_QUADS) {
                t2[0] = i + 3; t2[1] = i; t2[2] = i + 2;
            } else {
                t2[0] = i + 3; t2[1] = i + 2; t2[2] = i + 1;
            }
            for (k = 0; k < 3; k++) {
                list[nl + k] = t1[k];
                csrc[nl + k] = k == 0 ? i + 3 : t1[k];
                list[nl + 3 + k] = t2[k];
                csrc[nl + 3 + k] = t2[k];
            }
            nl += 6;
        }
        topo = NV2A_TOPO_TRIANGLES;
    } else {
        nl = nv2a_prim_to_list_pv(d->prim, pos, n, 0, list, &topo, pv);
        for (i = 0; i < nl && i < list_cap; i++)
            csrc[i] = list[i];
    }
    if (topo != NV2A_TOPO_TRIANGLES || nl < 3 || nl > list_cap)
        return nl ? 0 : 1;
    if (nl > tri_cap) {
        float *a = (float *)realloc(tri, (size_t)nl * F4 * 16u);
        uint16_t *b = a ? (uint16_t *)realloc(tidx, (size_t)nl * 2u) : NULL;
        if (a) tri = a;
        if (!b)
            return 0;
        tidx = b;
        tri_cap = nl;
    }
    ntri = nl / 3u;
    for (i = 0; i < ntri; i++) {
        uint32_t c3[3] = { list[3 * i], list[3 * i + 1], list[3 * i + 2] };
        uint32_t s3[3] = { csrc[3 * i], csrc[3 * i + 1], csrc[3 * i + 2] };
        float *va = tri + (size_t)(3 * i) * F4 * 4u;
        if (pv == NV2A_PV_LAST) {             /* provoking first -> last, winding kept */
            uint32_t t = c3[0], u = s3[0];
            c3[0] = c3[1]; c3[1] = c3[2]; c3[2] = t;
            s3[0] = s3[1]; s3[1] = s3[2]; s3[2] = u;
        }
        for (k = 0; k < 3; k++) {
            uint32_t q;
            memcpy(va + k * F4 * 4u, outv + (size_t)c3[k] * F4 * 4u, F4 * 16u);
            if (s3[k] != c3[k])
                for (q = 0; q < 4; q++)
                    memcpy(va + (k * F4 + colours[q]) * 4u,
                           outv + ((size_t)s3[k] * F4 + colours[q]) * 4u, 16u);
        }
        for (st = 0; st < 4; st++)
            for (k = 0; k < 4; k++) {
                uint32_t r = (NV2A_VSH_O_T0 + st) * 4u + k, j;
                float ref = va[r];
                if (!(masks[st] & (1u << k)))
                    continue;
                for (j = 1; j < 3; j++)
                    va[j * F4 * 4u + r] = nv2a_cylwrap_near(va[j * F4 * 4u + r], ref);
            }
        if (slope) {
            const float *p[3] = { va + NV2A_VSH_O_POS * 4u, va + (F4 + NV2A_VSH_O_POS) * 4u,
                                  va + (2 * F4 + NV2A_VSH_O_POS) * 4u };
            float xyw[3][3], off;
            uint32_t fx, fy;
            nv2a_aa_factor(s_gpu.format, &fx, &fy);
            for (k = 0; k < 3; k++) {              /* as vsh_transform */
                xyw[k][0] = nv2a_snap16(p[k][0]) * (float)fx;
                xyw[k][1] = nv2a_snap16(p[k][1]) * (float)fy;
                xyw[k][2] = p[k][3] == 0.0f || (isinf(p[k][3]) && p[k][3] > 0.0f) ? 1.0f : p[k][3];
            }
            off = wbuf_slope_offset(xyw[0][0], xyw[0][1], xyw[0][2], xyw[1][0], xyw[1][1], xyw[1][2],
                                    xyw[2][0], xyw[2][1], xyw[2][2]);
            for (k = 0; k < 3; k++)
                va[(k * F4 + NV2A_VSH_O_PTS) * 4u + 1u] = off;
        }
    }
    memset(attr, 0, sizeof attr);
    for (k = 0; k < NV_VERTEX_ATTRS; k++)
        if (k != 1 && k != 2 && k < F4) {
            attr[k].offset = k * 16u;
            attr[k].type = NV2A_VTX_FLOAT;
            attr[k].size = 4u;
            attr[k].stride = F4 * 16u;
        }
    memcpy(saved, s_vsh.prog, pt_len * sizeof s_vsh.prog[0]);
    {
        uint32_t start = s_vsh.start, mode = s_vsh.mode;
        memcpy(s_vsh.prog, pt, pt_len * sizeof s_vsh.prog[0]);
        s_vsh.start = 0;
        s_vsh.mode = mode | 2u;
        s_vsh.wbuf_tri_offset = slope;
        s_vsh.prog_dwords++;                   /* the renderers' program memo (draw_primitive) */
        for (done = 0; done < nl; ) {
            /* at most 65535 vertices a draw (16-bit indices), whole triangles */
            uint32_t part = nl - done > 65535u ? 65535u - 65535u % 3u : nl - done;
            struct nv2a_pb_draw t = *d;
            for (i = 0; i < part; i++)
                tidx[i] = (uint16_t)i;
            t.prim = NV_PRIM_TRIANGLES;
            t.attr = attr;
            t.idx = tidx;
            t.idx_count = part;
            t.inline_data = 1;
            t.inline_buf = (const uint32_t *)(tri + (size_t)done * F4 * 4u);
            t.inline_bytes = part * F4 * 16u;
            t.program = 1;
            t.edge = NULL;
            s_backend->on_draw(&t);
            done += part;
        }
        memcpy(s_vsh.prog, saved, pt_len * sizeof s_vsh.prog[0]);
        s_vsh.start = start;
        s_vsh.mode = mode;
        s_vsh.wbuf_tri_offset = 0;
        s_vsh.prog_dwords++;
    }
    return 1;
}

/* What a batch actually contains. Before anything can be rasterised, the
 * question is what space attribute 0 arrives in: a title running a vertex
 * program hands over object-space positions that mean nothing without running
 * it, while pre-transformed screen-space coordinates can be drawn directly. */
static void draw_primitive_now(void)
{
    float v[4];
    uint32_t i;

    if (!s_gpu.prim || !s_gpu.idx_count)
        return;
    s_gpu.draws++;
    /* Fixed-function batches from the title's own vertex arrays: not
     * transformed (ff_transform covers immediate mode and INLINE_ARRAY), so
     * drawn as screen space. Counted for the report; none seen in Burnout 3. */
    if ((s_vsh.mode & 3u) == 0 && !s_gpu.imm_count && !s_gpu.inline_active)
        s_ff_other_batches++;
    if (s_gpu.idx_count > s_idx_max)
        s_idx_max = s_gpu.idx_count;
    /* ~14 lines a second at 2.8k batches a frame, each a locked write to
     * stderr from the walker: verbose only. */
    if ((s_gpu.draws % 200) == 0 && recomp_env(RENV_PB_EXEC_VERBOSE))
        fprintf(stderr, "  [GPU] draw #%u\n", s_gpu.draws);
    s_gpu.verts += s_gpu.idx_count;

    /* How many batches carry coordinates at all, and what range they span.
     * A pipeline that decodes perfectly and draws nothing is indistinguishable
     * from one that never ran, unless the vertices themselves are measured. */
    {
        float p[4];
        if (fetch_attr(&s_gpu.attr[0], s_gpu.idx[0], p)) {
            if (p[0] != 0.0f || p[1] != 0.0f || p[2] != 0.0f) {
                s_gpu.nonzero_draws++;
                if (p[0] < s_gpu.min_x) s_gpu.min_x = p[0];
                if (p[0] > s_gpu.max_x) s_gpu.max_x = p[0];
                if (p[1] < s_gpu.min_y) s_gpu.min_y = p[1];
                if (p[1] > s_gpu.max_y) s_gpu.max_y = p[1];
            }
        }
    }

    if (s_gpu.color_keep != 0xFFFFFFFFu)   /* a depth/stencil-only pass draws no colour */
        present_note(0);
    {
        /* CONTROL0's colour-space conversion (nv2a_csc_mode), once each: the
         * first draw that converts, and the first YUY2 / UYVY stage 0 drawn
         * without it, which shows raw YCbCr as on the hardware. */
        static int noted;
        int csc = nv2a_csc_mode(s_vsh.control0);
        int yuv = s_gpu.tex.valid && (s_gpu.tex.color == 0x24 || s_gpu.tex.color == 0x25)
               && (s_tex_reg[(NV097_SET_TEXTURE_CONTROL0_M - NV_TEX_FIRST) / 4] & (1u << 30));
        if (csc && !(noted & 1)) {
            noted |= 1;
            fprintf(stderr, "  [GPU] CONTROL0 colour-space conversion %d (CONTROL0 0x%08X), draw #%u\n",
                    csc, s_vsh.control0, s_gpu.draws);
        } else if (!csc && yuv && !(noted & 2)) {
            noted |= 2;
            fprintf(stderr, "  [GPU] YUV texture (0x%X) on stage 0 with CONTROL0 conversion off"
                    " (the hardware shows raw YCbCr; D3D11/Metal still convert at decode); draw #%u\n",
                    s_gpu.tex.color, s_gpu.draws);
        }
    }
    if (s_backend->on_draw) {
        uint64_t t0 = rt_now();
        struct nv2a_pb_draw d;
        d.prim         = s_gpu.prim;
        d.attr         = s_gpu.attr;
        d.idx          = s_gpu.idx;
        d.idx_count    = s_gpu.idx_count;
        d.inline_data  = s_gpu.inline_active;
        d.inline_buf   = s_gpu.inline_buf;
        d.inline_bytes = s_gpu.inline_count * 4;
        d.program      = vsh_batch_active();
        d.edge         = s_draw_edge;
        if (cpu_px_on()) {
            uint32_t before[4] = {0};
            float zb[4] = {0};
            int n;
            for (n = 0; n < s_cpx_n; n++) {
                before[n] = cpu_px_read(n);
                zb[n] = cpu_px_z(n);
            }
            if (!tri_rewrite_draw(&d))
                s_backend->on_draw(&d);
            cpu_px_report(before, zb);
        } else if (!tri_rewrite_draw(&d))
            s_backend->on_draw(&d);
        {
            uint64_t d_ns = rt_now() - t0;
            s_perf.draw += d_ns;
            s_perf.draw_all += d_ns;
            if (nv2a_split) {       /* RECOMP_TRACE=pb_split (BO-282.12) */
                int k = !s_gpu.inline_active ? PBD_ARRAY : s_gpu.imm_count ? PBD_IMM : PBD_INLINE;
                nv2a_split->kd[k]++;
                nv2a_split->kv[k] += s_gpu.idx_count;
                nv2a_split->kd_ns[k] += d_ns;
            }
        }
        if (s_backend->writes_back)
            s_gpu_backend_batches++;
    }
    vsh_fog_carry_update();
    vsh_inline_carry_update();
    s_perf.batches++;

    if (recomp_env(RENV_PB_EXEC_VERBOSE)) {
        static int shown;
        if (shown++ < 6) {
            fprintf(stderr, "  [GPU] prim %u, %u indices, pos attr:"
                            " off 0x%08X type %u size %u stride %u\n",
                    s_gpu.prim, s_gpu.idx_count, s_gpu.attr[0].offset,
                    s_gpu.attr[0].type, s_gpu.attr[0].size, s_gpu.attr[0].stride);
            /* The texture stage, for either kind of batch. This used to print
             * only for inline batches, which meant a title drawing through
             * vertex arrays -- Half-Life 2's menu, for one -- showed no
             * texture state at all, and the reason a quad sampled flat was
             * invisible. */
            fprintf(stderr, "  [GPU]   tex: off 0x%08X %ux%u pitch %u"
                            " colour 0x%02X swizzled %d valid %d\n",
                    s_gpu.tex.offset, s_gpu.tex.width, s_gpu.tex.height,
                    s_gpu.tex.pitch, s_gpu.tex.color,
                    d3d8_format_is_swizzled(s_gpu.tex.color), s_gpu.tex.valid);
            {
                uint32_t k;
                for (k = 0; k < s_gpu.idx_count && k < 3; k++) {
                    float t[2];
                    if (fetch_texcoord(s_gpu.idx[k], t))
                        fprintf(stderr, "  [GPU]   uv[%u] = %.3f %.3f\n",
                                k, t[0], t[1]);
                }
            }
            /* An inline batch has no guest buffer to go and look at -- the
             * vertices are the payload -- so print the payload too. */
            if (s_gpu.inline_active) {
                uint32_t k;
                fprintf(stderr, "  [GPU]   inline %u dwords:", s_gpu.inline_count);
                for (k = 0; k < s_gpu.inline_count && k < 16; k++)
                    fprintf(stderr, " %08X", s_gpu.inline_buf[k]);
                fprintf(stderr, "\n");
                for (k = 0; k < s_gpu.idx_count && k < 4; k++) {
                    float t[2];
                    if (fetch_texcoord(s_gpu.idx[k], t))
                        fprintf(stderr, "  [GPU]   uv[%u] = %.3f %.3f\n",
                                k, t[0], t[1]);
                }
                fprintf(stderr, "  [GPU]   tex: off 0x%08X %ux%u pitch %u"
                                " colour 0x%02X valid %d\n",
                        s_gpu.tex.offset, s_gpu.tex.width, s_gpu.tex.height,
                        s_gpu.tex.pitch, s_gpu.tex.color, s_gpu.tex.valid);
            }
            {
                /* Every attribute the batch has, not just position. If the
                 * other streams carry data and position does not, the problem
                 * is one buffer rather than the whole vertex path. */
                const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
                uint32_t a, k;
                for (a = 0; a < NV_VERTEX_ATTRS; a++) {
                    const VertexAttr *at = &s_gpu.attr[a];
                    uint32_t nz = 0;
                    if (!at->offset || !at->size)
                        continue;
                    for (k = 0; k < 64; k++)
                        if (mem[at->offset + k]) nz++;
                    fprintf(stderr, "  [GPU]   attr%-2u off 0x%08X type %u"
                                    " size %u stride %-3u  %u/64 bytes set\n",
                            a, at->offset, at->type, at->size, at->stride, nz);
                }
            }
            {
                /* Raw bytes at the array, in case the values read as zero:
                 * that looks the same whether the offset is wrong or the
                 * buffer genuinely has not been filled yet. */
                const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
                uint32_t k;
                fprintf(stderr, "  [GPU]   bytes @0x%08X:", s_gpu.attr[0].offset);
                for (k = 0; k < 32; k++)
                    fprintf(stderr, " %02X", mem[s_gpu.attr[0].offset + k]);
                fprintf(stderr, "\n");
                fprintf(stderr, "  [GPU]   indices:");
                for (k = 0; k < s_gpu.idx_count && k < 8; k++)
                    fprintf(stderr, " %u", s_gpu.idx[k]);
                fprintf(stderr, "\n");
            }
            for (i = 0; i < s_gpu.idx_count && i < 3; i++) {
                if (fetch_attr(&s_gpu.attr[0], s_gpu.idx[i], v))
                    fprintf(stderr, "  [GPU]   v[%u] = %.3f %.3f %.3f %.3f\n",
                            s_gpu.idx[i], v[0], v[1], v[2], v[3]);
            }
        }
    }
}

/* Draw the vertices the title wrote straight into the pushbuffer.
 *
 * INLINE_ARRAY carries no offsets and no indices: the dwords between BEGIN and
 * END *are* the vertex buffer, packed in attribute order using the same
 * SET_VERTEX_DATA_ARRAY_FORMAT registers an ordinary array would use. So the
 * whole batch is describable as a vertex array whose base happens to be that
 * payload, which means synthesising the layout and handing it to the existing
 * path -- rather than a second copy of the topology and rasterisation code.
 *
 * The title's own attribute table is saved and put back: these offsets and
 * strides are ours, and it has not stopped using its.
 *
 * Each attribute takes its format's own bytes, aligned only to its element
 * size, as xemu lays an inline vertex out. Padding every component to a dword was exact only for
 * float and D3DCOLOR: Midtown Madness 3 draws its front end with S1
 * (normalised short) positions and texcoords inline, a 16-byte vertex read
 * as 28, so every vertex after the first came from the wrong bytes and many
 * landed at the corner (0, 0): long fans across the screen [verified: its
 * vtx_record, stride 28 for S1x2 + D3DCOLOR + S1x4, 2026-11-30].
 */
static void ff_transform(uint32_t *base, uint32_t stride, uint32_t n,
                         uint32_t size);

/* The fewest vertices one primitive of the batch's type takes: a point list
 * draws from one vertex and a line from two, so a batch below three is not
 * empty for them (a single point sprite was dropped here). */
static uint32_t prim_min_verts(void)
{
    switch (s_gpu.prim) {
    case NV_PRIM_POINTS:                                                 return 1;
    case NV_PRIM_LINES: case NV_PRIM_LINE_LOOP: case NV_PRIM_LINE_STRIP: return 2;
    default:                                                             return 3;
    }
}

static void draw_inline_array(void)
{
    VertexAttr saved[NV_VERTEX_ATTRS];
    uint32_t off = 0, a, i, vsize, count;

    memcpy(saved, s_gpu.attr, sizeof saved);

    for (a = 0; a < NV_VERTEX_ATTRS; a++) {
        uint32_t bytes;
        if (!s_gpu.attr[a].size)
            continue;
        switch (s_gpu.attr[a].type) {
        case NV2A_VTX_D3DCOLOR: bytes = 4;                        break;
        case NV2A_VTX_UBYTE:    bytes = s_gpu.attr[a].size;       break;
        case NV2A_VTX_S1:
        case NV2A_VTX_S32K:     bytes = 2 * s_gpu.attr[a].size;   break;
        case NV2A_VTX_CMP:      bytes = 4;                        break;
        default:                bytes = 4 * s_gpu.attr[a].size;   break;
        }
        /* Every attribute starts on a 4-byte boundary and the vertex is a
         * whole number of words, whatever the attribute's own element size
         * (nxdk_pgraph_tests #392, Inline_array_attribute_alignment: UB x1-3
         * and S1/S32K x1, x3 spacers [verified from the test's hardware
         * results as its source describes them: every Padded cell matches the
         * spacer-less one, every Packed one is garbled]; xemu 0a43ed5f made
         * the same change; NHL Hitz Pro's exploding vertices, xemu #1850). The old rule here, xemu's before that, aligned to the
         * element size only. Float, D3DCOLOR and CMP attributes -- MM3's
         * 16-byte vertex, Burnout 3's glow sprites -- lay out as before. */
        off = (off + 3u) & ~3u;
        s_gpu.attr[a].offset = off;
        off += bytes;
        off = (off + 3u) & ~3u;
    }
    vsize = off;
    if (!vsize)
        goto out;

    count = (s_gpu.inline_count * 4) / vsize;
    if (count < prim_min_verts() || count > NV_MAX_INDICES)
        goto out;
    for (a = 0; a < NV_VERTEX_ATTRS; a++)
        if (s_gpu.attr[a].size)
            s_gpu.attr[a].stride = vsize;

    for (i = 0; i < count; i++)
        s_gpu.idx[i] = (uint16_t)i;
    s_gpu.idx_count = count;

    /* Fixed-function mode: positions through the composite matrix, as for
     * immediate mode (ff_transform). Burnout 3 draws its glow sprites this
     * way, one QUADS batch of float3 position, D3DCOLOR and float2 texture
     * coordinates each. */
    if ((s_vsh.mode & 3u) == 0 && s_gpu.attr[0].size >= 3
            && s_gpu.attr[0].type == NV2A_VTX_FLOAT) {
        if (ff_prog_routes()) {
            s_ff_cpu_pending.base = &s_gpu.inline_buf[s_gpu.attr[0].offset / 4];
            s_ff_cpu_pending.stride = vsize / 4;
            s_ff_cpu_pending.n = count;
            s_ff_cpu_pending.size = s_gpu.attr[0].size;
        } else {
            ff_transform(&s_gpu.inline_buf[s_gpu.attr[0].offset / 4], vsize / 4,
                         count, s_gpu.attr[0].size);
        }
        s_ff_inline_batches++;
    }

    s_gpu.inline_active = 1;
    draw_primitive();
    s_gpu.inline_active = 0;
    s_ff_cpu_pending.n = 0;

out:
    memcpy(s_gpu.attr, saved, sizeof saved);
    s_gpu.idx_count = 0;
}

/* Fixed-function batches (immediate mode, INLINE_ARRAY): the position
 * through the composite matrix, to the surface pixels the pass-through path
 * takes.
 *
 * The backends (and the CPU rasteriser) draw a batch in fixed-function mode
 * as already transformed: its position is read as x, y in surface pixels and
 * z in depth units. That holds for what the title draws in screen space, but
 * Burnout 3 also draws its additive effects in fixed-function mode, with
 * XDK D3D's composite matrix (in context rows 0..3) doing the transform on
 * the GPU: the particles (sub_000367C0: sparks and the like, QUADS of
 * SET_VERTEX_DATA4UB colour, 2F texcoord, 4F position in view space, the
 * composite being projection times viewport) and the glow sprites (boost
 * exhaust flames, the sun's lens flare: INLINE_ARRAY QUADS of float3 world
 * position, D3DCOLOR, float2 texcoord, the composite the whole
 * world-view-projection-viewport). Read as pixels, every one of those quads
 * landed in a few pixels at the top-left corner: no sparks, no boost
 * flames.
 *
 * As the transform unit does in this mode (xemu vsh-ff: the position times
 * the composite matrix, then the divide by w): out.j = dot(pos, CMAT row j),
 * then x, y, z over w. A screen-space batch carries a composite that leaves
 * it where it is (identity rows, w = 1), so it is unchanged. Nothing here
 * clips at the near plane: a vertex between the eye and the plane is still
 * divided, which stretches its primitive towards the edge of the screen
 * (a spark flying past the camera draws as a long streak; the GPU would
 * end it at the plane). A vertex at or behind the eye (w <= 0) cannot be
 * divided: a primitive of a list (points, lines, triangles, quads) with one
 * is collapsed to a point, drawing nothing; for the other primitives the
 * vertex is pushed out to w = epsilon. Lighting, texgen and
 * the texture matrices are not applied: the particles use none of them, and
 * the colour and texture coordinates go through as the title gave them. */

/* Positions of one batch: `n` vertices `stride` dwords apart from `base`,
 * `size` floats each (3: w is 1). */
static void ff_transform(uint32_t *base, uint32_t stride, uint32_t n,
                         uint32_t size)
{
    const float (*m)[4] = s_vsh.c;          /* CMAT0..3: context rows 0..3 */
    uint32_t i, k, per = 0;

    /* A pretransformed (screen-space) batch has the identity composite:
     * leave it exactly as it was, whatever its w. */
    if (m[0][0] == 1.0f && m[0][1] == 0.0f && m[0][2] == 0.0f && m[0][3] == 0.0f &&
        m[1][0] == 0.0f && m[1][1] == 1.0f && m[1][2] == 0.0f && m[1][3] == 0.0f &&
        m[2][0] == 0.0f && m[2][1] == 0.0f && m[2][2] == 1.0f && m[2][3] == 0.0f &&
        m[3][0] == 0.0f && m[3][1] == 0.0f && m[3][2] == 0.0f && m[3][3] == 1.0f)
        return;

    switch (s_gpu.prim) {
    case NV_PRIM_POINTS:    per = 1; break;
    case NV_PRIM_LINES:     per = 2; break;
    case NV_PRIM_TRIANGLES: per = 3; break;
    case NV_PRIM_QUADS:     per = 4; break;
    default:                break;
    }
    for (i = 0; i < n; i++) {
        float *p = (float *)&base[i * stride];
        float in[4] = { p[0], p[1], p[2], size >= 4 ? p[3] : 1.0f };
        float o[4];
        for (k = 0; k < 4; k++)
            o[k] = in[0] * m[k][0] + in[1] * m[k][1] + in[2] * m[k][2] + in[3] * m[k][3];
        /* Behind the eye (w), or in front of the near plane (z below 0
         * once divided; the composite puts z in depth units). There is no
         * clipping: projected, such a vertex turns a spark into a streak
         * across the screen. */
        if (!(o[3] > 1e-6f) || (per && o[2] < 0.0f)) {
            if (per) {
                /* Collapse the primitive: every vertex of it to one point
                 * off the surface. */
                uint32_t first = i - i % per, j;
                for (j = first; j < first + per && j < n; j++) {
                    float *q = (float *)&base[j * stride];
                    q[0] = -1.0e6f; q[1] = -1.0e6f; q[2] = 0.0f;
                    if (size >= 4)
                        q[3] = 1.0f;
                }
                s_ff_imm_culled++;
                i = first + per - 1;           /* the rest of it is done */
                continue;
            }
            /* A strip or fan cannot lose one primitive: drop the batch,
             * every vertex to one point off the surface. */
            for (i = 0; i < n; i++) {
                float *q = (float *)&base[i * stride];
                q[0] = -1.0e6f; q[1] = -1.0e6f; q[2] = 0.0f;
                if (size >= 4)
                    q[3] = 1.0f;
            }
            s_ff_imm_culled++;
            return;
        }
        p[0] = o[0] / o[3];
        p[1] = o[1] / o[3];
        p[2] = o[2] / o[3];
        if (size >= 4)
            p[3] = 1.0f / o[3];                /* rhw, as a screen-space vertex */
    }
}

static void imm_ff_transform(void)
{
    s_ff_imm_batches++;
    ff_transform(s_gpu.inline_buf, IMM_VERTEX_DWORDS, s_gpu.imm_count, 4);
}

/* Draw the vertices immediate mode completed.
 *
 * Same trick as draw_inline_array: rather than a second copy of the topology
 * and rasterisation code, describe what was accumulated as an ordinary vertex
 * array and hand it to the existing path. The layout is ours and fixed, so
 * the attribute table is written out here rather than derived from the
 * title's format registers.
 *
 * The title's own table is saved and put back -- it has not stopped using it.
 *
 * Every attribute is a float4 (upstream 5c3a42c). This used to carry
 * position, an attr-3 D3DCOLOR and texcoord 0 only, and read every other
 * attribute once per batch, so a quad with a second texture coordinate got
 * the last vertex's value on all four corners: Burnout 3 composites its
 * whole 3D scene into the frame with exactly such a quad. The D3D11 and
 * Metal backends read the same descriptor, so they had the same bug. */
static void draw_immediate(void)
{
    VertexAttr saved[NV_VERTEX_ATTRS];
    uint32_t i;

    if (s_gpu.imm_count < prim_min_verts())
        return;

    if ((s_vsh.mode & 3u) == 0) {
        if (ff_prog_routes()) {
            s_ff_imm_batches++;
            s_ff_cpu_pending.base = s_gpu.inline_buf;
            s_ff_cpu_pending.stride = IMM_VERTEX_DWORDS;
            s_ff_cpu_pending.n = s_gpu.imm_count;
            s_ff_cpu_pending.size = 4;
        } else {
            imm_ff_transform();
        }
    }

    memcpy(saved, s_gpu.attr, sizeof saved);
    memset(s_gpu.attr, 0, sizeof s_gpu.attr);
    /* Offsets are byte offsets into inline_buf here, not guest addresses --
     * fetch_attr reads them that way while inline_active is set, which is
     * also why 0 is a legal offset for position. */
    for (i = 0; i < NV_VERTEX_ATTRS; i++) {
        s_gpu.attr[i].type = NV2A_VTX_FLOAT;
        s_gpu.attr[i].size = 4;
        s_gpu.attr[i].offset = i * 16;
        s_gpu.attr[i].stride = IMM_VERTEX_DWORDS * 4;
    }

    for (i = 0; i < s_gpu.imm_count && i < NV_MAX_INDICES; i++)
        s_gpu.idx[i] = (uint16_t)i;
    s_gpu.idx_count = i;

    /* fetch_attr bounds-checks against inline_count dwords. */
    s_gpu.inline_count = s_gpu.imm_count * IMM_VERTEX_DWORDS;
    s_gpu.inline_active = 1;
    s_draw_edge = s_imm_edge;
    draw_primitive();
    s_draw_edge = NULL;
    s_gpu.inline_active = 0;
    s_ff_cpu_pending.n = 0;

    memcpy(s_gpu.attr, saved, sizeof saved);
    s_gpu.idx_count = 0;
    s_gpu.inline_count = 0;
}

/* A vertex is complete: append every attribute's current inline value
 * (s_vsh.inl, kept by vsh_inline_attr for every SET_VERTEX_DATA* form) in
 * the layout draw_immediate describes. An attribute the batch never set
 * carries its standing value, as on the GPU. */
/* The batch has filled inline_buf: draw what it holds and carry on with an
 * empty buffer, so a long batch is drawn in pieces instead of cut short.
 * Burnout 3 draws all its additive particles (sparks, boost flames, glows)
 * as one immediate-mode QUADS batch of up to a few thousand vertices; with
 * every attribute a float4 the buffer holds 1024, and everything past them
 * was dropped without a word, the sparks among it. What is kept for the next
 * piece is what the primitive needs to go on: nothing for a list (the piece
 * ends on a whole primitive), the last two vertices of a strip (the piece
 * holds an even number, so the winding stays in step), the first and the
 * last of a fan. A line loop cannot be split (its closing line needs the
 * first vertex); its overflow is dropped, as before, and counted. Returns 1
 * if there is room for another vertex. */
static int imm_flush_full(void)
{
    uint32_t n = s_gpu.imm_count, per = 0, keep_first = 0, keep_last = 0, i;

    switch (s_gpu.prim) {
    case NV_PRIM_POINTS:         per = 1; break;
    case NV_PRIM_LINES:          per = 2; break;
    case NV_PRIM_TRIANGLES:      per = 3; break;
    case NV_PRIM_QUADS:          per = 4; break;
    case NV_PRIM_LINE_STRIP:     keep_last = 1; break;
    case NV_PRIM_TRIANGLE_STRIP:
    case NV_PRIM_QUAD_STRIP:     keep_last = 2; n &= ~1u; break;
    case NV_PRIM_TRIANGLE_FAN:
    case NV_PRIM_POLYGON:        keep_first = 1; keep_last = 1; break;
    default:                     return 0;            /* LINE_LOOP */
    }
    if (per)
        n -= n % per;
    if (n < 3 + keep_first)
        return 0;

    {
        uint32_t tail[3 * IMM_VERTEX_DWORDS];
        uint32_t nt = 0;
        uint32_t first[IMM_VERTEX_DWORDS];
        uint8_t tail_edge[3], first_edge = s_imm_edge[0];

        if (keep_first)
            memcpy(first, &s_gpu.inline_buf[0], sizeof first);
        /* The kept tail of the piece, then whatever followed it. */
        for (i = n - keep_last; i < s_gpu.imm_count && nt < 3; i++, nt++) {
            memcpy(&tail[nt * IMM_VERTEX_DWORDS],
                   &s_gpu.inline_buf[i * IMM_VERTEX_DWORDS],
                   IMM_VERTEX_DWORDS * 4);
            tail_edge[nt] = s_imm_edge[i];
        }
        s_gpu.imm_count = n;
        draw_immediate();
        s_imm_flushes++;

        s_gpu.imm_count = 0;
        if (keep_first) {
            memcpy(&s_gpu.inline_buf[0], first, sizeof first);
            s_imm_edge[0] = first_edge;
            s_gpu.imm_count = 1;
        }
        for (i = 0; i < nt; i++) {
            memcpy(&s_gpu.inline_buf[s_gpu.imm_count * IMM_VERTEX_DWORDS],
                   &tail[i * IMM_VERTEX_DWORDS], IMM_VERTEX_DWORDS * 4);
            s_imm_edge[s_gpu.imm_count] = tail_edge[i];
            s_gpu.imm_count++;
        }
    }
    return (s_gpu.imm_count + 1) * IMM_VERTEX_DWORDS <= NV_MAX_INLINE;
}

static void imm_emit_vertex(void)
{
    uint32_t at = s_gpu.imm_count * IMM_VERTEX_DWORDS;

    if (!s_gpu.prim)
        return;
    if (at + IMM_VERTEX_DWORDS > NV_MAX_INLINE) {
        if (!imm_flush_full()) {
            if (!s_imm_dropped++)
                fprintf(stderr, "  [GPU] immediate-mode batch (primitive %u)"
                        " over %u vertices: the rest is dropped\n",
                        (unsigned)s_gpu.prim,
                        (unsigned)(NV_MAX_INLINE / IMM_VERTEX_DWORDS));
            return;
        }
        at = s_gpu.imm_count * IMM_VERTEX_DWORDS;
    }
    memcpy(&s_gpu.inline_buf[at], s_vsh.inl, sizeof s_vsh.inl);
    s_imm_edge[s_gpu.imm_count] = (uint8_t)nv2a_edge_flag(&s_vsh);
    s_gpu.imm_count++;
}

/* The immediate-mode writes (xemu pgraph.c SET_VERTEX_DATA*). Returns 1 if
 * `method` was one of them. The values themselves are recorded by
 * vsh_inline_attr, which runs first; this decides when a vertex is complete:
 * the last component of attribute 0, the position, in whichever form it
 * arrives (VERTEX3F/4F, DATA2F/4F/2S/4S/4UB).
 *
 * Split out because it is a range test against seven separate bases, and
 * that reads better than seven more cases in an already long switch.
 */
static int imm_vertex_method(uint32_t method, uint32_t param)
{
    uint32_t off;
    (void)param;

    /* A named attribute method (stored by vsh_inline_attr): never the
     * position, so it completes no vertex. */
    if (method >= NV097_NAMED_ATTR_FIRST && method < NV097_NAMED_ATTR_END)
        return (named_attr_entry(method) & 0xF) != 0;
    if (method >= NV097_SET_VERTEX4F && method < NV097_SET_VERTEX4F + 16) {
        if ((method - NV097_SET_VERTEX4F) / 4 == 3)   /* w completes it */
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX3F && method < NV097_SET_VERTEX3F + 12) {
        if ((method - NV097_SET_VERTEX3F) / 4 == 2)   /* z; w is 1 */
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA2F_M
            && method < NV097_SET_VERTEX_DATA2F_M + NV_VERTEX_ATTRS * 8) {
        off = method - NV097_SET_VERTEX_DATA2F_M;
        if (off / 8 == 0 && (off % 8) / 4 == 1)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4F_M
            && method < NV097_SET_VERTEX_DATA4F_M + NV_VERTEX_ATTRS * 16) {
        off = method - NV097_SET_VERTEX_DATA4F_M;
        if (off / 16 == 0 && (off % 16) / 4 == 3)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA2S_M
            && method < NV097_SET_VERTEX_DATA2S_M + NV_VERTEX_ATTRS * 4) {
        if ((method - NV097_SET_VERTEX_DATA2S_M) / 4 == 0)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4UB
            && method < NV097_SET_VERTEX_DATA4UB + NV_VERTEX_ATTRS * 4) {
        if ((method - NV097_SET_VERTEX_DATA4UB) / 4 == 0)
            imm_emit_vertex();
        return 1;
    }
    if (method >= NV097_SET_VERTEX_DATA4S_M_M
            && method < NV097_SET_VERTEX_DATA4S_M_M + NV_VERTEX_ATTRS * 8) {
        off = method - NV097_SET_VERTEX_DATA4S_M_M;
        if (off / 8 == 0 && (off % 8) / 4 == 1)
            imm_emit_vertex();
        return 1;
    }
    return 0;
}
/* RECOMP_FLIP_PACING=vblank: hold the flip until the vblank the swap asked
 * for, as the hardware does.
 *
 * XDK D3D's swap does not wait on the CPU. It puts a software method in the
 * pushbuffer, NO_OPERATION with a parameter of (address | interval) << 5 | 1,
 * and then FLIP_STALL. On the console the NOP raises the GPU interrupt, whose
 * handler schedules the flip for a vblank, and FLIP_STALL keeps the GPU
 * from going on until the flip has happened. The title's CPU is held back
 * only through the GPU: the fence and pushbuffer-space waits catch up with
 * a stalled GPU. Here neither the interrupt nor the scanout exists, so the
 * flip went through at once and a title that steps its simulation per frame
 * ran as fast as the host could draw.
 *
 * The scheduling below is the interrupt handler's own, read from Burnout 3
 * (XDK 5849 D3D8LTCG): sub_00357000 calls sub_00357250 for method 0x100,
 * which takes the low five bits as the software method (1: swap) and, at
 * 0x00357274-0x003572D2: target = last target + (param >> 5 & 7); when that
 * vblank has already passed, now if bit 3 of (param >> 5) is set (the
 * "immediate when late" interval flag), else the next vblank. The swap that
 * writes it is sub_00350DB0 (0x00350E15-0x00350E5A).
 *
 * This runs on the executor's thread, the nv2a-ack thread, which stands in
 * for the GPU, so waiting here is the GPU stalling. The vblank count comes
 * from the kernel's vblank clock, so this needs RECOMP_VBLANK; without a
 * vblank arriving the wait gives up and the pacing turns itself off. */
static int      s_flip_pacing = -1;   /* -1 unread, 0 off, 1 on */
/* The host grid: while the title asks for it (xbox_FlipHostRate,
 * kernel_pacing.h: graphics.high_refresh), a flip is held to a grid of host
 * time at the display's rate instead of to the swap's vblank;
 * RECOMP_FLIP_PACING=host:<Hz> gives the rate instead (a run without a
 * display) and is vblank pacing otherwise. The emulated vblank goes on at
 * 60 Hz for everything else that counts it (the XMV player, D3D's vblank
 * counter); only the flip is no longer tied to it. For a title whose
 * simulation keeps its own clock between flips: one that steps once a flip
 * runs fast. */
static uint64_t s_host_env_ns;        /* RECOMP_FLIP_PACING=host:<Hz>, 0 none */
static uint64_t s_host_due_ns;        /* the grid's next edge */
static uint64_t s_host_per_ns;        /* the grid's period in force */
static int      s_host_pending;       /* the pending swap is on the grid */
static int      s_host_frame;         /* the frame being presented was held to it */
static uint32_t s_host_swaps;         /* swaps seen, for the title (xbox_FlipHostGridNote) */
static uint64_t s_host_ready_ns;      /* the held frame was ready to go (its FLIP_STALL) */
/* RECOMP_TRACE=pacing: what the swaps asked for and what the executor did,
 * per window of flips (pace_report). Counted whether pacing is on or not. */
static struct {
    uint32_t iv[8];        /* swaps by interval, (param >> 5) & 7 */
    uint32_t imm;          /* with the "immediate when late" flag */
    uint32_t late;         /* whose target vblank had already passed */
    uint32_t swaps;
    uint64_t stall_ns;     /* the executor held in flip_pacing_stall */
} s_pace;
/* Never reset: RECOMP_TRACE=frametime's running totals. */
static uint64_t s_hold_all;
static uint32_t s_last_iv = 1;
static int      s_last_late;
static int      s_swap_pending;
static uint32_t s_swap_target;        /* vblank the pending flip waits for */
/* The vblank the title asked for (before a late swap is moved on) and its
 * interval, for power mode Auto (xbox_PacingHoldSample). */
static uint32_t s_swap_asked, s_swap_asked_iv;
static uint32_t s_swap_last;          /* the handler's last target */

/* Flip pacing turned itself off (three 100 ms waits with no vblank): the
 * vblank count then, and its time. When vblanks come again it is turned
 * back on (BO-210): a stalled timer thread or a debugger stop no longer
 * leaves the rest of the session unpaced. */
static int      s_flip_pacing_gaveup;
static uint32_t s_flip_pacing_gaveup_count;

static void flip_pacing_give_up(void)
{
    s_flip_pacing = 0;
    s_flip_pacing_gaveup = 1;
    s_flip_pacing_gaveup_count = xbox_VblankCount();
    XR_NOTICE("  [GPU] flip pacing off: no vblank arrived in 100 ms three times"
              " (is RECOMP_VBLANK set?); back on when vblanks come again\n");
}

static int flip_pacing_on(void)
{
    if (s_flip_pacing_gaveup && !s_flip_pacing
            && xbox_VblankCount() - s_flip_pacing_gaveup_count >= 6) {
        /* Six vblanks since: 100 ms of them. */
        s_flip_pacing = 1;
        s_flip_pacing_gaveup = 0;
        s_swap_last = xbox_VblankCount();
        XR_NOTICE("  [GPU] flip pacing back on: vblanks arrive again\n");
    }
    if (s_flip_pacing < 0) {
        const char *e = recomp_env(RENV_FLIP_PACING);
        /* host:<Hz> is vblank pacing too, while the title asks for no grid. */
        s_flip_pacing = e && (!strcmp(e, "vblank") || !strncmp(e, "host:", 5));
        if (e && !strncmp(e, "host:", 5)) {
            double hz = atof(e + 5);
            if (hz >= 24.0 && hz <= 1000.0) {
                s_host_env_ns = (uint64_t)(1e9 / hz + 0.5);
                fprintf(stderr, "  [GPU] flip pacing: a %.3f Hz host grid while the title"
                        " asks for one (RECOMP_FLIP_PACING=%s)\n", hz, e);
            } else {
                fprintf(stderr, "  [GPU] RECOMP_FLIP_PACING=%s: the rate is 24 to 1000 Hz;"
                        " the display's is used\n", e);
            }
        }
        if (s_flip_pacing)
            fprintf(stderr, "  [GPU] flip pacing: FLIP_STALL holds until the"
                    " swap's vblank (RECOMP_FLIP_PACING=vblank)\n");
    }
    return s_flip_pacing;
}

/* RECOMP_DEBUG=flip_cost=<us>[,flip_cost_jitter=<us>] (BO-241 test): the
 * executor works that much longer on each frame held to the host grid,
 * spread evenly by the jitter either way, so a run without a slow machine
 * misses the grid's edges as one does. One cached flag when off. */
static void flip_cost_sleep(void)
{
    static int us = -1, jit;
    static uint32_t rnd = 0x9E3779B9u;
    int d;

    if (us < 0) {
        const char *v = recomp_env(RENV_FLIP_COST), *j = recomp_env(RENV_FLIP_COST_JITTER);
        us = v ? atoi(v) : 0;
        jit = j ? atoi(j) : 0;
        if (us < 0) us = 0;
        if (jit < 0 || jit > us) jit = us;
        if (us)
            fprintf(stderr, "  [GPU] flip_cost: %d us +- %d a frame on the host grid\n", us, jit);
    }
    if (!us)
        return;
    rnd = rnd * 1664525u + 1013904223u;
    d = us + (jit ? (int)((rnd >> 8) % (uint32_t)(2 * jit + 1)) - jit : 0);
    if (d > 0)
        xbox_HostSleepNs((uint64_t)d * 1000u);
}

/* hr_spin (BO-241): while the host grid runs, the executor spins instead
 * of sleeping when it has nothing to do -- the hold to the grid's edge
 * here, and the ack loop's 50 us naps between kicks (xbox_memory_layout.c).
 * On the Deck at 90 Hz the naps cost the executor ~13% of its clock against
 * 60 Hz mode, where the vblank hold spins (the governor reads a thread that
 * sleeps a third of each frame as half idle). On by default whenever the
 * grid runs (graphics.high_refresh), behind the idle guard below;
 * RECOMP_DEBUG=hr_spin=0 naps as before.
 * Off the grid nothing changes: callers test s_host_due_ns first. Executor
 * thread only. */
static int hr_spin_asked(void)
{
    static int on = -1;
    if (on < 0) {
        const char *v = recomp_env(RENV_HR_SPIN);
        on = !(v && *v == '0');
        fprintf(stderr, "  [GPU] hr_spin %s: the executor %s while idle on the host grid\n",
                on ? "on" : "off", on ? "spins" : "naps");
    }
    return on;
}

/* The idle guard (from be12b9c8, without its hr_early_ack): spin only while
 * the frames leave little to hold for. The share of the period each grid
 * frame held for, averaged over ~8 frames; on below 30%, off above 40%. A
 * race on the Deck at 90 Hz holds ~11%; a pause menu most of the period,
 * where a spin would run a core for nothing. Executor thread writes;
 * the ack thread reads s_spin_ok (a stale value only delays the switch). */
static volatile int s_spin_ok;
static uint32_t     s_hold_share_q16 = 1u << 15;   /* 0.5 to start */

static void hr_spin_guard(uint64_t ready, uint64_t due, uint64_t per)
{
    uint64_t h = due > ready ? due - ready : 0;
    uint32_t share = per ? (uint32_t)((h >= per ? per : h) * 65536u / per) : 0;
    s_hold_share_q16 = s_hold_share_q16 - (s_hold_share_q16 >> 3) + (share >> 3);
    if (s_hold_share_q16 < 19661u)        /* 0.30 */
        s_spin_ok = 1;
    else if (s_hold_share_q16 > 26214u)   /* 0.40 */
        s_spin_ok = 0;
}

int nv2a_pb_idle_spin(void)
{
    return s_host_due_ns && hr_spin_asked() && s_spin_ok;
}

/* NO_OPERATION: a swap's software method schedules its vblank. */
static void flip_pacing_swap(uint32_t param)
{
    uint32_t now, target, arg;

    if ((param & 0x1F) != 1)
        return;
    arg = param >> 5;
    /* RECOMP_TRACE=pacing: say when the title changes its interval. */
    {
        static uint32_t last_iv = 1;
        static int on = -1;
        if (on < 0) {
            const char *e = recomp_env(RENV_PACING_TRACE);
            on = e && *e && *e != '0';
        }
        if (on && (arg & 7) != last_iv) {
            fprintf(stderr, "[PACING] swap interval %u -> %u at flip %u, %lu ms\n",
                    last_iv, arg & 7, s_gpu.flips, xbox_log_ms());
            last_iv = arg & 7;
        }
    }
    if (xbox_LatOn()) {
        char b[16];
        snprintf(b, sizeof b, "%u", arg & 7);
        xbox_LatRow('S', s_gpu.flips, 0, b);
    }
    s_pace.iv[arg & 7]++;
    s_pace.imm += (arg & 8) != 0;
    s_pace.swaps++;
    s_last_iv = arg & 7;
    s_last_late = 0;
    s_host_swaps++;
    s_host_frame = 0;
    {
        int vb = flip_pacing_on();
        uint64_t per = xbox_FlipHostPeriodNs();

        /* host:<Hz> stands in for the display's rate, while the title asks. */
        if (per && s_host_env_ns)
            per = s_host_env_ns;

        if (per && (arg & 7)) {
            flip_cost_sleep();
            /* The next edge of the host grid, on the display's refreshes
             * when they are reported (flip_grid.h); a frame later than a
             * whole period starts the grid again from now, as a late swap
             * does. */
            uint64_t t = xbox_HostNowNs(), ref = 0, pd = 0, due;
            int g = s_host_env_ns ? 0 : xbox_DisplayGrid(t, &ref, &pd), late;
            /* host:<Hz> stands in for a display: one with its refreshes on
             * a fixed phase (the grid's first edge), as a real one has. */
            if (s_host_env_ns) {
                static uint64_t env_ref;
                if (!env_ref)
                    env_ref = t;
                ref = env_ref;
                pd = s_host_env_ns;
                g = 2;
            }
            due = fg_next_edge(s_host_due_ns, per, g, ref, pd, t, &per, &late);
            if (late) {
                s_pace.late++;
                s_last_late = 1;
            }
            s_host_due_ns = due;
            s_host_per_ns = per;
            s_host_pending = 1;
            s_swap_pending = 1;
            xbox_FlipHostGridNote(s_host_swaps, due, per);
            /* The vblank schedule starts again from now when the grid ends. */
            s_swap_last = xbox_VblankCount();
            return;
        }
        xbox_FlipHostGridNote(s_host_swaps, 0, 0);
        s_host_due_ns = 0;            /* a grid asked for again starts from now */
        if (!vb)
            return;
    }
    now = xbox_VblankCount();
    target = s_swap_last + (arg & 7);
    s_swap_asked = target;
    s_swap_asked_iv = arg & 7;
    if ((int32_t)(target - now) <= 0) {
        s_pace.late++;
        s_last_late = 1;
        target = (arg & 8) ? now : now + 1;
    }
    s_swap_last = target;
    s_swap_target = target;
    s_swap_pending = 1;
}

/* FLIP_STALL: wait for the scheduled vblank. Bounded, so a runtime with no
 * vblank arriving degrades to the old behaviour instead of hanging. */
static void flip_pacing_stall(void)
{
    static int timeouts;
    uint64_t waited = 0, t0;

    if (!s_swap_pending)
        return;
    s_swap_pending = 0;
    t0 = xbox_HostNowNs();
    if (s_host_pending) {
        /* A timed wait for the edge. A sleep can wake a little late (tens
         * of microseconds on macOS and Linux, up to half a millisecond on
         * Windows); only on a grid faster than 200 Hz, where that is a
         * tenth of a period, is the last half millisecond spun. */
        uint64_t t = xbox_HostNowNs();
        uint64_t spin = s_host_per_ns && s_host_per_ns < 5000000ull ? 500000ull : 0;
        s_host_ready_ns = t;
        s_host_pending = 0;
        s_host_frame = 1;
        if (hr_spin_asked()) {
            static uint32_t frames, spun;
            hr_spin_guard(t, s_host_due_ns, s_host_per_ns);
            if (s_spin_ok)
                spin = s_host_per_ns ? s_host_per_ns : 1;   /* all of it */
            spun += s_spin_ok != 0;
            if (++frames == 900) {
                fprintf(stderr, "  [GPU] hr_spin: last 900 grid frames, %u spun (hold share %.2f)\n",
                        spun, s_hold_share_q16 / 65536.0);
                frames = spun = 0;
            }
        }
        if (t < s_host_due_ns && s_host_due_ns - t > spin)
            xbox_HostSleepNs(s_host_due_ns - t - spin);
        if (spin)
            while (xbox_HostNowNs() < s_host_due_ns)
                xbox_CpuRelax();
        goto done;
    }
    /* present.pacing=sleep: block on the vblank's condition variable (the
     * timer thread signals it) instead of polling every 250 us. */
    /* And in a run that does not wait for the clock (host_time.h): the
     * wait is what moves it to the vblank. */
    if (xbox_PacingMode() == XBOX_PACING_SLEEP || xbox_TimeWarpOn()) {
        /* Where the frame stands against the vblank the title asked for:
         * read before the wait, which moves the count. */
        uint64_t asked_edge = xbox_VblankEdgeNs(s_swap_asked);
        if (!xbox_VblankWaitUntil(s_swap_target, 100))
            waited = 100000000ull;
        else
            timeouts = 0;
        xbox_PacingHoldSample(waited ? 0 : s_swap_asked_iv, t0, asked_edge);
        if (waited && ++timeouts >= 3) {
            timeouts = 0;
            flip_pacing_give_up();
        }
        goto done;
    }
    while ((int32_t)(xbox_VblankCount() - s_swap_target) < 0) {
        if (waited >= 100000000ull) {        /* 100 ms: six vblanks */
            if (++timeouts >= 3) {
                timeouts = 0;
                flip_pacing_give_up();
            }
            break;
        }
        xbox_HostSleepNs(250000);
        waited += 250000;
    }
    if (waited < 100000000ull)
        timeouts = 0;
done:
    {
        uint64_t d = xbox_HostNowNs() - t0;
        s_pace.stall_ns += d;
        s_hold_all += d;
    }
}

/* Present the frame just finished: present_pick says which surface that is,
 * for every backend. Before anything qualifies (no draw or clear yet), the
 * old answer: the last surface drawn, else the current one. */
static void flip_present(int early)
{
    present_pick();
    if (s_backend->on_flip) {
        uint64_t t0 = rt_now();
        /* The frame's own vblank, for a presenter that aims its present
         * (present_cadence.h): the one just raised, or with
         * RECOMP_PRESENT_EARLY the one the swap still waits for. */
        /* A frame held to the host grid: its edge, so a presenter aims
         * each frame at its own refresh. */
        xbox_PacingFrameVblank(s_host_frame || (early && s_host_pending) ? s_host_due_ns
                               : early && s_swap_pending ? xbox_VblankEdgeNs(s_swap_target)
                                                         : xbox_VblankLastDue());
        /* A frame on the grid: its swap and edge, for when it is shown. */
        /* Ready to go when its stall began: a sleep that wakes a little
         * after the edge does not make it late. */
        if (s_host_frame || (early && s_host_pending))
            xbox_FlipHostHanded(s_gpu.flips, s_host_swaps, s_host_due_ns, s_host_per_ns,
                                s_host_frame ? s_host_ready_ns : xbox_HostNowNs());
        s_host_frame = 0;
        uint64_t tl0 = xbox_TlNow();
        if (s_present.offset)
            s_backend->on_flip(s_present.offset, s_present.pitch);
        else
            s_backend->on_flip(s_gpu.drawn_offset ? s_gpu.drawn_offset
                                                  : s_gpu.color_offset,
                               s_gpu.pitch);
        if (tl0)
            xbox_TlSpan("on_flip", tl0, xbox_HostNowNs(), s_gpu.flips);
        uint64_t f_ns = rt_now() - t0;
        if (xbox_LatOn())
            xbox_LatRow('E', s_gpu.flips, 0, NULL);
        s_perf.flip += f_ns;            /* Present, for the [PB-PERF] line */
        s_perf.flip_all += f_ns;
    }
}

/* RECOMP_DEBUG=early_commit=0: no on_flip_ready, the frame's GPU work is
 * submitted at on_flip after the hold, as before BO-74 (A/B). */
static int flip_commit_early(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_EARLY_COMMIT);
        on = !(e && *e == '0');
    }
    return on;
}

/* RECOMP_PRESENT_EARLY=1 (BO-74, opt-in): hand a frame to the host
 * when the executor reaches its FLIP_STALL -- the frame is complete there,
 * every draw of it is before the stall in the pushbuffer -- instead of after
 * the vblank hold. The guest still waits for the vblank (the hold, the swap
 * counter, the fences behind it are unchanged), so pacing and game speed
 * are the same; only the host sees the frame sooner, by however long the
 * hold is (the title is usually a frame ahead: the swap of frame N+1 reaches
 * the executor about 1 ms after N's vblank, so up to a frame).
 *
 * Why: the console shows frame N from its vblank on a CRT with no further
 * delay; a host shows it a display refresh or more after the present (the
 * swap chain's vsync and the compositor). Presenting at the stall spends
 * the hold on that, so the photon arrives no later than the console's.
 * UnleashedRecomp and Xerenge (plume) likewise record and present on the
 * swap without waiting on an emulated vblank first. */
static int flip_present_early(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = recomp_env(RENV_PRESENT_EARLY);
        on = e && *e && *e != '0';
        if (on)
            fprintf(stderr, "  [GPU] RECOMP_PRESENT_EARLY: frames go to the host at"
                    " FLIP_STALL, before the vblank hold\n");
    }
    return on;
}

/* RECOMP_TRACE=pacing, every PACE_WINDOW flips: the intervals the swaps
 * asked for, how many were already late, and where the executor's (the
 * nv2a-ack thread's) wall time went: held for the vblank, busy walking the
 * pushbuffer (decode, draws, present), or idle waiting for the title to
 * submit. A frame is guest-bound when idle is large, executor-bound when
 * busy is near the interval. */
#define PACE_WINDOW 600
static void pace_report(uint32_t flips)
{
    static int on = -1;
    static uint64_t w0, scan0, draw0, flip0;
    static uint32_t n;
    uint64_t now, wall, scan, draw, pres, stall;
    const char *e;

    if (on < 0) {
        e = recomp_env(RENV_PACING_TRACE);
        on = e && *e && *e != '0';
    }
    if (!on)
        return;
    now = xbox_HostNowNs();
    if (!w0) {
        w0 = now;
        scan0 = s_perf.scan_all;
        draw0 = s_perf.draw_all;
        flip0 = s_perf.flip_all;
        memset(&s_pace, 0, sizeof s_pace);
        return;
    }
    if (++n < PACE_WINDOW)
        return;
    /* The scan is open at a flip: count it up to now (on the scan's own
     * clock: rt_now is the UTC clock on Windows, not xbox_HostNowNs). */
    scan = s_perf.scan_all + (rt_now() - s_perf.scan_t0) - scan0;
    draw = s_perf.draw_all - draw0;
    pres = s_perf.flip_all - flip0;
    wall = now - w0;
    stall = s_pace.stall_ns;
    fprintf(stderr, "[PACING] swaps %u: interval 0:%u 1:%u 2:%u 3:%u 4+:%u"
            " immediate-flag %u late %u (flip %u)\n", s_pace.swaps,
            s_pace.iv[0], s_pace.iv[1], s_pace.iv[2], s_pace.iv[3],
            s_pace.iv[4] + s_pace.iv[5] + s_pace.iv[6] + s_pace.iv[7],
            s_pace.imm, s_pace.late, flips);
    fprintf(stderr, "[PACING] executor per flip: wall %.2f ms = vblank hold %.2f"
            " + busy %.2f (draw %.2f, present %.2f, decode %.2f) + idle %.2f\n",
            wall / 1e6 / n, stall / 1e6 / n, (double)(scan - stall) / 1e6 / n,
            draw / 1e6 / n, pres / 1e6 / n,
            (double)(int64_t)(scan - stall - draw - pres) / 1e6 / n,
            (double)(int64_t)(wall - scan) / 1e6 / n);
    n = 0;
    w0 = now;
    scan0 = s_perf.scan_all + (rt_now() - s_perf.scan_t0);
    draw0 = s_perf.draw_all;
    flip0 = s_perf.flip_all;
    memset(&s_pace, 0, sizeof s_pace);
}

/* The two methods that make up most of a frame's words (ARRAY_ELEMENT16 was
 * 53 % and INLINE_ARRAY 5 % of a Silver Lake race's method words): their
 * handlers, called from the switch below and, for subchannel 0, straight
 * from the top of nv2a_pb_exec_method, past the per-method checks (the
 * surface traces, vsh_method's chain of ranges) that never match them. */
static inline void array_element16(uint32_t param)
{
    /* Two 16-bit indices per parameter word. DRAW_ARRAYS and
     * ARRAY_ELEMENT32 can leave the count odd, so with one slot left the
     * first half still goes in. */
    if (s_gpu.prim && s_gpu.idx_count + 2 <= NV_MAX_INDICES) {
        s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(param & 0xFFFF);
        s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(param >> 16);
    } else if (s_gpu.prim) {
        if (s_gpu.idx_count < NV_MAX_INDICES)
            s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(param & 0xFFFF);
        note_idx_overflow();
    }
}

static inline void inline_array(uint32_t param)
{
    /* Vertex data, not a pointer to it. Buffered rather than decoded here
     * because the format is only fully known at END. */
    if (s_gpu.prim && s_gpu.inline_count < NV_MAX_INLINE)
        s_gpu.inline_buf[s_gpu.inline_count++] = param;
    else if (s_gpu.prim && !s_inline_overflow++)
        fprintf(stderr, "  [GPU] INLINE_ARRAY batch over %u dwords:"
                        " the rest is dropped\n", (unsigned)NV_MAX_INLINE);
}

static int s_exec_inited;   /* nv2a_pb_exec_method's first call has run */

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "nv2a_pb_exec_run copies ARRAY_ELEMENT16 words as their two 16-bit halves in memory order"
#endif

/* nv2a_pb_state.h: n parameter words of one non-incrementing header on
 * subchannel 0, ARRAY_ELEMENT16 or INLINE_ARRAY, all at once: what n calls
 * of nv2a_pb_exec_method would do with them (array_element16 and
 * inline_array, word by word), as one copy and one limit check (BO-282:
 * ARRAY_ELEMENT16 is half a race frame's words, and a call per word was
 * most of the walker's time). */
/* ---- draw merging ------------------------------------------------------
 *
 * Consecutive indexed batches of one list primitive under the same state
 * drawn as one: a batch is held at END, and the next one's indices join it
 * while only SET_BEGIN_END (the same primitive), index and DRAW_ARRAYS words
 * and NO_OPERATION 0 come between. Any other method, a block of immediate,
 * inline or constant words, the end of a walk, or a different primitive
 * draws what is held first. Idea from cdetv/xboxrecomp f63524c6a (MIT; Conker
 * 14,400 batches a frame -> ~363 draws); the code is this file's own.
 *
 * It cannot change a pixel: no state moves while a batch is held, a list
 * primitive's primitives are independent of each other, so drawing the
 * concatenation is drawing the batches one after another (the GPU keeps
 * primitive order, the cpu rasteriser draws them in order), and the fog
 * carried to the next batch is the last vertex's either way. Not held: a
 * strip, fan, loop or polygon; a batch whose index count is not whole
 * primitives; one cut at NV_MAX_INDICES; and a batch with a texture stage
 * whose texture lies in the colour or zeta surface it draws into (a GPU
 * renderer copies such a target per draw, s_self, so the second batch reads
 * the first's pixels).
 *
 * A strip, fan or polygon joins too when a GPU renderer draws (Conker's
 * case: one four-vertex fan a quad): it is turned into the triangle list
 * nv2a_prim_to_list makes of it, which is what both GPU renderers draw for
 * it anyway, vertex for vertex, so the triangles and their order are the
 * same. Only under smooth shading (a flat triangle's provoking vertex is
 * the strip's, nv2a_prim_to_list_pv) and filled polygons on both faces (a
 * line or point outline is the primitive's own); never for the cpu
 * rasteriser, which walks strips its own way. A quad strip is left alone.
 * Batches whose vertices together span more than MERGE_SPAN are not joined
 * (each draw gathers its whole index range).
 * RECOMP_DEBUG=draw_merge=0: off (A/B). */
#define MERGE_SPAN 16384u
static uint16_t s_merge_tmp[NV_MAX_INDICES / 2u];
static int s_merge_on = -1;
static struct {
    int held;              /* indices of ended batches wait in s_gpu.idx */
    uint32_t prim;         /* their primitive */
    uint32_t count;        /* how many of s_gpu.idx are theirs */
    uint32_t lo, hi;       /* their index range */
    uint64_t batches, draws_saved, converted;
} s_merge;

/* Whether a strip, fan or polygon may be drawn as its triangle list here
 * (see above). */
static int merge_convertible(uint32_t prim)
{
    return (prim == NV_PRIM_TRIANGLE_STRIP || prim == NV_PRIM_TRIANGLE_FAN
            || prim == NV_PRIM_POLYGON)
        && s_backend != &s_cpu_backend && s_backend != &s_null_backend
        && !nv2a_flat_pv(&s_vsh)
        && nv2a_poly_mode(s_vsh.poly_mode_front) == NV2A_POLY_FILL
        && nv2a_poly_mode(s_vsh.poly_mode_back) == NV2A_POLY_FILL;
}

/* s_gpu.idx[from..] (a strip, fan or polygon) as its triangle list, in
 * place: nv2a_prim_to_list's order. 0 when it would not fit. */
static int merge_convert(uint32_t from, uint32_t prim)
{
    uint32_t n = s_gpu.idx_count - from, i, k = 0;
    const uint16_t *v = s_merge_tmp;

    if (n > NV_MAX_INDICES / 6u || from + 3u * n > NV_MAX_INDICES / 2u)
        return 0;
    memcpy(s_merge_tmp, &s_gpu.idx[from], (size_t)n * sizeof s_gpu.idx[0]);
#define PUT(x) (s_gpu.idx[from + k++] = (x))
    if (prim == NV_PRIM_TRIANGLE_STRIP) {
        for (i = 0; i + 2 < n; i++) {
            if (i & 1) { PUT(v[i + 1]); PUT(v[i]); PUT(v[i + 2]); }
            else       { PUT(v[i]); PUT(v[i + 1]); PUT(v[i + 2]); }
        }
    } else {                              /* fan, polygon */
        for (i = 1; i + 1 < n; i++) { PUT(v[0]); PUT(v[i]); PUT(v[i + 1]); }
    }
#undef PUT
    s_gpu.idx_count = from + k;
    s_merge.converted++;
    return 1;
}

static uint32_t merge_prim_size(uint32_t prim)
{
    switch (prim) {
    case NV_PRIM_POINTS:    return 1;
    case NV_PRIM_LINES:     return 2;
    case NV_PRIM_TRIANGLES: return 3;
    case NV_PRIM_QUADS:     return 4;
    default:                return 0;
    }
}

static int merge_overlaps(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1)
{
    return a0 < b1 && b0 < a1;
}

/* Whether any enabled texture stage reads from the surfaces drawn into. */
static int merge_reads_target(void)
{
    uint32_t pitch = s_gpu.pitch & 0xFFFFu, zpitch = s_gpu.pitch >> 16;
    uint32_t rows = s_gpu.clip_y + s_gpu.clip_h;
    uint32_t c0 = dma_resolve(s_gpu.color_offset), z0 = dma_resolve(s_vsh.zeta_offset);
    uint32_t c1 = c0 + (pitch ? pitch : 0x1000u) * (rows ? rows : 1u);
    uint32_t z1 = z0 + (zpitch ? zpitch : 0x1000u) * (rows ? rows : 1u);
    int st;

    for (st = 0; st < 4; st++) {
        const uint32_t *r = &s_tex_reg[(0x40u * st) / 4];
        uint32_t t0;
        if (!(r[3] & 0x40000000u))      /* CONTROL0 enable */
            continue;
        /* The texture's bytes, over-estimated (8 bytes a texel, mips as
         * much again, six faces): any overlap with either surface is enough
         * to draw each batch alone. */
        {
            uint32_t fmt = r[1], bytes;
            if (nv2a_tex_size_from_format(fmt)) {
                uint64_t b = (8ull << ((fmt >> 20) & 0xFu)) << ((fmt >> 24) & 0xFu);
                b <<= (fmt >> 28) & 0xFu;
                b *= (fmt & 4u) ? 12u : 2u;
                bytes = b > 0x4000000u ? 0x4000000u : (uint32_t)b;
            } else {
                bytes = (r[4] >> 16) * (r[7] & 0x1FFFu);    /* pitch x height */
                if (!bytes)
                    bytes = 0x4000000u;
            }
            t0 = dma_resolve(r[0]);
            if (merge_overlaps(t0, t0 + bytes, c0, c1) || merge_overlaps(t0, t0 + bytes, z0, z1))
                return 1;
        }
    }
    return 0;
}

/* Draw what is held: its indices are the first s_merge.count of s_gpu.idx;
 * any after them (an open batch's, when a block of other words arrives
 * inside it) are kept for that batch. */
static void merge_flush(void)
{
    uint32_t tail, prim;

    if (!s_merge.held)
        return;
    s_merge.held = 0;
    tail = s_gpu.idx_count - s_merge.count;
    prim = s_gpu.prim;
    s_gpu.prim = s_merge.prim;
    s_gpu.idx_count = s_merge.count;
    draw_primitive();
    if (tail)
        memmove(&s_gpu.idx[0], &s_gpu.idx[s_merge.count], (size_t)tail * sizeof s_gpu.idx[0]);
    s_gpu.idx_count = tail;
    s_gpu.prim = prim;
}

void nv2a_pb_exec_merge_flush(void)
{
    merge_flush();
}

/* END of an indexed batch: hold it, or draw it (and anything held). */
static void merge_end(void)
{
    uint32_t from = s_merge.held ? s_merge.count : 0, k, i, lo = 0xFFFFu, hi = 0;
    int joined = s_merge.held;

    if (s_merge_on < 0) {
        const char *e = recomp_env(RENV_DRAW_MERGE);
        s_merge_on = !(e && e[0] == '0');
    }
    if (joined && s_gpu.idx_count <= from)
        return;                                /* an empty batch adds nothing */
    if (!s_merge_on || s_idx_cut || (!joined && merge_reads_target())) {
        if (joined) {                          /* what was held, then this batch */
            uint32_t prim = s_gpu.prim;
            s_gpu.prim = 0;
            merge_flush();
            s_gpu.prim = prim;
        }
        s_merge.held = 0;
        draw_primitive();
        return;
    }
    if (merge_convertible(s_gpu.prim)) {
        if (!merge_convert(from, s_gpu.prim)) {
            if (joined) {                      /* what was held, then this batch as it came */
                uint32_t prim = s_gpu.prim;
                s_gpu.prim = 0;
                merge_flush();
                s_gpu.prim = prim;
            }
            s_merge.held = 0;
            draw_primitive();
            return;
        }
        s_gpu.prim = NV_PRIM_TRIANGLES;
    }
    k = merge_prim_size(s_gpu.prim);
    for (i = from; i < s_gpu.idx_count; i++) {
        lo = s_gpu.idx[i] < lo ? s_gpu.idx[i] : lo;
        hi = s_gpu.idx[i] > hi ? s_gpu.idx[i] : hi;
    }
    if (joined) {
        lo = lo < s_merge.lo ? lo : s_merge.lo;
        hi = hi > s_merge.hi ? hi : s_merge.hi;
    }
    if (!k || (s_gpu.idx_count - from) % k != 0 || s_gpu.idx_count > NV_MAX_INDICES / 2u
            || hi - lo >= MERGE_SPAN) {
        /* Not joinable: what was held first, then this batch on its own. */
        if (joined) {
            uint32_t prim = s_gpu.prim;
            s_gpu.prim = 0;
            merge_flush();                     /* keeps this batch's indices */
            s_gpu.prim = prim;
        }
        s_merge.held = 0;
        draw_primitive();
        return;
    }
    if (joined) {
        s_merge.batches++;
        s_merge.draws_saved++;
    }
    s_merge.held = 1;
    s_merge.prim = s_gpu.prim;
    s_merge.count = s_gpu.idx_count;
    s_merge.lo = lo;
    s_merge.hi = hi;
}

/* A method on its way in: whether it may pass a held batch. */
static inline int merge_passes(uint32_t subch, uint32_t method, uint32_t param)
{
    if (subch != 0)
        return 0;
    switch (method) {
    case NV097_SET_BEGIN_END:
        return param == 0 || param == s_merge.prim
            || (s_merge.prim == NV_PRIM_TRIANGLES && merge_convertible(param));
    case NV097_ARRAY_ELEMENT16:
    case NV097_ARRAY_ELEMENT32:
    case NV097_DRAW_ARRAYS:
        return 1;
    case 0x0100:                          /* NO_OPERATION */
        return param == 0;
    default:
        return 0;
    }
}

/* SET_BEGIN_END with a primitive while a batch is open: the hardware
 * ignores it, whatever the primitive, and the open batch goes on with the
 * vertices sent so far (nxdk_pgraph_tests Degenerate_begin_end
 * BeginWithoutEnd [verified: its golden draws a QUADS begun inside an open
 * TRIANGLES as a triangle, and a POLYGON goes on likewise]; xbased #295:
 * Jedi Academy's missing triangles, xemu #2221). Restarted as before only
 * when a method other than vertex data arrived since the open BEGIN (a
 * state change between: Thrillville [guess: no golden has it]).
 * s_begin_touched: such a method arrived. */
static int s_begin_touched;
static uint32_t s_begin_continued;

static int begin_keeps(uint32_t subch, uint32_t method)
{
    if (subch != 0)
        return 0;
    return method == 0x0100                                   /* NO_OPERATION */
        || method == NV097_SET_BEGIN_END
        || (method >= 0x1500 && method < 0x1700)              /* immediate attributes */
        || (method >= NV097_ARRAY_ELEMENT16 && method <= NV097_INLINE_ARRAY)
        || (method >= 0x1880 && method < 0x1B00);             /* SET_VERTEX_DATA* */
}

static int begin_continues(void)
{
    return s_gpu.prim && !s_begin_touched;
}

int nv2a_pb_exec_run(uint32_t method, const uint32_t *w, uint32_t n)
{
    uint32_t room, m;

    if (!s_exec_inited
            || (method != NV097_ARRAY_ELEMENT16 && method != NV097_INLINE_ARRAY))
        return 0;
    s_perf.methods += n;
    if (s_merge.held && method != NV097_ARRAY_ELEMENT16)
        merge_flush();
    if (!s_gpu.prim || !n)
        return 1;
    if (method == NV097_ARRAY_ELEMENT16) {
        /* Two 16-bit indices a word, low half first: the words' bytes in
         * order on a little-endian host. Whole words while two slots are
         * left, then (one slot left) the first half of the next, and the
         * batch is cut. */
        room = NV_MAX_INDICES - s_gpu.idx_count;
        m = n < room / 2u ? n : room / 2u;
        memcpy(&s_gpu.idx[s_gpu.idx_count], w, (size_t)m * 4u);
        s_gpu.idx_count += 2u * m;
        if (m < n) {
            if (s_gpu.idx_count < NV_MAX_INDICES)
                s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(w[m] & 0xFFFF);
            note_idx_overflow();
        }
        return 1;
    }
    room = NV_MAX_INLINE - s_gpu.inline_count;
    m = n < room ? n : room;
    memcpy(&s_gpu.inline_buf[s_gpu.inline_count], w, (size_t)m * 4u);
    s_gpu.inline_count += m;
    if (m < n) {
        if (!s_inline_overflow)
            fprintf(stderr, "  [GPU] INLINE_ARRAY batch over %u dwords:"
                            " the rest is dropped\n", (unsigned)NV_MAX_INLINE);
        s_inline_overflow += n - m;
    }
    return 1;
}


/* nv2a_pb_state.h (BO-282.12): an immediate-mode run from the walker. A
 * spark shower or a debris cloud is drawn a vertex at a time, three or four
 * headers a vertex (colour, texture coordinate, position), up to 165 000
 * headers a picture; through nv2a_pb_exec_method each parameter word paid
 * for the surface-trace tests, vsh_method's chain of ranges and the switch,
 * none of which these methods ever match (~36 ns a header on a current desktop CPU,
 * 3.5 ms of a crash camera's picture). Here each word does what the default
 * case's two handlers, vsh_inline_attr then imm_vertex_method, do for it
 * (imm_word): xemu's pgraph.c gives each method the same two steps, the
 * attribute's inline value, then pgraph_finish_inline_buffer_vertex on the
 * position's last component. The run stops at the end of the
 * method range it starts in, so a header that runs on into other methods
 * leaves those to the per-word path. RECOMP_DEBUG=pb_imm=0 is the A/B. */
static int s_imm_fast = -1;             /* -1 unread; RECOMP_DEBUG=pb_imm=0 */

static uint32_t imm_span(uint32_t method)
{
    uint32_t end;
    if (method >= NV097_SET_VERTEX_DATA2F_M
            && method < NV097_SET_VERTEX_DATA4F_M + NV_VERTEX_ATTRS * 16)
        end = NV097_SET_VERTEX_DATA4F_M + NV_VERTEX_ATTRS * 16;  /* 2F, 2S, 4UB, 4S, 4F */
    else if (method >= NV097_NAMED_ATTR_FIRST && method < NV097_NAMED_ATTR_END) {
        /* A named attribute method: the run of words that are one, so a
         * word between them is left to the per-word path's report. */
        for (end = method; end < NV097_NAMED_ATTR_END && (named_attr_entry(end) & 0xF);
                end += 4)
            ;
    } else if (method >= NV097_SET_VERTEX4F && method < NV097_SET_VERTEX4F + 16)
        end = NV097_SET_VERTEX4F + 16;
    else if (method >= NV097_SET_VERTEX3F && method < NV097_SET_VERTEX3F + 12)
        end = NV097_SET_VERTEX3F + 12;
    else
        return 0;
    return (end - method) / 4u;
}

/* One parameter word of a method imm_span accepted: vsh_inline_attr's store
 * and imm_vertex_method's test, the form found once by the 64-byte block
 * of 0x1880..0x1AFF instead of by two chains of ranges. tests/nv2a_pb_walk
 * holds it to the per-word path bit for bit. */
static inline void imm_word(uint32_t method, uint32_t param)
{
    uint32_t off;
    float *d;

    if (method >= NV097_NAMED_ATTR_FIRST && method < NV097_NAMED_ATTR_END) {
        named_attr(method, param);              /* completes no vertex */
        return;
    }
    if (method >= NV097_SET_VERTEX_DATA2F_M) {
        off = method - NV097_SET_VERTEX_DATA2F_M;
        switch (off >> 6) {
        case 0: case 1:                         /* DATA2F: attribute off / 8 */
            d = s_vsh.inl[off >> 3];
            d[(off >> 2) & 1] = u2f(param);
            d[2] = 0.0f; d[3] = 1.0f;
            if (off == 4)
                imm_emit_vertex();
            return;
        case 2:                                 /* DATA2S */
            off -= NV097_SET_VERTEX_DATA2S_M - NV097_SET_VERTEX_DATA2F_M;
            d = s_vsh.inl[off >> 2];
            d[0] = (float)(int16_t)(param & 0xFFFF);
            d[1] = (float)(int16_t)(param >> 16);
            d[2] = 0.0f; d[3] = 1.0f;
            if (off == 0)
                imm_emit_vertex();
            return;
        case 3:                                 /* DATA4UB */
            off -= NV097_SET_VERTEX_DATA4UB - NV097_SET_VERTEX_DATA2F_M;
            d = s_vsh.inl[off >> 2];
            d[0] = (float)( param        & 0xFF) / 255.0f;
            d[1] = (float)((param >>  8) & 0xFF) / 255.0f;
            d[2] = (float)((param >> 16) & 0xFF) / 255.0f;
            d[3] = (float)( param >> 24        ) / 255.0f;
            if (off == 0)
                imm_emit_vertex();
            return;
        case 4: case 5:                         /* DATA4S */
            off -= NV097_SET_VERTEX_DATA4S_M_M - NV097_SET_VERTEX_DATA2F_M;
            d = s_vsh.inl[off >> 3];
            d[((off >> 2) & 1) * 2]     = (float)(int16_t)(param & 0xFFFF);
            d[((off >> 2) & 1) * 2 + 1] = (float)(int16_t)(param >> 16);
            if (off == 4)
                imm_emit_vertex();
            return;
        default:                                /* DATA4F, 0x1A00.. */
            off -= NV097_SET_VERTEX_DATA4F_M - NV097_SET_VERTEX_DATA2F_M;
            s_vsh.inl[off >> 4][(off >> 2) & 3] = u2f(param);
            if (off == 12)
                imm_emit_vertex();
            return;
        }
    }
    if (method >= NV097_SET_VERTEX4F) {         /* w completes it */
        s_vsh.inl[0][(method - NV097_SET_VERTEX4F) / 4] = u2f(param);
        if (method == NV097_SET_VERTEX4F + 12)
            imm_emit_vertex();
        return;
    }
    s_vsh.inl[0][(method - NV097_SET_VERTEX3F) / 4] = u2f(param);   /* z; w is 1 */
    s_vsh.inl[0][3] = 1.0f;
    if (method == NV097_SET_VERTEX3F + 8)
        imm_emit_vertex();
}

uint32_t nv2a_pb_exec_imm(uint32_t method, const uint32_t *w, uint32_t n)
{
    uint32_t m, i;

    if (s_imm_fast < 0) {
        const char *e = recomp_env(RENV_PB_IMM);
        s_imm_fast = !(e && e[0] == '0');
    }
    if (!s_exec_inited || !s_imm_fast)
        return 0;
    m = imm_span(method);
    if (m > n)
        m = n;
    if (m)
        merge_flush();                  /* immediate vertices: not draw data that joins */
    for (i = 0; i < m; i++, method += 4)
        imm_word(method, w[i]);
    s_perf.methods += m;
    return m;
}

/* nv2a_pb_state.h: a run of SET_TRANSFORM_CONSTANT words (0x0B80..0x0BFC)
 * from the walker. D3D's SetVertexShaderConstant and every matrix it loads
 * (world-view-projection, bones) send these, 32 words a header, and per
 * word they paid for nv2a_pb_exec_method's way in and vsh_method's chain of
 * ranges ahead of the constant test. Each word does what vsh_method does for
 * it, as xemu's pgraph.c does (NV097_SET_TRANSFORM_CONSTANT: the component
 * is the method's slot % 4, the load slot moves on after the fourth, a slot
 * past the 192 constants is dropped but still counted): the same
 * component and load-slot arithmetic, an incrementing run stopping at the
 * end of the 32-word range (what follows is other methods, left to the
 * per-word path). Whole constants from component 0 are copied four words at
 * a time. Approach as in WNBDEV/xboxrecomp 83357ac (MIT,
 * nv2a_pb_exec_bulk); the code is this file's own. RECOMP_DEBUG=pb_const=0
 * is the A/B. tests/nv2a_pb_walk holds it to the per-word path bit for bit. */
static int s_const_fast = -1;           /* -1 unread; RECOMP_DEBUG=pb_const=0 */

uint32_t nv2a_pb_exec_const(uint32_t method, int noninc, const uint32_t *w, uint32_t n)
{
    uint32_t m, i = 0, comp;

    if (s_const_fast < 0) {
        const char *e = recomp_env(RENV_PB_CONST);
        s_const_fast = !(e && e[0] == '0');
    }
    if (!s_exec_inited || !s_const_fast
            || method - NV097_SET_TRANSFORM_CONSTANT_M >= 0x80u)
        return 0;
    merge_flush();
    m = noninc ? n : (NV097_SET_TRANSFORM_CONSTANT_M + 0x80u - method) / 4u;
    if (m > n)
        m = n;
    comp = ((method - NV097_SET_TRANSFORM_CONSTANT_M) / 4u) & 3u;
    if (!noninc && comp == 0) {
        uint32_t q = m / 4u;
        uint32_t room = s_vsh.cload < NV2A_VSH_CONSTANTS
                      ? NV2A_VSH_CONSTANTS - s_vsh.cload : 0;
        if (q > room)
            q = room;
        /* u2f is a bit copy: the floats are the words. Nothing when the load
         * slot is past c[] (q 0): c[cload] is not even an address then
         * (fuzz_pb: a SET_TRANSFORM_CONSTANT_LOAD of 0x4E4E4E4E). */
        if (q) {
            memcpy(s_vsh.c[s_vsh.cload], w, (size_t)q * 16u);
            s_vsh.cload += q;
        }
        i = 4u * q;
    }
    for (; i < m; i++) {
        if (s_vsh.cload < NV2A_VSH_CONSTANTS)
            s_vsh.c[s_vsh.cload][comp] = u2f(w[i]);
        if (comp == 3)
            s_vsh.cload++;
        if (!noninc)
            comp = (comp + 1u) & 3u;
    }
    s_vsh.const_dwords += m;
    s_perf.methods += m;
    return m;
}


/* ---- The 2D engine: surfaces-2D (NV062) and image blit (NV09F) ----------
 *
 * Beside the 3D class the GPU has a 2D engine that copies rectangles between
 * surfaces. A surfaces-2D object holds the two surfaces (colour format 0x300,
 * the pitches 0x304 -- source low, destination high -- and the offsets
 * 0x308/0x30C into the DMA objects bound at 0x184/0x188); an image-blit
 * object holds the rectangle (source point 0x300, destination point 0x304)
 * and starts the copy when its size, 0x308, arrives. Every one of those
 * methods used to be dropped, so a copy simply never happened: Midtown
 * Madness 3 builds its sun-visibility picture this way each frame, from 8x8
 * pieces of the frame it just drew, and without them its flare never shows.
 *
 * Which subchannel holds which object is read from the object itself
 * (SET_OBJECT's handle, its class in instance memory), not assumed; XDK D3D's
 * binding (blit on 2, surfaces on 3) is only the fallback for a handle that
 * cannot be looked up. A source the GPU drew into lives in the backend's
 * render target, so the backend writes it back first (sync_guest; it waits
 * only when the target was drawn since its last write-back). The copy runs
 * in guest memory, and the textures over the destination are hashed again at
 * their next bind (nv2a_pb_blit_generation). A destination that is itself a
 * target the backend holds on the GPU is written back before the copy and
 * dropped after it, so the next draw or present takes the copied bytes
 * (guest_write; Image_blit DirtyOverlappedDestSurf / BlitRenderBlit, xemu
 * #950). Only SRCCOPY is done; other operations are counted and dropped, as
 * before. */
#define NV_CLASS_PATTERN     0x44
#define NV_CLASS_SURFACES_2D 0x62
#define NV_CLASS_IMAGE_BLIT  0x9F
#define NV09F_SRCCOPY        3u
static uint8_t s_subch_class[8];        /* bound object's class, 0 unknown */
static uint32_t s_subch_handle[8];
static struct {
    uint32_t dma_src, dma_dst, format, pitch, src, dst;    /* surfaces-2D */
    uint32_t op, point_in, point_out;                      /* image blit */
} s_2d = { 0, 0, 0, 0, 0, 0, NV09F_SRCCOPY, 0, 0 };
static uint32_t s_blits, s_blits_refused, s_blit_gen;
static uint32_t s_patt_marks, s_patt_get, s_patt_off;

/* NV044 (pattern) SET_MONOCHROME_COLOR0, 0x0310, latches into PGRAPH
 * PATT_COLOR0, 0x400B10 [verified: xemu pgraph.c NV_CONTEXT_PATTERN,
 * nv2a_regs.h NV_PGRAPH_PATT_COLOR0]. XDK D3D ends each kick with it on
 * subchannel 5 as a marker, ((address * 8 | fence & 0x1F) << 2) | wrap, and
 * reads it back with DMA_GET to judge how far behind the GPU is (D3D's
 * BlockOnTime; BearddOddity 4596a0d4 / aba54ee4, cdetv 81625eaa, MIT: True
 * Crime NYC's menu, Conker and Burnout 3 slept for good without it). So the
 * whole value is latched (bits 2..6 are the fence, which
 * xbox_memory_layout.c pgraph_fence_tick also keeps), and when the address
 * it carries is where the walk is, DMA_GET moves there: every word before
 * it has been executed. A value whose address is elsewhere moves nothing. */
static void pattern_marker(uint32_t param)
{
    extern uint32_t nv2a_pb_scan_param_va(void);
    volatile uint32_t *regs = (volatile uint32_t *)
        ((uint8_t *)xbox_GetMemoryOffset() + 0xFD000000u);
    uint32_t addr = (param >> 5) & 0x03FFFFFCu;
    uint32_t here = nv2a_pb_scan_param_va() & 0x0FFFFFFFu;

    regs[0x400B10u / 4] = param;
    s_patt_marks++;
    if (here && addr <= here && here - addr <= 8u) {
        __atomic_thread_fence(__ATOMIC_RELEASE);
        regs[0x800044u / 4] = addr;                   /* USER DMA_GET */
        s_patt_get++;
        xbox_SpinWake();
    } else if (s_patt_off++ < 4) {
        fprintf(stderr, "  [GPU] pattern marker 0x%08X names 0x%08X, the walk is at"
                " 0x%08X: DMA_GET left\n", param, addr, here);
    }
}

uint32_t nv2a_pb_blit_generation(void) { return s_blit_gen; }

static void blit_refused(const char *why, uint32_t a, uint32_t b)
{
    if (s_blits_refused++ < 4)
        fprintf(stderr, "  [GPU] 2D blit refused: %s (0x%08X 0x%08X)\n", why, a, b);
}

static void blit_2d(uint32_t size)
{
    const uint32_t w = size & 0xFFFFu, h = size >> 16;
    const uint32_t fmt = s_2d.format & 0xFFu;
    /* NV062 colour formats: Y8 1 byte; X1R5G5B5 (2, 3), R5G6B5 (4) and Y16
     * (5) 2; the X8R8G8B8, X1A7R8G8B8, A8R8G8B8 and Y32 forms (6..0xB) 4. */
    const uint32_t bpp = fmt == 1u ? 1u : (fmt >= 2u && fmt <= 5u) ? 2u
                       : (fmt >= 6u && fmt <= 0xBu) ? 4u : 0u;
    const uint32_t sp = s_2d.pitch & 0xFFFFu, dp = s_2d.pitch >> 16;
    const uint32_t sx = s_2d.point_in & 0xFFFFu, sy = s_2d.point_in >> 16;
    const uint32_t dx = s_2d.point_out & 0xFFFFu, dy = s_2d.point_out >> 16;
    const uint32_t ram = 0x08000000u;   /* 128 MB, a devkit's; physical */
    uint32_t sbase, dbase, soff, doff, sres, dres, row;
    uint8_t *mem, *s0, *d0;
    int ok;

    if (s_2d.op != NV09F_SRCCOPY) {
        blit_refused("operation is not SRCCOPY", s_2d.op, size);
        return;
    }
    if (!bpp) {
        blit_refused("colour format", fmt, size);
        return;
    }
    if (!w || !h)
        return;
    if (w > 4096u || h > 4096u || (sx + w) * bpp > sp || (dx + w) * bpp > dp) {
        blit_refused("size or pitch", size, s_2d.pitch);
        return;
    }
    sbase = dma_object_base(s_2d.dma_src, &ok);
    if (!ok)
        sbase = 0;
    dbase = dma_object_base(s_2d.dma_dst, &ok);
    if (!ok)
        dbase = 0;
    soff = sbase + s_2d.src;
    doff = dbase + s_2d.dst;
    if ((uint64_t)soff + (uint64_t)(sy + h) * sp > ram
            || (uint64_t)doff + (uint64_t)(dy + h) * dp > ram) {
        blit_refused("outside RAM", soff, doff);
        return;
    }
    sres = dma_resolve(soff);
    dres = dma_resolve(doff);
    if (surface_write_refused(dres, (uint64_t)(dy + h) * dp, "2D-blit into"))
        return;
    /* A source the GPU drew into: its pixels into guest memory first. */
    if (s_backend == &s_cpu_backend)
        zeta_flush_range(sres, sres + (sy + h) * sp);
    if (s_backend->sync_guest)
        s_backend->sync_guest(soff, sp, sx + w, sy + h);
    /* A destination the backend holds on the GPU: written back first, so
     * the rest of it survives, and taken from guest memory after. */
    if (s_backend->guest_write)
        s_backend->guest_write((dres + dy * dp) & 0x07FFFFFFu, h * dp, 0);
    mem = (uint8_t *)xbox_GetMemoryOffset();
    s0 = mem + sres + (size_t)sy * sp + (size_t)sx * bpp;
    d0 = mem + dres + (size_t)dy * dp + (size_t)dx * bpp;
    /* Rows from the bottom when the destination overlaps lower in memory,
     * so a copy within one surface reads each row before it is written. */
    if (d0 > s0 && d0 < s0 + (size_t)h * sp) {
        for (row = h; row-- > 0; )
            memmove(d0 + (size_t)row * dp, s0 + (size_t)row * sp, (size_t)w * bpp);
    } else {
        for (row = 0; row < h; row++)
            memmove(d0 + (size_t)row * dp, s0 + (size_t)row * sp, (size_t)w * bpp);
    }
    if (s_backend->guest_write)
        s_backend->guest_write((dres + dy * dp) & 0x07FFFFFFu, h * dp, 1);
    s_blit_gen++;
    if (s_blits++ < 4)
        fprintf(stderr, "  [GPU] 2D blit %ux%u fmt 0x%X 0x%08X (%u,%u) -> 0x%08X (%u,%u)\n",
                w, h, fmt, soff, sx, sy, doff, dx, dy);
}

/* The class a subchannel's methods go to: the bound object's, else XDK D3D's
 * binding for the 2D pair. */
static uint32_t subch_class(uint32_t subch)
{
    if (s_subch_class[subch & 7])
        return s_subch_class[subch & 7];
    return subch == 2 ? NV_CLASS_IMAGE_BLIT : subch == 3 ? NV_CLASS_SURFACES_2D
         : subch == 5 ? NV_CLASS_PATTERN : 0;
}

/* A method on subchannels 1-7. 1 when it was acted on. */
static int other_class_method(uint32_t subch, uint32_t method, uint32_t param)
{
    if (method == 0x0000) {                /* SET_OBJECT */
        s_subch_handle[subch & 7] = param;
        s_subch_class[subch & 7] = (uint8_t)object_class(param);
        return 1;
    }
    switch (subch_class(subch)) {
    case NV_CLASS_PATTERN:
        if (method == 0x0310) {            /* SET_MONOCHROME_COLOR0 */
            pattern_marker(param);
            return 1;
        }
        return 0;
    case NV_CLASS_SURFACES_2D:
        switch (method) {
        case 0x0184: s_2d.dma_src = param; return 1;
        case 0x0188: s_2d.dma_dst = param; return 1;
        case 0x0300: s_2d.format = param;  return 1;
        case 0x0304: s_2d.pitch = param;   return 1;
        case 0x0308: s_2d.src = param;     return 1;
        case 0x030C: s_2d.dst = param;     return 1;
        default: return 0;
        }
    case NV_CLASS_IMAGE_BLIT:
        switch (method) {
        case 0x019C: return 1;             /* its surfaces-2D object: one here */
        case 0x02FC: s_2d.op = param;        return 1;
        case 0x0300: s_2d.point_in = param;  return 1;
        case 0x0304: s_2d.point_out = param; return 1;
        case 0x0308: blit_2d(param);         return 1;
        default: return 0;
        }
    default:
        return 0;
    }
}

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param)
{
    if (!s_exec_inited) {
        int a;
        s_exec_inited = 1;
        s_gpu.min_x = s_gpu.min_y = 1e30f;
        s_gpu.max_x = s_gpu.max_y = -1e30f;
        /* An attribute no SET_VERTEX_DATA* ever wrote reads (0, 0, 0, 1),
         * as on the GPU (xemu's inline_value reset), for the program path
         * and for the immediate-mode snapshot alike. */
        for (a = 0; a < NV_VERTEX_ATTRS; a++)
            s_vsh.inl[a][3] = 1.0f;
        s_vsh.fog_carry[3] = 1.0f;          /* oFog carried: (0, 0, 0, 1) */
#if defined(_WIN32) && !defined(XBOXRECOMP_WIN_VULKAN)
        {   /* RECOMP_PB_BACKEND=d3d11: src/d3d/nv2a_pb_d3d11.c */
            extern void nv2a_pb_d3d11_register_from_env(void);
            nv2a_pb_d3d11_register_from_env();
        }
#endif
#ifdef __APPLE__
        {   /* RECOMP_PB_BACKEND=metal: src/d3d/nv2a_pb_metal.m */
            extern void nv2a_pb_metal_register_from_env(void);
            nv2a_pb_metal_register_from_env();
        }
#endif
#if defined(__linux__)
        {   /* RECOMP_EXEC_UCLAMP=<0..1024>: this (the executor's) thread asks
             * the scheduler for at least that share of a core's capacity, so
             * schedutil keeps the clock up for it between frames without a
             * spin (sched_setattr SCHED_FLAG_UTIL_CLAMP_MIN; CONFIG_UCLAMP_TASK,
             * unprivileged on SteamOS's kernel). */
            const char *u = recomp_env(RENV_EXEC_UCLAMP);
            if (u && *u) {
                struct { uint32_t size, policy; uint64_t flags; int32_t nice;
                         uint32_t prio; uint64_t runtime, deadline, period;
                         uint32_t util_min, util_max; } a;
                long r;
                memset(&a, 0, sizeof a);
                a.size = sizeof a;
                a.flags = 0x20 | 0x08 | 0x10;   /* UTIL_CLAMP_MIN, KEEP_POLICY, KEEP_PARAMS */
                a.util_min = (uint32_t)atoi(u) > 1024u ? 1024u : (uint32_t)atoi(u);
                a.util_max = 1024;
                r = syscall(314 /* SYS_sched_setattr, x86-64 */, 0, &a, 0);
                fprintf(stderr, "  [GPU] executor thread uclamp min %u: %s\n", a.util_min,
                        r == 0 ? "set" : strerror(errno));
            }
        }
#endif
#ifdef XBOXRECOMP_HAVE_VULKAN
        {   /* RECOMP_PB_BACKEND=vulkan: src/d3d/nv2a_pb_vulkan.c */
            extern void nv2a_pb_vulkan_register_from_env(void);
            nv2a_pb_vulkan_register_from_env();
        }
        {   /* RECOMP_PB_BACKEND=native: the native renderer, src/nvr */
            extern void nvr_register_from_env(void);
            nvr_register_from_env();
        }
#endif
        {
            const char *b = recomp_env(RENV_PB_BACKEND);
            if (b && !strcmp(b, "null")) {
                const char *us = recomp_env(RENV_PB_NULL_DRAW_US);
                s_null_draw_us = us ? atoi(us) : 0;
                if (s_null_draw_us > 0)
                    s_null_backend.on_draw = null_on_draw;
                nv2a_pb_set_backend(&s_null_backend);
                fprintf(stderr, "  [GPU] RECOMP_PB_BACKEND=null: walker only, nothing drawn\n");
            }
        }
        /* render.scale is a GPU-backend feature: the CPU rasteriser draws
         * into guest memory at the guest pitch, so it stays 1x. Said once,
         * so a shared enhance.toml is not a silent no-op here. */
        if (nv2a_host_render_scale() > 1
                && (s_backend == &s_cpu_backend || s_backend == &s_null_backend))
            fprintf(stderr, "[ENHANCE] render.scale=%u ignored: the CPU rasteriser"
                    " draws into guest memory at the guest size\n",
                    nv2a_host_render_scale());
    }
    s_perf.methods++;
    if (s_merge.held && !merge_passes(subch, method, param))
        merge_flush();
    if (s_gpu.prim && !s_begin_touched && !begin_keeps(subch, method))
        s_begin_touched = 1;
    if (subch == 0) {
        if (method == NV097_ARRAY_ELEMENT16) {
            array_element16(param);
            return;
        }
        if (method == NV097_INLINE_ARRAY) {
            inline_array(param);
            return;
        }
    }
    /* Bring-up: the first parameters each surface method carries. A wrong
     * pitch or clip is indistinguishable from a method never arriving unless
     * the values are visible. Read once: this runs for every method. */
    static int verbose = -1;
    if (verbose < 0)
        verbose = recomp_env(RENV_PB_EXEC_VERBOSE) != NULL;
    if (verbose) {
        static int shown[8];
        int slot = -1;
        switch (method) {
        case NV097_SET_SURFACE_CLIP_HORIZONTAL: slot = 0; break;
        case NV097_SET_SURFACE_CLIP_VERTICAL:   slot = 1; break;
        case NV097_SET_SURFACE_FORMAT:          slot = 2; break;
        case NV097_SET_SURFACE_PITCH:           slot = 3; break;
        case NV097_SET_SURFACE_COLOR_OFFSET:    slot = 4; break;
        case NV097_SET_COLOR_CLEAR_VALUE:       slot = 5; break;
        case NV097_CLEAR_SURFACE:               slot = 6; break;
        default: break;
        }
        if (slot >= 0 && shown[slot]++ < 4)
            fprintf(stderr, "  [GPU] subch %u method 0x%04X param 0x%08X\n",
                    subch, method, param);
    }

    /* RECOMP_SURF_TRACE=<flip>, or =0x<colour offset> to start when that
     * surface is first selected: from then on, the surface and clear
     * methods as they arrive (up to 600), to see which clip, pitch and clear
     * rect go with which render target. */
    if (subch == 0 && ((method >= 0x0200 && method <= 0x0214)
                       || (method >= 0x1D94 && method <= 0x1D9C))) {
        static long from = -2;
        static int lines;
        if (from == -2) {
            const char *e = recomp_env(RENV_SURF_TRACE);
            from = e ? strtol(e, NULL, 0) : -1;
        }
        if (from >= 0 && method == 0x0210 && param == (uint32_t)from)
            from = 0;                    /* =0x...: from that colour offset on */
        if (from >= 0 && from < 0x10000 && s_gpu.flips >= (uint32_t)from
                && lines < 600) {
            lines++;
            fprintf(stderr, "  [SURFTRACE] flip %u method 0x%04X param 0x%08X\n",
                    s_gpu.flips, method, param);
        }
    }
    if (subch != 0 && other_class_method(subch, method, param))
        return;
    if (subch != 0) {                      /* 3D class lives on subchannel 0 */
        s_unhandled_subch[subch & 7]++;
        if (s_unhandled_subch[subch & 7] <= 24 && recomp_env(RENV_PB_UNHANDLED_ALL))
            fprintf(stderr, "  [GPU] subch %u method 0x%04X param 0x%08X (flip %u)\n",
                    subch, method, param, s_gpu.flips);
        note_unhandled(method, param);
        return;
    }
    if (vsh_method(method, param))
        return;
    switch (method) {
    case NV097_SET_SURFACE_CLIP_HORIZONTAL:
        s_clip_raw_h = param;
        surface_clip_apply();
        break;
    case NV097_SET_SURFACE_CLIP_VERTICAL:
        s_clip_raw_v = param;
        surface_clip_apply();
        break;
    case NV097_SET_SURFACE_FORMAT:
        s_gpu.format = param;
        surface_clip_apply();              /* the AA mode scales the clip */
        break;
    case NV097_SET_SURFACE_PITCH:
        s_gpu.pitch = param & 0xFFFF;      /* colour pitch; zeta is the top half */
        s_zeta_pitch = param >> 16;
        s_gpu.zeta_pitch = param >> 16;
        break;
    case NV097_SET_SURFACE_COLOR_OFFSET:
        s_gpu.color_offset = param;
        break;
    case NV097_SET_COLOR_CLEAR_VALUE:
        s_gpu.clear_color = param;
        break;
    case 0x02B4:                           /* SET_WINDOW_CLIP_TYPE */
        s_gpu.win_clip_type = param;
        break;
    case 0x02C0: case 0x02C4: case 0x02C8: case 0x02CC:   /* SET_WINDOW_CLIP_HORIZONTAL[n] */
    case 0x02D0: case 0x02D4: case 0x02D8: case 0x02DC: {
        uint32_t n;                        /* through to window 7, as xemu */
        for (n = (method - 0x02C0u) / 4u; n < 8u; n++)
            s_gpu.win_clip_h[n] = param;
        s_gpu.win_clip_set = 1;
        break;
    }
    case 0x02E0: case 0x02E4: case 0x02E8: case 0x02EC:   /* SET_WINDOW_CLIP_VERTICAL[n] */
    case 0x02F0: case 0x02F4: case 0x02F8: case 0x02FC: {
        uint32_t n;
        for (n = (method - 0x02E0u) / 4u; n < 8u; n++)
            s_gpu.win_clip_v[n] = param;
        s_gpu.win_clip_set = 1;
        break;
    }
    case NV097_SET_CLEAR_RECT_HORIZONTAL:
        s_gpu.clear_rect_h = param;
        s_gpu.clear_rect_set = 1;
        break;
    case NV097_SET_CLEAR_RECT_VERTICAL:
        s_gpu.clear_rect_v = param;
        s_gpu.clear_rect_set = 1;
        break;
    case NV097_SET_BLEND_ENABLE:
        s_gpu.blend_enable = param;
        break;
    case NV097_SET_BLEND_FUNC_SFACTOR:
        s_gpu.blend_sfactor = param;
        break;
    case NV097_SET_BLEND_FUNC_DFACTOR:
        s_gpu.blend_dfactor = param;
        break;
    case NV097_SET_BLEND_COLOR:
        s_gpu.blend_color = param;
        s_gpu.blend_color_writes++;
        break;
    case NV097_SET_BLEND_EQUATION:
        s_gpu.blend_equation = param;
        break;
    case NV097_SET_LOGIC_OP_ENABLE:
        s_gpu.logic_op_enable = param ? 1u : 0u;
        break;
    case NV097_SET_LOGIC_OP:
        s_gpu.logic_op = param & 0xFu;      /* xemu pgraph.c: parameter & 0xF */
        break;
    case NV097_SET_COLOR_MASK:
        /* One enable bit per channel (xemu pgraph.c): B bit 0, G bit 8,
         * R bit 16, A bit 24. A title can draw a stencil-only quad round the
         * player with all four off; written anyway it is a white square. */
        s_gpu.color_keep = ((param & (1u << 24)) ? 0 : 0xFF000000u)
                         | ((param & (1u << 16)) ? 0 : 0x00FF0000u)
                         | ((param & (1u <<  8)) ? 0 : 0x0000FF00u)
                         | ((param & (1u <<  0)) ? 0 : 0x000000FFu);
        break;
    case NV097_CLEAR_SURFACE:
        if (param & 0xF0)
            present_note(1);
        if (s_backend->on_zclear)
            s_backend->on_zclear(param);
        if (s_backend->on_clear)
            s_backend->on_clear(param);
        break;

    case NV097_SET_BEGIN_END:
        if (param && begin_continues()) {
            if (s_begin_continued++ < 2)
                fprintf(stderr, "  [GPU] BEGIN 0x%X inside an open BEGIN 0x%X: ignored,"
                        " the batch goes on (as the hardware)\n", param, s_gpu.prim);
            break;
        }
        s_begin_touched = 0;
        if (param) {
            s_gpu.prim = param;
            /* A held batch of this primitive: the new one's indices join
             * it (merge_passes let only that through). */
            s_gpu.idx_count = s_merge.held ? s_merge.count : 0;
            s_idx_cut = 0;
            s_gpu.inline_count = 0;
            s_gpu.imm_count = 0;
        } else {
            /* Three ways a batch can have arrived, and only one is in use at
             * a time: vertices completed by SET_VERTEX4F, a payload written
             * with INLINE_ARRAY, or indices into the title's own arrays. */
            if (s_gpu.imm_count)
                draw_immediate();
            else if (s_gpu.inline_count)
                draw_inline_array();
            else
                merge_end();
            if (s_idx_cut)
                s_idx_overflow++;
            s_idx_cut = 0;
            s_gpu.prim = 0;
            s_gpu.inline_count = 0;
            s_gpu.imm_count = 0;
        }
        break;

    case NV097_INLINE_ARRAY:
        inline_array(param);
        break;

    case NV097_DRAW_ARRAYS: {
        /* The method this title actually draws with, and the reason the
         * executor reported zero draws while geometry was being submitted the
         * whole time: BEGIN_END arrived, END arrived, and in between came a
         * run description rather than the index list the draw path wanted, so
         * every batch ended with idx_count == 0 and was dropped in silence.
         *
         * Expanded into indices because that is what the rasteriser consumes,
         * and an implicit run is just the indices start..start+count-1. */
        uint32_t start = param & 0x00FFFFFFu;
        uint32_t count = ((param >> 24) & 0xFFu) + 1u;
        uint32_t i;

        if (!s_gpu.prim)
            break;
        /* The hardware faults on a start past 0xFFFF, so no title sends one:
         * a count here is a decode bug, not a title to support. */
        if (start + count - 1u > 0xFFFFu)
            s_idx_over_ffff++;
        for (i = 0; i < count && s_gpu.idx_count < NV_MAX_INDICES; i++)
            s_gpu.idx[s_gpu.idx_count++] = (uint16_t)(start + i);
        if (i < count)
            note_idx_overflow();
        break;
    }

    case NV097_ARRAY_ELEMENT16:
        array_element16(param);
        break;
    case NV097_ARRAY_ELEMENT32:
        /* One index per word: the XDK sends the last index of an odd-count
         * DrawIndexedVertices this way, and without it the batch loses its
         * last primitive. The word may carry a wider index; idx is 16-bit
         * (the vertex range DRAW_ARRAYS faults past), so one past 0xFFFF is
         * truncated and counted rather than silently aliased. */
        if (s_gpu.prim && s_gpu.idx_count < NV_MAX_INDICES) {
            if (param > 0xFFFFu)
                s_idx_over_ffff++;
            s_gpu.idx[s_gpu.idx_count++] = (uint16_t)param;
        } else if (s_gpu.prim) {
            note_idx_overflow();
        }
        break;
    case NV097_SET_TEXTURE_OFFSET:
        /* A texture offset is a DMA-object offset, exactly like a surface or a
         * vertex array offset -- physical, and reachable only through the
         * contiguous window when it names contiguous memory. */
        s_gpu.tex.offset = dma_resolve(param);
        record_tex_reg(method, param);
        break;

    case NV097_SET_CONTEXT_DMA_REPORT:
        return;                            /* covers physical memory from 0 */
    case NV097_CLEAR_REPORT_VALUE:
        s_zpass_count = 0;
        if (s_backend->on_zpass_clear)
            s_backend->on_zpass_clear();
        return;
    case NV097_SET_ZPASS_PIXEL_COUNT_ENABLE:
        s_zpass_enable = param != 0;
        if (s_backend->on_zpass)
            s_backend->on_zpass(s_zpass_enable);
        return;
    case NV097_GET_REPORT:
        get_report(param);
        return;

    case NV097_SET_CONTEXT_DMA_SEMAPHORE: {
        int ok;
        uint32_t base = dma_object_base(param, &ok);
        s_gpu.sema_dma = param;
        s_sema_dma_base = ok ? base : 0;
        {
            static unsigned said;
            if (said++ < 4)
                fprintf(stderr, "  [GPU] semaphore DMA 0x%08X: base 0x%08X (%s)\n",
                        param, s_sema_dma_base,
                        ok ? "from its RAMHT entry" : "no RAMHT entry; 0");
        }
        return;
    }

    case NV097_SET_SEMAPHORE_OFFSET:
        s_gpu.sema_offset = param;
        s_gpu.sema_offset_set = 1;
        return;

    case NV097_BACK_END_WRITE_SEMAPHORE_RELEASE: {
        /* The semaphore offset is a DMA-object offset like every other one
         * here, so it goes through the same resolution, after the context's
         * own base (dma_object_base, read at SET_CONTEXT_DMA_SEMAPHORE; 0
         * when its RAMHT entry is not found). The first release is logged. */
        uint32_t va = dma_resolve(s_sema_dma_base + s_gpu.sema_offset);
        uint8_t *mem = (uint8_t *)xbox_GetMemoryOffset();

        if (!s_gpu.sema_offset_set) {
            /* No offset yet: nowhere honest to write. */
            note_unhandled(method, param);
            return;
        }
        if (!guest_span_ok(va, 4)) {
            static int said_unmapped;
            if (!said_unmapped++)
                fprintf(stderr, "  [GPU] REFUSING semaphore release to 0x%08X"
                        " (offset 0x%08X): not guest memory\n", va, s_gpu.sema_offset);
            return;
        }
        if (surface_hits_image(va, 4)) {
            static int said;
            if (!said++)
                fprintf(stderr, "  [GPU] REFUSING semaphore release to 0x%08X"
                        " (offset 0x%08X): inside the loaded image\n",
                        va, s_gpu.sema_offset);
            return;
        }
        /* Opt-in, RECOMP_GPU_CPU_READS=release (nv2a_cpu_reads_release): a
         * small target drawn since its last write-back goes to guest
         * memory before the guest is told the GPU is done: TOCA Race Driver
         * 3 (and 2, Pro Race Driver) draws each car's number into one and
         * reads it with the CPU once this semaphore says so (xbased 1.2.27,
         * emuforge/xbemu 2bfe3b8f; DR-133's open item). Small: up to 256 x
         * 256 [guess: xbemu says "small", and a whole frame per release
         * would cost a GPU wait each]; sync_guest waits only when the
         * target is dirty. It was always on in e5fddfbd, and D3D releases
         * the semaphore at every fence, read or not: Maximum Chase, whose
         * small targets only the GPU reads, waited for the GPU 2.45 times a
         * frame, 3 to 4 ms on the Steam Deck. Whether the title will read
         * the bytes can't be told from the pushbuffer, so the title's port
         * says so; the log names the option once. */
        if (s_backend->sync_guest && s_gpu.color_offset && s_gpu.pitch) {
            uint32_t w = s_gpu.clip_x + s_gpu.clip_w, h = s_gpu.clip_y + s_gpu.clip_h;
            if (w && h && w * h <= 256u * 256u) {
                static int said_small;
                if (nv2a_cpu_reads_release())
                    s_backend->sync_guest(s_gpu.color_offset, s_gpu.pitch, w, h);
                else if (!said_small) {
                    said_small = 1;
                    fprintf(stderr, "  [GPU] a semaphore release after a %ux%u target: not"
                            " written back for the CPU (RECOMP_GPU_CPU_READS=release does,"
                            " for a title that reads it)\n", w, h);
                }
            }
        }
        *(volatile uint32_t *)(mem + va) = param;
        s_sema_last_va = va;
        s_sema_last_value = param;
        xbox_SpinWake();   /* a fence wait may be sleeping on this word */
        if (s_sema_releases++ == 0 || recomp_env(RENV_PB_SEMA_TRACE)) {
            static unsigned shown;
            if (shown++ < 16) {
                fprintf(stderr, "  [GPU] semaphore release 0x%08X -> 0x%08X"
                        " (dma 0x%08X offset 0x%08X)\n", param, va,
                        s_gpu.sema_dma, s_gpu.sema_offset);
                fflush(stderr);
            }
        }
        return;
    }

    case NV097_SET_FLIP_READ:
        s_gpu.flip_read = param;
        return;

    case NV097_SET_FLIP_WRITE:
        s_gpu.flip_write = param;
        return;

    case NV097_SET_FLIP_MODULO:
        s_gpu.flip_modulo = param;
        return;

    case NV097_FLIP_INCREMENT_WRITE:
        s_gpu.flip_write = s_gpu.flip_modulo
                         ? (s_gpu.flip_write + 1) % s_gpu.flip_modulo
                         : s_gpu.flip_write + 1;
        s_gpu.flips++;
        return;

    case NV097_NO_OPERATION: {
        extern int xbox_Nv2aSoftwareMethodAbi(void);
        extern void xbox_Nv2aSoftwareMethodData(uint32_t, uint32_t, uint32_t);
        if (xbox_Nv2aSoftwareMethodAbi() == 4134) {
            /* XDK 4134: 1 swaps at once, 2 at the next vblank; the pacing
             * reads 5849's encoding (the interval above the method, 8 for
             * immediate). The dispatcher runs both: on this D3D the swap
             * itself is the interrupt's work (kernel_bridge.c). */
            if (param == 1u)
                flip_pacing_swap((8u << 5) | 1u);
            else if (param == 2u)
                flip_pacing_swap((1u << 5) | 1u);
        } else {
            flip_pacing_swap(param);
        }
        /* the rest: the title's dispatcher */
        xbox_Nv2aSoftwareMethodData(param, s_vsh.zclear, s_gpu.clear_color);
        note_unhandled(method, param);   /* still listed in the survey */
        return;
    }

    case NV097_FLIP_STALL: {
        /* RECOMP_PRESENT_EARLY (BO-74): hand the finished frame to the host at the
         * stall, then hold for the vblank; otherwise present after it. */
        int early = flip_present_early();
        uint64_t slow_t0 = nv2a_pb_slow_begin();     /* RECOMP_TRACE=pb_slow */
        if (early)
            flip_present(1);
        else if (s_backend->on_flip_ready && flip_commit_early()) {
            uint64_t tl0 = xbox_TlNow();
            s_backend->on_flip_ready();
            if (tl0)
                xbox_TlSpan("on_flip_ready", tl0, xbox_HostNowNs(), s_gpu.flips);
        }
        nv2a_pb_slow_end("FLIP_STALL before the hold (the frame's early submit)", slow_t0);
        /* The stall ends when the buffer being read is the one just finished.
         * There is no scanout here to wait for, so that is now -- or, with
         * RECOMP_FLIP_PACING=vblank, the vblank the swap asked for. */
        /* RECOMP_TRACE=timeline: the guest's frame, from the walk that
         * first read the last FLIP_STALL to the one that read this (the PUT
         * write itself is a store nothing traps), on a row of its own: the
         * guest thread's own spans would not nest in it. */
        uint64_t tl_h0 = xbox_TlNow();
        if (tl_h0) {
            static uint64_t prev;
            static int track = -1;
            uint64_t seen = s_tl_walk0 ? s_tl_walk0 : tl_h0;
            if (track < 0)
                track = xbox_TlTrack("guest frames (walk that read the flip)");
            if (prev)
                xbox_TlTrackSpan(track, "frame", prev, seen, s_gpu.flips);
            prev = seen;
        }
        if (s_cpu_on > 0) {
            uint64_t h0 = xbox_ThreadCpuNs();
            flip_pacing_stall();
            s_cpu.hold += xbox_ThreadCpuNs() - h0;
        } else {
            flip_pacing_stall();
        }
        if (tl_h0)
            xbox_TlSpan("hold", tl_h0, xbox_HostNowNs(), s_gpu.flips);
        slow_t0 = nv2a_pb_slow_begin();
        if (xbox_LatOn())
            xbox_LatRow('V', s_gpu.flips, 0, NULL);
        s_gpu.flip_read = s_gpu.flip_write;
        /* And this is a completed swap, which is what a title's own swap
         * counter counts -- see xbox_Nv2aFrameCounterFlip. */
        xbox_Nv2aFrameCounterFlip();
        g_xbox_flip_count++;            /* the hang watchdog's sign of life */
        /* RECOMP_TRACE=pacing: the flip's time, here where every backend
         * passes, with the draws since the last (CPU and GPU paths). */
        {
            static uint32_t prev;
            uint32_t b = s_gpu.batches_textured + s_gpu.batches_no_uv
                       + s_gpu.batches_no_tex + s_gpu_backend_batches;
            xbox_PacingFlip(s_gpu.flips, b - prev);
            pace_report(s_gpu.flips);
            /* The scan is open at a flip: count it up to now. Present is
             * the previous flip's (this one's runs below). */
            xbox_FrametimeFlip(s_gpu.flips, s_last_iv, s_last_late, s_hold_all,
                               s_perf.scan_all + (rt_now() - s_perf.scan_t0),
                               s_perf.draw_all, s_perf.flip_all);
            nv2a_split_flip(s_gpu.flips); /* RECOMP_TRACE=pb_split (BO-282.12) */
            if (nv2a_pbw > 0)
                nv2a_pbw_flip(s_gpu.flips); /* RECOMP_TRACE=pb_writers */
            xbox_PictureStepsFlip();      /* BO-282.6/.7: the next picture's steps */
            if (flip_pacing_on())
                xbox_PacingFlipCadence(s_last_iv, s_last_late, s_hold_all,
                                       s_perf.scan_all + (rt_now() - s_perf.scan_t0));
            prev = b;
        }
        if (!early)
            flip_present(0);
        /* The window title's FPS and draws: one call per flip, with the
         * draws of the frame just finished. */
        {
            static uint32_t last_draws;
            xbox_FramebufferWindowFrameStats(s_gpu.draws - last_draws);
            last_draws = s_gpu.draws;
        }
        dump_at_flip(s_gpu.flips);
        if (s_flip_hook)
            s_flip_hook(s_gpu.flips);
        capture_service();      /* a frame asked for by nv2a_pb_capture_frame */
        /* RECOMP_FB_DUMP_FLIPS=<n>: with RECOMP_FB_DUMP, the finished frame
         * at every nth flip that drew something (up to 200), so a run leaves
         * whole frames behind rather than only the mid-frame 3D dumps. */
        {
            static int every = -1;
            static unsigned dumped;
            static uint32_t prev_tris;
            uint32_t drew = s_gpu.tris_drawn + s_gpu_backend_batches;
            if (every < 0) {
                const char *e = recomp_env(RENV_FB_DUMP_FLIPS);
                every = e ? atoi(e) : 0;
            }
            if (every > 0 && s_gpu.flips % (uint32_t)every == 0
                    && drew != prev_tris && dumped < 200) {
                dumped++;
                fprintf(stderr, "  [GPU] flip %u: frame dump\n", s_gpu.flips);
                dump_present_bmp();
            }
            if (every > 0 && s_gpu.flips % (uint32_t)every == 0)
                prev_tris = drew;
        }
        /* RECOMP_TRACE=flipmark: the flip number and time only, the head of
         * the flip log's line. The scene drivers (Burnout 3's
         * tools/headless) count frames by it to wait and to anchor golden
         * frames; RECOMP_FLIP_LOG says much more and starts the kick watcher
         * thread, which a frame-time or power measurement must not carry. */
        {
            static int mark = -1;
            if (mark < 0)
                mark = recomp_env(RENV_FLIP_MARK) != NULL
                       && recomp_env(RENV_FLIP_LOG) == NULL;
            if (mark)
                fprintf(stderr, "[GPU] flip %u %lu ms\n", s_gpu.flips,
                        xbox_log_ms());
        }
        /* RECOMP_FLIP_LOG=1: every flip, with the batches drawn since the last. */
        {
            static int on = -1;
            static uint32_t prev_b, prev_t;
            static uint64_t prev_px, prev_zr, prev_clip;
            static uint32_t prev_tris, prev_drop;
            if (on < 0)
                on = recomp_env(RENV_FLIP_LOG) != NULL;
            if (on) {
                uint32_t b = s_gpu.batches_textured + s_gpu.batches_no_uv
                           + s_gpu.batches_no_tex;
                uint32_t done = s_present.offset ? s_present.offset
                              : s_gpu.drawn_offset ? s_gpu.drawn_offset
                                                   : s_gpu.color_offset;
                fprintf(stderr, "[GPU] flip %u %lu ms fence 0x%08X batches %u"
                        " tex %u presents 0x%08X %ux%u raster %.3f ms (xf %.3f setup"
                        " %.3f texdec %.3f px %.3f) yuv %u wr %llu zrej %llu"
                        " tris %u drop %u clip %llu\n",
                        s_gpu.flips,
                        xbox_log_ms(), s_sema_last_value, b - prev_b,
                        s_gpu.batches_textured - prev_t, done,
                        s_present.w, s_present.h,
                        s_rt.total / 1e6, s_rt.xform / 1e6, s_rt.setup / 1e6,
                        s_rt.tex / 1e6,
                        (double)(int64_t)(s_rt.total - s_rt.xform - s_rt.setup
                                          - s_rt.tex) / 1e6,
                        s_rt.yuv_batches,
                        (unsigned long long)(s_gpu.pixels - prev_px),
                        (unsigned long long)(s_vsh.z_rejected - prev_zr),
                        s_vsh.tris - prev_tris, s_vsh.tris_clipped - prev_drop,
                        (unsigned long long)(s_clip_tris - prev_clip));
                prev_tris = s_vsh.tris; prev_drop = s_vsh.tris_clipped;
                prev_clip = s_clip_tris;
                prev_b = b; prev_t = s_gpu.batches_textured;
                prev_px = s_gpu.pixels; prev_zr = s_vsh.z_rejected;
                memset(&s_rt, 0, sizeof s_rt);
                {
                    uint64_t now = rt_now(), kwait = 0;
                    uint64_t scan = s_perf.scan + (now - s_perf.scan_t0);
                    uint32_t kicks = xbox_Nv2aKickStats(&kwait);
                    extern uint32_t nv2a_pb_scan_stops(void);
                    static uint32_t prev_stops;
                    uint32_t stops = nv2a_pb_scan_stops();
                    /* decode is walk minus draw minus present; kicks are the
                     * title's KickOff flushes acknowledged since the last
                     * flip, kickwait how long it spun on them in all, and
                     * stops the walks that stopped short of PUT since then
                     * (the lifetime total is in the [PB] report). */
                    fprintf(stderr, "[PB-PERF] flip %u wall %.2f ms walk %.2f ms"
                            " (draw %.2f, decode %.2f) methods %u batches %u"
                            " present %.2f kicks %u kickwait %.2f stops %u\n",
                            s_gpu.flips,
                            s_perf.flip_t0 ? (now - s_perf.flip_t0) / 1e6 : 0.0,
                            scan / 1e6, s_perf.draw / 1e6,
                            (double)(int64_t)(scan - s_perf.draw - s_perf.flip) / 1e6,
                            s_perf.methods, s_perf.batches,
                            s_perf.flip / 1e6, kicks, kwait / 1e6,
                            stops - prev_stops);
                    prev_stops = stops;
                    s_perf.scan = s_perf.draw = s_perf.flip = 0;
                    s_perf.methods = s_perf.batches = 0;
                    s_perf.scan_t0 = s_perf.flip_t0 = now;
                }
            }
        }
        /* The first few always, so a log says whether flips happen at all
         * and which surface each one put on screen; more with VERBOSE. */
        {
            static unsigned n;
            unsigned limit = recomp_env(RENV_PB_EXEC_VERBOSE) ? 8u : 4u;
            if (n++ < limit) {
                uint32_t done = s_present.offset ? s_present.offset
                              : s_gpu.drawn_offset ? s_gpu.drawn_offset
                                                   : s_gpu.color_offset;
                fprintf(stderr, "  [GPU] flip %u: read=%u write=%u presents"
                        " 0x%08X (-> 0x%08X)\n", s_gpu.flips, s_gpu.flip_read,
                        s_gpu.flip_write, done, done ? dma_resolve(done) : 0u);
                fflush(stderr);
            }
        }
        nv2a_pb_slow_end("FLIP_STALL after the hold (counters, traces, the present)", slow_t0);
        /* The in-game overlay's pause (kernel_pause.h): the GPU stalls here,
         * after the frame is presented, and the title's fence and pushbuffer
         * waits hold it a frame or two behind. The overlay's graph colours
         * each interval against the one this flip asked for. */
        xbox_HostFlipInterval(s_last_iv);
        xbox_HostPauseHold();
        return;
    }

    case NV097_SET_TEXTURE_FORMAT:
        s_gpu.tex.color = (param >> 8) & 0xFF;
        /* A swizzled texture carries its own dimensions here, as log2 in
         * BASE_SIZE_U/V (nv2a_regs.h: 0x00F00000 / 0x0F000000). It has to:
         * SET_TEXTURE_IMAGE_RECT describes a linear image, and a title that
         * only uses swizzled textures never sends one -- this title sends it
         * once and sets a format 3,176 times. Without this the width and
         * height stayed zero and nothing was ever sampled. */
        if (nv2a_tex_size_from_format((param >> 8) & 0xFF)) {
            s_gpu.tex.width  = 1u << ((param >> 20) & 0xF);
            s_gpu.tex.height = 1u << ((param >> 24) & 0xF);
        }
        record_tex_reg(method, param);
        break;

    case NV097_SET_TEXTURE_ADDRESS:
        /* Four bits per axis. 1 is wrap, 3 is clamp-to-edge; the rest (mirror,
         * border) fall back to clamp, which is wrong at an edge rather than
         * wrong everywhere. */
        s_gpu.tex.addr_u =  param        & 0xF;
        s_gpu.tex.addr_v = (param >>  8) & 0xF;
        if (nv2a_cylwrap_mask(param)) {
            /* Cylinder wrap: the cpu path does it (cylwrap_tri), Vulkan and
             * the native renderer through tri_rewrite_draw (the program run
             * on the CPU for such batches). Logged once, to learn which
             * titles use it. */
            static int said;
            if (!said) {
                said = 1;
                fprintf(stderr, "  [GPU] SET_TEXTURE_ADDRESS 0x%08X: cylinder wrap\n", param);
            }
        }
        record_tex_reg(method, param);
        break;

    case NV097_SET_TEXTURE_CONTROL1:
        /* Pitch lives in the top half. Only meaningful for a linear format; a
         * swizzled texture has no pitch because it has no rows. */
        s_gpu.tex.pitch = param >> 16;
        record_tex_reg(method, param);
        break;

    case NV097_SET_TEXTURE_IMAGE_RECT:
        s_gpu.tex.width  = param >> 16;
        s_gpu.tex.height = param & 0xFFFF;
        record_tex_reg(method, param);
        break;

    default:
        if (method >= NV_TEX_FIRST && method <= NV_TEX_LAST)
            record_tex_reg(method, param);
        if (method >= NV097_SET_VERTEX_DATA_ARRAY_OFFSET
                && method < NV097_SET_VERTEX_DATA_ARRAY_OFFSET + NV_VERTEX_ATTRS * 4) {
            /* Resolved here, once, so every consumer -- the rasteriser's
             * attribute reads and the diagnostics alike -- sees the same
             * address. A vertex array offset is a DMA-object offset exactly
             * like a surface offset: physical, and addressable only through
             * the window when it names contiguous memory. */
            s_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_OFFSET) / 4].offset =
                dma_resolve(param);
        } else if (method >= NV097_SET_VERTEX_DATA_ARRAY_FORMAT
                && method < NV097_SET_VERTEX_DATA_ARRAY_FORMAT + NV_VERTEX_ATTRS * 4) {
            VertexAttr *a = &s_gpu.attr[(method - NV097_SET_VERTEX_DATA_ARRAY_FORMAT) / 4];
            a->type   =  param        & 0x0F;
            a->size   = (param >> 4)  & 0x0F;
            a->stride = (param >> 8)  & 0xFF;
        } else if (vsh_inline_attr(method, param), !imm_vertex_method(method, param)) {
            note_unhandled(method, param);
        }
        break;
    }
}

/* Find where the title actually wrote its quad.
 *
 * The GPU is pointed at a buffer that stays zero, which says the data went
 * somewhere else -- and the only way to find somewhere else is to look for the
 * data. A screen-space quad for a 640x480 target contains 640.0f and 480.0f as
 * floats, which is a distinctive enough pair to search guest RAM for. Whatever
 * address that turns up is where the title's writes are landing, and the
 * difference from the programmed offset is the bug. */
static void find_quad_vertices(void)
{
    const uint32_t W = 0x44200000u;   /* 640.0f */
    const uint32_t H = 0x43F00000u;   /* 480.0f */
    const uint32_t *ram = (const uint32_t *)xbox_GetMemoryOffset();
    uint32_t i, hits = 0;

    fprintf(stderr, "[GPU] searching guest RAM for 640.0f/480.0f pairs...\n");
    for (i = 0x1000 / 4; i < (0x04000000u / 4) - 8 && hits < 12; i++) {
        if (ram[i] != W && ram[i] != H)
            continue;
        /* Both values within a few words of each other: a lone 640.0f is
         * common, the pair much less so. */
        {
            int has_w = 0, has_h = 0;
            uint32_t k;
            for (k = 0; k < 8; k++) {
                if (ram[i + k] == W) has_w = 1;
                if (ram[i + k] == H) has_h = 1;
            }
            if (!has_w || !has_h)
                continue;
        }
        hits++;
        fprintf(stderr, "  [GPU]   0x%08X:", i * 4);
        {
            uint32_t k;
            for (k = 0; k < 8; k++)
                fprintf(stderr, " %08X", ram[i + k]);
        }
        fprintf(stderr, "\n");
        i += 8;
    }
    if (!hits)
        fprintf(stderr, "  [GPU]   none found -- the quad is not in RAM in"
                        " that form\n");
    fflush(stderr);
}

/* Locate NaN-filled transform matrices in guest RAM.
 *
 * A matrix arriving as NaN says the maths went wrong somewhere upstream, and
 * the only way to find where is to find the matrix and watch who writes it.
 * Three consecutive real-indefinite values is a distinctive enough signature:
 * ordinary data does not contain runs of 0xFFC00000. */
static void find_nan_matrices(void)
{
    const uint32_t NAN_NEG = 0xFFC00000u;
    const uint32_t *ram = (const uint32_t *)xbox_GetMemoryOffset();
    uint32_t i, hits = 0;

    fprintf(stderr, "[GPU] searching guest RAM for NaN matrices...\n");
    for (i = 0x1000 / 4; i < (0x04000000u / 4) - 20 && hits < 10; i++) {
        if (ram[i] != NAN_NEG || ram[i + 1] != NAN_NEG || ram[i + 2] != NAN_NEG)
            continue;
        hits++;
        fprintf(stderr, "  [GPU]   0x%08X:", i * 4);
        {
            uint32_t k;
            for (k = 0; k < 16; k++)
                fprintf(stderr, " %08X", ram[i + k]);
        }
        fprintf(stderr, "\n");
        i += 16;
    }
    if (!hits)
        fprintf(stderr, "  [GPU]   none in RAM -- the NaNs are computed into"
                        " registers, not stored\n");
    fflush(stderr);
}

/* Print guest dwords named by RECOMP_PEEK, as hex and as float.
 *
 * Chasing a value backwards means reading it, and a value that is only wrong
 * for one frame in a thousand cannot be caught by stopping. Both
 * interpretations are printed because the question is usually "is this a
 * pointer or a number", and guessing wrong costs a run. */
static void peek_addresses(void)
{
    const char *spec = recomp_env(RENV_PEEK);
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    char buf[256];
    char *tok, *ctx = NULL;

    if (!spec)
        return;
    strncpy(buf, spec, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;
    for (tok = strtok_s(buf, ",", &ctx); tok; tok = strtok_s(NULL, ",", &ctx)) {
        uint32_t va = (uint32_t)strtoul(tok, NULL, 0);
        uint32_t v;
        float f;
        if (va < 0x1000u || va >= 0x04000000u)
            continue;
        v = *(const uint32_t *)(mem + va);
        memcpy(&f, &v, 4);
        fprintf(stderr, "  [PEEK] 0x%08X = %08X  (%g)\n", va, v, f);
    }
    fflush(stderr);
}

/* Walk a pointer chain and print every step.
 *
 * RECOMP_PEEK_CHAIN="0x1315A8,8,0x10,0" starts at that address, and for each
 * offset dereferences the current pointer and adds it. Following a chain by
 * hand costs one run per level; this costs one run for the whole chain, and
 * prints where it goes wrong when a level is null.
 */
static void peek_chain(void)
{
    const char *spec = recomp_env(RENV_PEEK_CHAIN);
    const uint8_t *mem = (const uint8_t *)xbox_GetMemoryOffset();
    char buf[256], *tok, *ctx = NULL;
    uint32_t cur = 0;
    int step = 0;

    if (!spec)
        return;
    strncpy(buf, spec, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = 0;

    for (tok = strtok_s(buf, ",", &ctx); tok; tok = strtok_s(NULL, ",", &ctx)) {
        uint32_t off = (uint32_t)strtoul(tok, NULL, 0);
        if (step == 0) {
            cur = off;
            fprintf(stderr, "  [CHAIN] start 0x%08X\n", cur);
        } else {
            if (cur < 0x1000u || cur + 4 >= 0x04000000u) {
                fprintf(stderr, "  [CHAIN] step %d: 0x%08X is not a guest"
                                " pointer -- chain ends\n", step, cur);
                return;
            }
            cur = *(const uint32_t *)(mem + cur) + off;
            fprintf(stderr, "  [CHAIN] step %d: deref +0x%X -> 0x%08X\n",
                    step, off, cur);
        }
        step++;
    }
    if (cur >= 0x1000u && cur + 4 < 0x04000000u)
        fprintf(stderr, "  [CHAIN] final value at 0x%08X = 0x%08X\n",
                cur, *(const uint32_t *)(mem + cur));
    fflush(stderr);
}

void nv2a_pb_exec_report(void)
{
    peek_addresses();
    peek_chain();
    if (recomp_env(RENV_FIND_NAN)) {
        /* Every report, not once: the matrix is fine early on and only turns
         * to NaN later, so a single scan at startup finds nothing and says
         * nothing. */
        find_nan_matrices();
    }
    if (recomp_env(RENV_FIND_QUAD)) {
        static int done;
        if (!done) { done = 1; find_quad_vertices(); }
    }
    int i, j;

    fprintf(stderr, "[GPU] surface 0x%08X pitch %u clip %ux%u+%u+%u"
                    " clears %u | %u unhandled methods (%d distinct)\n",
            s_gpu.color_offset, s_gpu.pitch, s_gpu.clip_w, s_gpu.clip_h,
            s_gpu.clip_x, s_gpu.clip_y, s_gpu.clears,
            s_gpu.unhandled_total, s_unhandled_count);
    {
        uint32_t k, other = 0;
        for (k = 1; k < 8; k++)
            other += s_unhandled_subch[k];
        if (other)
            fprintf(stderr, "[GPU]   of them on subchannels 1-7: %u %u %u %u %u %u %u\n",
                    s_unhandled_subch[1], s_unhandled_subch[2], s_unhandled_subch[3],
                    s_unhandled_subch[4], s_unhandled_subch[5], s_unhandled_subch[6],
                    s_unhandled_subch[7]);
        for (k = 1; k < 8; k++)
            if (s_subch_handle[k])
                fprintf(stderr, "[GPU]   subchannel %u: object 0x%08X, class 0x%02X\n",
                        k, s_subch_handle[k], s_subch_class[k]);
    }
    if (s_blits || s_blits_refused)
        fprintf(stderr, "[GPU] 2D blits %u, refused %u\n", s_blits, s_blits_refused);
    if (s_merge.batches)
        fprintf(stderr, "[GPU] draw merging: %llu batches joined the one before, %llu"
                " strips/fans as triangle lists (RECOMP_DEBUG=draw_merge=0: off)\n",
                (unsigned long long)s_merge.batches, (unsigned long long)s_merge.converted);
    if (s_patt_marks)
        fprintf(stderr, "[GPU] pattern markers %u, DMA_GET moved by %u\n", s_patt_marks, s_patt_get);
    if (s_reports)
        fprintf(stderr, "[GPU] visibility reports %u (%u with count 0)\n",
                s_reports, s_reports_zero);
    fprintf(stderr, "[GPU] draws %u (%u with coordinates), %u indices;"
                    " x %.1f..%.1f  y %.1f..%.1f\n",
            s_gpu.draws, s_gpu.nonzero_draws, s_gpu.verts,
            s_gpu.min_x, s_gpu.max_x, s_gpu.min_y, s_gpu.max_y);
    /* Whether a title ever needs a big batch, without a probe. */
    fprintf(stderr, "[GPU] fixed-function batches: %u immediate and %u"
                    " INLINE_ARRAY transformed (%u primitives behind the eye"
                    " dropped), %u from vertex arrays through the composite"
                    " as a program, %u others drawn as screen space; immediate"
                    " batches split %u, dropped %u\n",
            s_ff_imm_batches, s_ff_inline_batches, s_ff_imm_culled,
            s_ff_prog_batches, s_ff_other_batches, s_imm_flushes, s_imm_dropped);
    fprintf(stderr, "[GPU] index batches: max %u, %u overflowed", s_idx_max,
            s_idx_overflow);
    if (s_idx_over_ffff)
        fprintf(stderr, ", %u indices over 0xFFFF", s_idx_over_ffff);
    if (s_xv_fail)
        fprintf(stderr, ", %u dropped for scratch", s_xv_fail);
    fputc('\n', stderr);
    vsh_report();
    /* One picture per report rather than per clear: a title clears hundreds of
     * times a second and nobody wants that many files. The last flip's
     * surface, once there is one: mid-frame, the current target is as likely
     * an offscreen one. */
    if (s_present.offset)
        dump_present_bmp();
    else
        dump_surface_bmp();

    /* Drawn and skipped separately: "nothing appeared" and "every batch needed
     * a vertex program we do not run" look identical on screen, and only one
     * of them means the rasteriser is broken. */
    fprintf(stderr, "[GPU] semaphore: %u releases, last 0x%08X at 0x%08X\n",
            s_sema_releases, s_sema_last_value, s_sema_last_va);
    fprintf(stderr, "[GPU] brightest pixel written 0x%08X\n", s_gpu.pixel_max);
    fprintf(stderr, "[GPU] %llu pixels written; draw surface 0x%08X"
                    " -> 0x%08X, clear surface 0x%08X -> 0x%08X\n",
            (unsigned long long)s_gpu.pixels, s_gpu.drawn_offset,
            dma_resolve(s_gpu.drawn_offset), s_gpu.color_offset,
            dma_resolve(s_gpu.color_offset));
    fprintf(stderr, "[GPU] rasterised %u triangles; %u batches skipped as not"
                    " screen-space, %u triangles fully off-surface\n",
            s_gpu.tris_drawn, s_gpu.batches_untransformed,
            s_gpu.tris_skipped_offscreen);

    /* And of the batches that did rasterise, how many sampled anything. A menu
     * that draws its background from one texture and its text from another
     * shows both as flat colour if either half is missing, so the split is
     * what says which half. */
    fprintf(stderr, "[GPU] batches: %u textured, %u with no texcoords,"
                    " %u with texcoords but no usable stage\n",
            s_gpu.batches_textured, s_gpu.batches_no_uv, s_gpu.batches_no_tex);
    for (i = 0; i < s_tex_use_count; i++)
        fprintf(stderr, "  [TEXUSE] 0x%08X %ux%u fmt 0x%02X%s: %u batches\n",
                s_tex_use[i].offset, s_tex_use[i].width, s_tex_use[i].height,
                s_tex_use[i].color,
                d3d8_format_dxt_block_bytes(s_tex_use[i].color) ? " dxt"
                    : d3d8_format_is_swizzled(s_tex_use[i].color) ? " swz" : " lin",
                s_tex_use[i].batches);

    if (recomp_env(RENV_TEX_STATE)) {
        uint32_t k;
        for (k = 0; k < sizeof s_tex_set / sizeof s_tex_set[0]; k++)
            if (s_tex_set[k])
                fprintf(stderr, "  [TEX] 0x%04X = 0x%08X\n",
                        (unsigned)(NV_TEX_FIRST + k * 4), s_tex_reg[k]);
    }

    /* Top ten by frequency: selection sort over a small table, once every few
     * seconds, is not worth a better algorithm.
     *
     * RECOMP_PB_UNHANDLED_ALL lists every one instead. Ten is the right
     * default -- the tail is a long list of state registers nobody needs to
     * read -- but when a title stops and the question is which method it
     * stopped on, the answer is as likely to be the one seen twice as the
     * one seen a thousand times, and ten hides it. */
    {
        int shown = recomp_env(RENV_PB_UNHANDLED_ALL) ? s_unhandled_count : 10;
    for (i = 0; i < shown && i < s_unhandled_count; i++) {
        int best = i;
        for (j = i + 1; j < s_unhandled_count; j++)
            if (s_unhandled[j].count > s_unhandled[best].count)
                best = j;
        if (best != i) {
            PbUnhandled t = s_unhandled[i];
            s_unhandled[i] = s_unhandled[best];
            s_unhandled[best] = t;
        }
        {
            /* The value as well as the count. A method nobody decoded is
             * a guess until you see what it carried: screen coordinates,
             * a 0..1 texcoord and a packed colour are told apart at a
             * glance, and that is what says which vertex encoding a title
             * is using. */
            union { uint32_t u; float f; } v;
            v.u = s_unhandled[i].last_param;
            fprintf(stderr, "  [GPU]   0x%04X x%-8u last=0x%08X (%.4f)\n",
                    s_unhandled[i].method, s_unhandled[i].count,
                    v.u, v.f);
        }
    }
    }    fflush(stderr);
}

/*
 * MCPX APU Core - Standalone extraction from xemu
 *
 * Copyright (c) 2012 espes
 * Copyright (c) 2018-2019 Jannik Vogel
 * Copyright (c) 2019-2025 Matt Borgerson
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "apu_state.h"
#include "recomp_env.h"
#include "apu.h"
#include "apu_xaudio2.h"
#include "apu_speakers.h"
#include "apu_wav.h"
#include "fpconv.h"
#include "../kernel/xbox_memory_layout.h"   /* XBOX_WORKER_STACK_TOP */
#include "../kernel/kernel_prof.h"          /* RECOMP_TRACE=dpc: ISR, se_frame */
#include "../kernel/kernel_pause.h"         /* xbox_HostPauseListener */
#include "../platform/host_time.h"          /* the guest's clock */
#include "../platform/timeline_trace.h"     /* RECOMP_TRACE=timeline */
#include "../platform/recomp_exit_hook.h"   /* the window's way out (BO-206) */

/* ============================================================
 * Globals
 * ============================================================ */

uint8_t *g_apu_ram_ptr = NULL;

MCPXAPUState *g_state = NULL;

/* Forward declarations for software mixer */
static void mixer_init(void);
static void mixer_render(int16_t frame_buf[][2], int num_samples);
static APUMixerVoice g_mixer_voices[APU_MIXER_MAX_VOICES];
static volatile int g_mixer_active_count = 0;
static CRITICAL_SECTION g_mixer_cs;
static bool g_mixer_initialized = false;
struct McpxApuDebug g_dbg;
struct McpxApuDebug g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4] = { 0 };

/* Global audio mute — disables all AWD/mixer sound playback */
volatile int g_audio_muted = 0;  /* 0 = audio enabled */

/* The host's audio device paces the frame thread and takes its periods,
 * unless the run does not wait for the clock (host_time.h, a title playing
 * by itself unheard): then the guest's clock alone paces it, however fast
 * that runs, and what it renders is dropped. */
static int dev_paces(void)
{
    return xa2_is_active() && !xbox_TimeWarpOn();
}

/* QEMU_CLOCK_REALTIME on the guest's clock, in microseconds. */
static int64_t guest_clock_us(void)
{
    return qemu_clock_get_us(QEMU_CLOCK_REALTIME) + (int64_t)(xbox_GuestSkewNs() / 1000u);
}

/* ============================================================
 * Debug frame markers (minimal stubs)
 * ============================================================ */

void mcpx_debug_begin_frame(void) {}
void mcpx_debug_end_frame(void) {}

/* ============================================================
 * IRQ handling (stubbed - no PCI bus in standalone)
 * ============================================================ */

/* Physical addresses, resolved much as the other bus masters here do it
 * (dma_resolve in nv2a_pb_exec.c, bus_resolve in usb/ohci.c) -- but not in
 * the same order. The contiguous allocator hands out physical numbers inside
 * the image's range, so a page there can be both an image page and a window
 * page. The APU asks the page map first (below: BLiNX 2's voice array is
 * contiguous memory inside its image). The OHCI asks the image first:
 * Burnout 3's XPP reads its first descriptor into .data at 0x0041A904, a
 * page the boot has also allocated as contiguous memory, and the window copy
 * is not where the driver looks.
 *
 * DirectSound builds its voice, SGE and notifier structures in
 * MmAllocateContiguousMemory and hands the APU their physical addresses.
 * Physical P and the contiguous window's 0x80000000 + P are the same bytes on
 * hardware; here the window is separate storage. Reading every address as low
 * RAM meant the voice processor walked zeroes and wrote each "voice done"
 * notification into ordinary RAM, where DirectSound never looked -- so a
 * buffer never reported that it had stopped, and Burnout 3's frontend waits
 * on exactly that (IDirectSoundBuffer::GetStatus, polled forever). */
extern uint32_t g_xbox_image_lo, g_xbox_image_hi;
extern uint32_t xbox_ContiguousAllocatedBytes(void);
extern size_t g_xbox_total_ram;
extern size_t g_xbox_map_size;     /* host mapping; 0 means same as RAM */

/* How far up the host actually mapped guest RAM: the map size when it was
 * set apart from the RAM size (xbox_SetMapSize), else the RAM size. */
static inline uint32_t apu_mapped_ram(void)
{
    return (uint32_t)(g_xbox_map_size ? g_xbox_map_size : g_xbox_total_ram);
}

extern uint32_t xbox_PhysicalToGuest(uint32_t pa);

/* The guest address the title itself translated this physical page from
 * (MmGetPhysicalAddress records each one; kernel_memory.c), or 0 when it never
 * did or the answer is not memory the APU can reach. Asked first: it is
 * exact where the rules below guess. DirectSound translates every page of a
 * sound buffer when it builds the voice's SGE entries, and Burnout 3's
 * frontend bank sits in heap pages whose physical numbers the contiguous
 * allocator has also handed out: the page-map rule below sent those to the
 * window, so the menu's sound effects played its bytes as noise and the menu
 * music played its zeroes. */
static uint32_t apu_translated(uint32_t a)
{
    uint32_t va = xbox_PhysicalToGuest(a);
    if (!va)
        return 0;
    if (va >= 0x80000000u && va - 0x80000000u < (64u << 20))
        return va;                                  /* the contiguous window */
    if (va < 0x80000000u && va < apu_mapped_ram())
        return va;                                  /* RAM */
    return 0;
}

uint8_t *mcpx_apu_phys(uint64_t addr)
{
    uint32_t a = (uint32_t)addr & 0x0FFFFFFFu;
    uint32_t va = apu_translated(a), alias = xbox_PhysRamAlias();
    if (va)
        return g_apu_ram_ptr + va;
    /* A heap page's name: its alias in the first RAM mirror (xbox_PhysRamName,
     * upstream 80d40d9), so it is RAM whatever the window holds at the same
     * offset. The record above already answers for a page the title
     * translated; this covers the rest of its block. Before the 64 MB case,
     * which would read a 128 MB map's alias as plain RAM. */
    if (alias && a >= alias && a - alias < (64u << 20))
        return g_apu_ram_ptr + (a - alias);
    /* RAM above the window's 64 MB. The target maps 128 MB (a devkit) and
     * its heap runs from 0x038C0000 to 0x08000000, so most of what the title
     * malloc()s -- BLiNX 2's sound buffers among them, handed to DirectSound
     * as plain pointers and turned into physical addresses by
     * MmGetPhysicalAddress, which is the identity for RAM -- sits above
     * 0x04000000. Folding those into the low 64 MB, as the fallback below
     * used to, read .text as PCM: full-scale white noise on every effect, and
     * music that lost its upper half each time its ring crossed the boundary.
     * There is no window ambiguity up here, so it is RAM, as far as the host
     * mapped it. */
    if (a >= (64u << 20)) {
        if (a < apu_mapped_ram())
            return g_apu_ram_ptr + a;
        return g_apu_ram_ptr + (a & 0x03FFFFFFu);
    }
    /* A page the contiguous allocator handed out is the window, even where
     * it overlaps the image's physical range (the OHCI resolves the other
     * way round; see the comment above this function): BLiNX 2's image runs to
     * 0x0303AC20 (its BSS), and DirectSound's voice array sits at physical
     * 0x009E8000, inside it. Resolved to RAM, the VP never saw the driver
     * take an idle voice off its list and re-trapped it every frame. */
    if (xbox_ContiguousPageMap()[a >> 12])   /* a is below the window's 64 MB here */
        return g_apu_ram_ptr + 0x80000000u + a;
    if (a >= g_xbox_image_lo && a < g_xbox_image_hi)
        return g_apu_ram_ptr + a;
    if (a < xbox_ContiguousAllocatedBytes())
        return g_apu_ram_ptr + 0x80000000u + a;
    return g_apu_ram_ptr + (a & 0x03FFFFFFu);
}

/* Which of the cases above resolved an address, for the RECOMP_APU_TRACE
 * per-voice line: "xlat-win" or "xlat-ram" (the title translated this page
 * from the window or from RAM), "alias" (a heap page's mirror name not
 * translated itself: the rest of a block that was), "win" (a page the contiguous allocator
 * handed out), "img" (inside the XBE image), "hiwin" (below the arena's high-water mark but not
 * a live page), "ram" (plain RAM below 64 MB) or "wrap" (at or above 64 MB,
 * which the fallback folds into the low 64 MB). */
const char *mcpx_apu_phys_class(uint64_t addr)
{
    uint32_t a = (uint32_t)addr & 0x0FFFFFFFu;
    uint32_t va = apu_translated(a), alias = xbox_PhysRamAlias();
    if (va)
        return va >= 0x80000000u ? "xlat-win" : "xlat-ram";
    if (alias && a >= alias && a - alias < (64u << 20))
        return "alias";
    if (a >= (64u << 20))
        return a < apu_mapped_ram() ? "ram" : "wrap";
    if (xbox_ContiguousPageMap()[a >> 12])
        return "win";
    if (a >= g_xbox_image_lo && a < g_xbox_image_hi)
        return "img";
    if (a < xbox_ContiguousAllocatedBytes())
        return "hiwin";
    return "ram";
}

/* The interrupt line, as the frame thread sees it. update_irq used to call
 * pci_irq_assert, which is an empty stub here, so DirectSound's service
 * routine never ran and no voice completion ever reached it. */
static volatile LONG s_irq_line;

/* FETINTSTS is not derived from FECTL here. It is latched once, where the
 * front end traps (fe_method), and an ISTS write clears it like any other
 * status bit.
 *
 * This used to OR FETINTSTS back in whenever FECTL's method mode was not
 * free running (the mask also matches HALTED). The guest's service routine
 * acks ISTS first and resumes the front end afterwards, so its own ack
 * re-latched the bit, and FETRAPREASON is left at REQUESTED after the
 * resume. The next delivery -- a frame later, or the next notification --
 * found FETINTSTS with a stale trap reason and handled FEDECMETH/FEDECPARAM a
 * second time. By then the title's threads, which run alongside the
 * interrupt here, had often released that voice: the routine looked the
 * stale voice up, got a null object and dereferenced it (a read at
 * 0xFFFFFFBE). A guest that halts the front end itself and later acks
 * anything got the same stale replay, plus an unwanted resume. It also made
 * every trap cost two or three ISR calls instead of one. */
/* update_irq reads ISTS and IEN, then writes GINTSTS and the line from what
 * it read: callers hold d->lock, or a raise and a lower cross. The ISR's ack
 * (an ISTS write on a guest thread) once ran it without the lock. It found
 * nothing pending; the frame thread then latched a new trap and raised the
 * line; the ack's update went on to lower it. FETINTSTS stayed set with
 * GINTSTS clear and set_irq spent, so nothing raised the line again: the
 * front end stayed trapped and DirectSound's stop-and-wait spun for good
 * (BO-351, int042 Dee2 and int044 Dee1 on Windows). xemu runs both under the
 * BQL (hw/xbox/mcpx/apu/apu.c: the frame thread takes it around update_irq,
 * and MMIO writes arrive with it). */
static void update_irq(MCPXAPUState *d)
{
    if ((d->regs[NV_PAPU_IEN] & NV_PAPU_ISTS_GINTSTS) &&
        ((d->regs[NV_PAPU_ISTS] & ~NV_PAPU_ISTS_GINTSTS) &
         d->regs[NV_PAPU_IEN])) {
        qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_GINTSTS);
        InterlockedExchange(&s_irq_line, 1);
    } else {
        if (mcpx_apu_irq_lower_hook)
            mcpx_apu_irq_lower_hook(d);
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~NV_PAPU_ISTS_GINTSTS);
        InterlockedExchange(&s_irq_line, 0);
    }
}

void (*mcpx_apu_irq_lower_hook)(MCPXAPUState *d);

void mcpx_apu_frame_irq(MCPXAPUState *d)
{
    if (d->set_irq) {
        update_irq(d);
        d->set_irq = false;
    }
}

/* ---- delivering it ---------------------------------------------------- */

/* HalGetInterruptVector(5) -- the APU's IRQ -- is what DirectSound connects
 * its service routine to (0x002F8E81 in Burnout 3). */
#define APU_VECTOR 5

typedef void (*apu_guest_fn)(void);
extern apu_guest_fn recomp_lookup(uint32_t xbox_va);
extern int  xbox_worker_stack_alloc(void);
extern void xbox_worker_stack_free(int slot);
extern uint32_t xbox_GetConnectedInterrupt(uint32_t vector);
/* The IRQL its routine runs at: 16, or under cpu=one the one the title
 * initialized the interrupt with (kernel_bridge.c, rtaranu 626d08bb). */
extern int xbox_InterruptIrql(uint32_t kint);
extern uint32_t xbox_AllocThreadTib(void);
extern int xbox_IrqlBlocksInterrupts(void);
extern int xbox_IrqlEnterInterrupt(int level);
extern void xbox_IrqlLeaveInterrupt(int saved);
extern int  xbox_DispatchGateTryEnter(void);
extern void xbox_DispatchGateLeave(void);
/* kernel/kernel.h's xbox_Irq* (the device-interrupt post), declared here as
 * the rest are: the APU does not include the kernel header. */
enum { XBOX_IRQ_APU = 1 };
enum { XBOX_IRQ_POSTED = 0, XBOX_IRQ_GATED = 1, XBOX_IRQ_UNGATED = 2 };
extern int  xbox_IrqSafePointsOn(void);
extern void xbox_IrqSetHandler(int line, void (*run)(void));
extern int  xbox_IrqPost(int line);
extern void xbox_IrqNoteUngated(int line);
#if defined(_MSC_VER)
#  define APU_TLS __declspec(thread)
#else
#  define APU_TLS __thread
#endif
extern APU_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
extern APU_TLS uint32_t g_fs_base;

/* Call the connected service routine while the line is up, from the frame
 * thread, the way the OHCI model delivers USB interrupts (ohci_call_isr):
 * a worker stack for the call and a TIB of this thread's own. When a guest
 * thread or DPC holds the one-CPU gate, which is when the single-CPU console
 * could not have taken the interrupt beside it, the interrupt is posted and
 * the holder runs it at its next safe point (xbox_IrqPost). The routine
 * acknowledges by writing ISTS, which drops the line through update_irq. */
ApuIrqStats apu_irq_stats;

/* Every 5 s under RECOMP_APU_TRACE: traps, deliveries (by this thread, and
 * by the gate holder after a post), posts, frames held off and deliveries
 * forced (irq_safe_points=0, or irq_safe_force), the running count of
 * VP/DSP frames (se_frame) and the device underruns. Traps well above
 * deliveries, many forced ones, or se_frames standing still are what costs
 * playback. */
static void apu_irq_stats_line(void)
{
    static int trace = -1;
    static uint64_t next_ns;
    uint64_t now;

    if (trace < 0)
        trace = recomp_env(RENV_APU_TRACE) != NULL;
    if (!trace)
        return;
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (now < next_ns)
        return;
    if (next_ns)
        fprintf(stderr, "[APU-IRQ] traps %u delivered %u posted %u holder-delivered %u held-frames %u forced %u se_frames %u fe-trapped-frames %u xcnt-off-frames %u underruns %u\n",
                apu_irq_stats.traps, apu_irq_stats.delivered,
                apu_irq_stats.posted, apu_irq_stats.holder_delivered,
                apu_irq_stats.held_frames, apu_irq_stats.forced,
                apu_irq_stats.se_frames, apu_irq_stats.fe_trapped_frames,
                apu_irq_stats.xcnt_off_frames, xa2_underruns());
    next_ns = now + 5000000000ull;
}

/* Push the routine's arguments on g_esp and call it at the device IRQL.
 * Returns what it returned, or -1 with nothing connected. */
static int apu_call_isr(void)
{
    uint32_t kint, routine, context;
    apu_guest_fn fn;

    kint = xbox_GetConnectedInterrupt(APU_VECTOR);
    if (!kint)
        return -1;
    routine = *(uint32_t *)(g_apu_ram_ptr + kint + 0);
    context = *(uint32_t *)(g_apu_ram_ptr + kint + 4);
    fn = routine ? recomp_lookup(routine) : NULL;
    if (!fn)
        return -1;
    g_esp -= 4; *(uint32_t *)(g_apu_ram_ptr + g_esp) = context;
    g_esp -= 4; *(uint32_t *)(g_apu_ram_ptr + g_esp) = kint;
    g_esp -= 4; *(uint32_t *)(g_apu_ram_ptr + g_esp) = 0xDEADBEEFu;
    if (xbox_ProfOn()) {
        void *prev = xbox_ProfBegin(XBOX_PROF_ISR_APU, routine);
        int _irql = xbox_IrqlEnterInterrupt(xbox_InterruptIrql(kint));
        long long t0 = xbox_ProfNowUs();
        fn();
        xbox_ProfEnd(prev, xbox_ProfNowUs() - t0);
        xbox_IrqlLeaveInterrupt(_irql);
    } else {
        int _irql = xbox_IrqlEnterInterrupt(xbox_InterruptIrql(kint)); fn(); xbox_IrqlLeaveInterrupt(_irql);
    }
    {
        static unsigned n;
        if (n++ < 3) {
            fprintf(stderr, "[APU] interrupt delivered to 0x%08X -> %s\n",
                    routine, (g_eax & 1) ? "claimed" : "declined");
            fflush(stderr);
        }
    }
    return (int)(g_eax & 1u);
}

/* The gate holder's run of a posted APU interrupt (kernel_hal.c has put it
 * on a worker stack). The routine reads the APU registers through the MMIO
 * trap, which takes d->lock as any guest access does; the frame thread is
 * not holding it here (apu_deliver_irq drops it before posting). If the line
 * dropped since the post, the routine reads ISTS and declines, as on
 * hardware. */
static void apu_isr_on_holder(void)
{
    if (apu_call_isr() >= 0)
        apu_irq_stats.holder_delivered++;
}

/* A front end that stays trapped with nothing left to tell the title: the sound
 * stops for good while the game runs on (Wreckless, 1 run in 34 under load: traps,
 * deliveries and posts all stand still [measured]). A write to IEN now raises a line
 * it unmasks; DSOUND's service pass dropping an idle trap under its guard would look
 * the same [guess], so this stays. FETINTSTS is otherwise latched once (see update_irq), since a
 * replay can find a voice already released; a trap still held this long is still
 * real, and normal service takes milliseconds, so it's raised again. */
#define APU_FE_TRAP_STUCK_NS 250000000ull
static uint64_t s_fe_trap_since;

static void fe_trap_watch(MCPXAPUState *d)
{
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    static unsigned said;

    if (!s_fe_trap_since)
        s_fe_trap_since = now;
    if (now - s_fe_trap_since < APU_FE_TRAP_STUCK_NS)
        return;
    s_fe_trap_since = now;
    if (said++ < 8)
        fprintf(stderr, "[APU] front end stuck trapped: ISTS %08X IEN %08X FECTL %08X line %d;"
                " raising it again\n", (unsigned)qatomic_read(&d->regs[NV_PAPU_ISTS]),
                (unsigned)d->regs[NV_PAPU_IEN], (unsigned)qatomic_read(&d->regs[NV_PAPU_FECTL]),
                (int)InterlockedCompareExchange(&s_irq_line, 0, 0));
    qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    d->set_irq = true;
}

static void apu_deliver_irq(MCPXAPUState *d)
{
    static int tib_ready;
    static unsigned held_off;
    uint32_t kint, routine;
    int slot, how;

    apu_irq_stats_line();
    if (!InterlockedCompareExchange(&s_irq_line, 0, 0))
        return;
    kint = xbox_GetConnectedInterrupt(APU_VECTOR);
    if (!kint)
        return;
    routine = *(uint32_t *)(g_apu_ram_ptr + kint + 0);
    if (!routine || !recomp_lookup(routine))
        return;
    if (!tib_ready) {
        uint32_t tib = xbox_AllocThreadTib();
        if (!tib)
            return;
        g_fs_base = tib;
        tib_ready = 1;
    }
    xbox_IrqSetHandler(XBOX_IRQ_APU, apu_isr_on_holder);
    /* The one-CPU gate (xbox_DispatchGateTryEnter): with it, no thread at
     * DISPATCH_LEVEL, no DPC and no KeSynchronizeExecution routine runs
     * alongside the routine. Held: posted, and this thread goes on with its
     * frame. It must never wait for the gate: a DSOUND DPC holding it can be
     * waiting on this thread to clear a trapped FE method (Burnout 3's
     * vehicle select froze on that pair). The post happens without d->lock,
     * since the release of the gate it may take runs other lines' routines
     * here. */
    qemu_mutex_unlock(&d->lock);
    if (xbox_IrqSafePointsOn()) {
        how = xbox_IrqPost(XBOX_IRQ_APU);
        if (how == XBOX_IRQ_POSTED) {
            apu_irq_stats.posted++;
            qemu_mutex_lock(&d->lock);
            return;
        }
        if (how == XBOX_IRQ_UNGATED)
            apu_irq_stats.forced++;
    } else {
        /* irq_safe_points=0: the old bounded hold-off, then beside the
         * holder. */
        how = xbox_DispatchGateTryEnter() ? XBOX_IRQ_GATED : XBOX_IRQ_UNGATED;
        if (how == XBOX_IRQ_UNGATED && ++held_off <= 50) {
            apu_irq_stats.held_frames++;
            qemu_mutex_lock(&d->lock);
            return;
        }
        if (held_off > 50)
            apu_irq_stats.forced++;
        held_off = 0;
    }
    if (how == XBOX_IRQ_UNGATED)
        xbox_IrqNoteUngated(XBOX_IRQ_APU);
    slot = xbox_worker_stack_alloc();
    if (slot >= 0) {
        g_esp = XBOX_WORKER_STACK_TOP(slot);
        g_eax = g_ecx = g_edx = g_ebx = g_esi = g_edi = 0;
        if (apu_call_isr() >= 0)
            apu_irq_stats.delivered++;
        xbox_worker_stack_free(slot);
    }
    if (how == XBOX_IRQ_GATED)
        xbox_DispatchGateLeave();
    qemu_mutex_lock(&d->lock);
}

/* ============================================================
 * MMIO Read / Write
 * ============================================================ */

/* NV_PAPU_XGSCNT, the global sample counter: 48 kHz output samples while
 * the sample engine runs (cdetv 144473ba6, MIT). xemu now reads it as
 * ep_frame_div * NUM_SAMPLES_PER_FRAME, frames the pipeline produced
 * (hw/xbox/mcpx/apu/apu.c); this was its older ns / 100, a 10 MHz tick.
 * XACT turns the count into its clock as count * 10^7 / 48000, so that ran
 * about 208 times fast and the 32-bit count wrapped every 7 minutes
 * (Conker's interactive XACT music never transitioned, in cdetv's fork).
 * DirectSound zeroes it at reset, and a title write sets it (a plain store
 * in regs[], mcpx_apu_write's default case); xemu ignores the write
 * [guess: writable, from DirectSound's reset store].
 *
 * Counted by the frame thread, a frame at a time, only for frames se_frame
 * runs: it stands still while the APU does.
 * RECOMP_DEBUG=apu_xgscnt_wall: the old ns / 100 read, for A/B. */
void mcpx_apu_xgscnt_advance(MCPXAPUState *d, uint32_t samples)
{
    qatomic_fetch_add(&d->regs[NV_PAPU_XGSCNT], samples);
}

static int xgscnt_wall(void)
{
    static int on = -1;
    if (on < 0)
        on = recomp_env(RENV_APU_XGSCNT_WALL) != NULL;
    return on;
}

uint64_t mcpx_apu_read(void *opaque, hwaddr addr, unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    uint64_t r = 0;

    switch (addr) {
    case NV_PAPU_XGSCNT:
        if (xgscnt_wall())
            r = (uint64_t)((qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)
                            + (int64_t)xbox_GuestSkewNs()) / 100);
        else
            r = qatomic_read(&d->regs[NV_PAPU_XGSCNT]);
        break;
    default:
        if (addr < 0x20000) {
            r = qatomic_read(&d->regs[addr]);
        }
        break;
    }

    /* Uncomment for register tracing:
     * fprintf(stderr, "[APU] read  [0x%05llX] size=%u -> 0x%08llX\n",
     *         (unsigned long long)addr, size, (unsigned long long)r);
     */
    (void)size;
    return r;
}

void mcpx_apu_write(void *opaque, hwaddr addr, uint64_t val,
                     unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;

    /* Uncomment for register tracing:
     * fprintf(stderr, "[APU] write [0x%05llX] size=%u <- 0x%08llX\n",
     *         (unsigned long long)addr, size, (unsigned long long)val);
     */
    (void)size;

    switch (addr) {
    case NV_PAPU_ISTS:
        /* Under d->lock, as the frame thread's update_irq is (see there).
         * The frame thread never holds it while it waits on a guest thread:
         * it drops it before delivering or posting (apu_deliver_irq), and
         * VP method writes already take it from the same threads. */
        qemu_mutex_lock(&d->lock);
        qatomic_and(&d->regs[NV_PAPU_ISTS], ~(uint32_t)val);
        update_irq(d);
        qemu_cond_broadcast(&d->cond);
        qemu_mutex_unlock(&d->lock);
        break;
    case NV_PAPU_IEN:
        /* The line is a level: unmasking a status bit already set raises it
         * now. Without this a trap latched while it was masked stayed
         * pending with the line low (MA2's log: ISTS 10, IEN D9, line 0), and
         * nothing raised it until the next status change, which a trapped
         * front end never makes. */
        qatomic_set(&d->regs[addr], (uint32_t)val);
        update_irq(d);
        break;
    case NV_PAPU_FECTL:
    case NV_PAPU_SECTL:
        qatomic_set(&d->regs[addr], (uint32_t)val);
        /* Starting the APU has to start the frame thread.
         *
         * The thread idles on pause_requested, which init sets and only the
         * test tone ever cleared -- so a title that enabled the APU through
         * these registers got an APU that stayed asleep. Nothing then advanced
         * the front end, and a title waiting on a notify completion (the
         * FEMEMDATA magic write, which is how completion reaches guest memory)
         * waited forever. Wreckless hangs exactly there during DirectSound
         * init, and because it initialises its whole engine behind a
         * successful DirectSound create, that hang is not confined to audio.
         *
         * Resume whenever the write is not switching the block off; the thread
         * re-checks FECTL itself and idles again if it is halted or trapped. */
        {
            uint32_t sectl = qatomic_read(&d->regs[NV_PAPU_SECTL]);
            uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
            bool running =
                ((sectl & NV_PAPU_SECTL_XCNTMODE) != NV_PAPU_SECTL_XCNTMODE_OFF)
                && ((fectl & NV_PAPU_FECTL_FEMETHMODE)
                    != NV_PAPU_FECTL_FEMETHMODE_HALTED);
            if (running && d->pause_requested) {
                d->pause_requested = false;
                fprintf(stderr, "[APU] started by the title"
                                " (SECTL=%08X FECTL=%08X)\n", sectl, fectl);
            }
        }
        /* Methods the title sent while the front end was trapped run now
         * (apu_voice.c, mcpx_apu_vp_write). */
        if (addr == NV_PAPU_FECTL)
            mcpx_apu_fe_resumed(d);
        qemu_cond_broadcast(&d->cond);
        break;
    case NV_PAPU_FEMEMDATA:
        /* 'magic write' - value written to FEMEMADDR on notify completion */
        stl_le_phys(address_space_memory, d->regs[NV_PAPU_FEMEMADDR], (uint32_t)val);
        qatomic_set(&d->regs[addr], (uint32_t)val);
        break;
    default:
        if (addr < 0x20000) {
            qatomic_set(&d->regs[addr], (uint32_t)val);
        }
        break;
    }
}

/* ============================================================
 * Test tone state (used by monitor and test tone functions)
 * ============================================================ */

static struct {
    bool active;
    double phase;
    double phase_inc;
    int16_t amplitude;
} g_test_tone = { false, 0.0, 0.0, 0 };

/* The settings overlay's speaker test (mcpx_apu_speaker_test): about a
 * second of white noise on one speaker (a 60 Hz tone on the LFE), put in at
 * one of two places:
 *
 *   via the map  into the mixbins, every bin the speaker map sends to that
 *                speaker (in stereo, and for a title with its GP image
 *                wired, apu_gp.h: DirectSound's bin for it, 0..5), then
 *                the DSP stage's own mix (apu_spk_mix51 or the stereo
 *                fold), the monitor, the device -- the path the title's
 *                sounds take
 *   direct       into that output channel after the mix (in stereo, folded
 *                to L/R with the ITU coefficients)
 *
 * so a disagreement between the two says whether the map or the output
 * order is wrong. The title is paused (the overlay is open): the frame
 * thread runs for the test alone, and the VP and the title's interrupts
 * stay still. */
#define SPK_TEST_FRAMES 1504            /* 188 EP periods, ~1 s */
#define SPK_TEST_FADE   480             /* 10 ms in and out */
static struct {
    volatile int active;
    volatile int speaker, via_map;
    int frame;                          /* 32-sample frames done */
    uint32_t rng;
    double phase;
} g_spk = { 0, -1, 0, 0, 1u, 0.0 };

/* One 32-sample frame of the test, in place of se_frame. */
static void spk_test_frame(MCPXAPUState *d)
{
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    float x[NUM_SAMPLES_PER_FRAME];
    const int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
    const int sp = g_spk.speaker;
    const int six = d->monitor.channels == APU_SPK_CHANNELS;

    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        int n = g_spk.frame * NUM_SAMPLES_PER_FRAME + i;
        const int len = SPK_TEST_FRAMES * NUM_SAMPLES_PER_FRAME;
        float env = n < SPK_TEST_FADE ? (float)n / SPK_TEST_FADE
                  : n > len - SPK_TEST_FADE ? (float)(len - n) / SPK_TEST_FADE : 1.0f;
        if (sp == APU_SPK_LFE) {
            x[i] = 0.3f * (float)sin(g_spk.phase);
            g_spk.phase += 2.0 * M_PI * 60.0 / 48000.0;
        } else {
            g_spk.rng = g_spk.rng * 1664525u + 1013904223u;
            x[i] = 0.2f * (float)(int32_t)g_spk.rng / 2147483648.0f;
        }
        x[i] *= env;
    }

    memset(mixbins, 0, sizeof(mixbins));
    if (g_spk.via_map) {
        int bins[NUM_MIXBINS], nb = 0;
        extern int apu_gp_wired(void);
        if (six && !apu_gp_wired()) {
            int8_t map[NUM_MIXBINS];
            mcpx_apu_speaker_map_get(map);
            for (int b = 0; b < NUM_MIXBINS; b++)
                if (map[b] == sp)
                    bins[nb++] = b;
        } else {
            bins[nb++] = sp;
        }
        for (int k = 0; k < nb; k++)
            for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
                mixbins[bins[k]][i] = x[i] / (float)nb;
    }
    mcpx_apu_dsp_frame(d, mixbins);
    if (!g_spk.via_map) {
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            if (six) {
                d->monitor.frame_buf6[off + i][sp] = (int16_t)(x[i] * 32767.0f);
            } else {
                /* The ITU fold of one channel (apu_speakers.h). */
                float l = sp == APU_SPK_FL || sp == APU_SPK_FC || sp == APU_SPK_SL;
                float r = sp == APU_SPK_FR || sp == APU_SPK_FC || sp == APU_SPK_SR;
                float g = sp == APU_SPK_FL || sp == APU_SPK_FR ? 1.0f : 0.70711f;
                d->monitor.frame_buf[off + i][0] = (int16_t)(x[i] * l * g * 32767.0f);
                d->monitor.frame_buf[off + i][1] = (int16_t)(x[i] * r * g * 32767.0f);
            }
        }
    }
    mcpx_apu_monitor_frame(d);
    d->ep_frame_div++;
    if (++g_spk.frame >= SPK_TEST_FRAMES) {
        g_spk.active = 0;
        g_spk.speaker = -1;
    }
}

void mcpx_apu_speaker_test(int speaker, int via_map)
{
    MCPXAPUState *d = g_state;

    if (!d || speaker >= APU_SPK_CHANNELS)
        return;
    qemu_mutex_lock(&d->lock);
    if (speaker < 0) {                  /* stop */
        g_spk.active = 0;
        g_spk.speaker = -1;
        qemu_mutex_unlock(&d->lock);
        return;
    }
    g_spk.speaker = speaker;
    g_spk.via_map = via_map != 0;
    g_spk.frame = 0;
    g_spk.phase = 0.0;
    g_spk.active = 1;
    fprintf(stderr, "[APU] speaker test: speaker %d %s\n", speaker,
            via_map ? "via the mixbins and the speaker map" : "direct to the output");
    qemu_cond_broadcast(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

/* The overlay's menu sounds (mcpx_apu_ui_cue): one at a time, mixed after
 * the DSP stage like the test tone. While the title is paused (host_paused)
 * a cue keeps the frame thread going on the lightweight branch, which hands
 * the device the cue alone: no VP or GP frame runs, so the title's voices
 * stay where the pause left them. Fields under d->lock. */
static struct {
    volatile int active;
    const int16_t *pcm;
    uint32_t n, pos;
    float gain;
} g_cue;
#define CUE_PAUSED(d) (g_cue.active && (d)->host_paused)

void mcpx_apu_ui_cue(const int16_t *pcm, uint32_t n, float gain)
{
    MCPXAPUState *d = g_state;

    if (!d)
        return;
    qemu_mutex_lock(&d->lock);
    g_cue.pcm = pcm;
    g_cue.n = pcm ? n : 0;
    g_cue.pos = 0;
    g_cue.gain = gain;
    g_cue.active = pcm && n && gain > 0.0f;
    qemu_cond_broadcast(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

/* The cue into one period of the stereo scratch (clamped). */
static void cue_render(int16_t frame_buf[][2], int num_samples)
{
    if (!g_cue.active)
        return;
    for (int i = 0; i < num_samples && g_cue.pos < g_cue.n; i++, g_cue.pos++) {
        const int32_t x = (int32_t)((float)g_cue.pcm[g_cue.pos] * g_cue.gain);
        for (int c = 0; c < 2; c++) {
            const int32_t v = frame_buf[i][c] + x;
            frame_buf[i][c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
        }
    }
    if (g_cue.pos >= g_cue.n)
        g_cue.active = 0;
}

/* Muted: the cue runs out all the same (a paused title's frame thread
 * idles again when it has). */
static void cue_skip(int num_samples)
{
    if (g_cue.active && (g_cue.pos += (uint32_t)num_samples) >= g_cue.n)
        g_cue.active = 0;
}

int mcpx_apu_speaker_test_playing(int *via_map)
{
    int sp = g_spk.active ? g_spk.speaker : -1;
    if (via_map)
        *via_map = g_spk.via_map;
    return sp;
}

/* ============================================================
 * Monitor - Audio output (XAudio2 primary, waveOut fallback)
 * ============================================================ */

#if defined(_WIN32)
#include <mmsystem.h>
#include "../platform/xr_log.h"   /* the print gate (also force-included) */
#pragma comment(lib, "winmm.lib")
#endif
/* On Linux, waveOut* are inert stubs from win32_compat.h: the APU's
 * waveOut fallback path stays inactive and never produces audio. */

/* Ring of waveOut buffers for double-buffering */
#define WAVEOUT_NUM_BUFS 4
#define WAVEOUT_BUF_SAMPLES 2048  /* ~42.7ms at 48kHz, matches 8-frame delivery rate */
#define MIXER_FRAME_SAMPLES 256  /* Internal mixing frame size (matches frame_buf) */
/* monitor.queued_bytes_low/high are the pacing marks in bytes of stereo
 * s16 output; pacing compares them in samples (SAMPLE_BYTES each), so a
 * device buffer that is not a multiple of the 256-sample EP period keeps
 * exact marks. */
#define SAMPLE_BYTES (2 * (int)sizeof(int16_t))

typedef struct {
    HWAVEOUT hwo;
    WAVEHDR  hdrs[WAVEOUT_NUM_BUFS];
    int16_t  bufs[WAVEOUT_NUM_BUFS][WAVEOUT_BUF_SAMPLES][2];
    int      next_buf;
    bool     initialized;
    int      frames_written;
} WaveOutState;

static WaveOutState g_waveout = { 0 };

/* The layout the title mixes for, 2 or 6; 0 until mcpx_apu_monitor_init
 * has decided it. The kernel reports it as the dashboard's audio setting
 * (XC_AUDIO, mcpx_apu_xc_audio), which the title reads during engine start,
 * after the APU is up. */
static int g_title_channels;

int mcpx_apu_title_channels(void)
{
    /* Asked before the APU came up (or without one): only a forced 5.1 is
     * 5.1, auto has no device to ask. */
    if (!g_title_channels)
        return apu_spk_title_channels(
            apu_spk_parse(recomp_env(RENV_AUDIO_SPEAKERS)), 0);
    return g_title_channels;
}

uint32_t mcpx_apu_xc_audio(void)
{
    return apu_spk_xc_audio(mcpx_apu_title_channels());
}

void mcpx_apu_monitor_init(MCPXAPUState *d, Error **errp)
{
    (void)errp;
    d->monitor.stream = NULL;
    d->monitor.queued_bytes_low = 1024;
    d->monitor.queued_bytes_high = 3072;

    /* The speaker layout (RECOMP_AUDIO_SPEAKERS): stereo and 5.1 are what
     * they say; auto asks the default output for its channel count and
     * takes 5.1 at six or more. Fixed for the run: the title reads it
     * once. A forced stereo never asks the device anything. */
    {
        const char *e = recomp_env(RENV_AUDIO_SPEAKERS);
        int mode = apu_spk_parse(e);
        int probed = mode == APU_SPK_AUTO ? xa2_probe_channels() : 0;
        g_title_channels = apu_spk_title_channels(mode, probed);
        d->monitor.channels = g_title_channels;
        xa2_request_channels(g_title_channels);
        apu_wav_set_channels(g_title_channels);
        XR_NOTICE( "[APU] speakers: %s%s -> the title mixes %s"
                        " (dashboard audio 0x%08X)\n",
                mode == APU_SPK_AUTO ? "auto" : mode == APU_SPK_51 ? "5.1" : "stereo",
                mode != APU_SPK_AUTO ? "" : probed > 0
                    ? (probed >= APU_SPK_CHANNELS ? ", default output has 6+ channels"
                                                  : ", default output is stereo")
                    : ", default output did not say",
                g_title_channels == APU_SPK_CHANNELS ? "5.1" : "stereo",
                (unsigned)apu_spk_xc_audio(g_title_channels));
    }

    /* RECOMP_AUDIO_WAV=<path>: dump exactly what the title mixed (in 5.1,
     * six channels, before any fold to a stereo device). */
    {
        const char *wav = recomp_env(RENV_AUDIO_WAV);
        const char *secs = recomp_env(RENV_AUDIO_WAV_SECS);
        if (wav && *wav)
            apu_wav_open(wav, secs ? atof(secs) : 0.0);
    }

    /* Try XAudio2 first (lower latency) */
    if (xa2_init()) {
        /* Pacing marks in samples (xa2_pacing_marks): high is all the
         * device buffers, capped so a period submitted below it never
         * fills a buffer the voice has no slot for; low is half of it. */
        int low, high;
        xa2_pacing_marks(xa2_get_buffer_size(), xa2_get_buffer_count(),
                         MIXER_FRAME_SAMPLES, &low, &high);
        d->monitor.queued_bytes_low  = low * SAMPLE_BYTES;
        d->monitor.queued_bytes_high = high * SAMPLE_BYTES;
        fprintf(stderr, "[APU] Using %s audio backend (pacing: %d..%d samples queued)\n",
                XA2_BACKEND_NAME, low, high);
        if (high < 2 * MIXER_FRAME_SAMPLES)
            fprintf(stderr, "[APU] device buffers hold under two EP periods;"
                            " expect underruns\n");
        return;
    }
    fprintf(stderr, "[APU] %s unavailable, falling back to waveOut\n", XA2_BACKEND_NAME);

    WAVEFORMATEX wfx = { 0 };
    wfx.wFormatTag      = WAVE_FORMAT_PCM;
    wfx.nChannels       = 2;
    wfx.nSamplesPerSec  = 48000;
    wfx.wBitsPerSample  = 16;
    wfx.nBlockAlign     = wfx.nChannels * wfx.wBitsPerSample / 8;
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

    MMRESULT mr = waveOutOpen(&g_waveout.hwo, WAVE_MAPPER, &wfx,
                               0, 0, CALLBACK_NULL);
    if (mr != MMSYSERR_NOERROR) {
        fprintf(stderr, "[APU] waveOutOpen failed (error %u)\n", mr);
        g_waveout.initialized = false;
        return;
    }

    /* Prepare all headers */
    for (int i = 0; i < WAVEOUT_NUM_BUFS; i++) {
        memset(&g_waveout.hdrs[i], 0, sizeof(WAVEHDR));
        g_waveout.hdrs[i].lpData = (LPSTR)g_waveout.bufs[i];
        g_waveout.hdrs[i].dwBufferLength = WAVEOUT_BUF_SAMPLES * 2 * sizeof(int16_t);
        waveOutPrepareHeader(g_waveout.hwo, &g_waveout.hdrs[i], sizeof(WAVEHDR));
    }

    g_waveout.next_buf = 0;
    g_waveout.initialized = true;
    g_waveout.frames_written = 0;

    fprintf(stderr, "[APU] waveOut audio output initialized (48kHz stereo 16-bit, %d buffers)\n",
            WAVEOUT_NUM_BUFS);
}

void mcpx_apu_monitor_finalize(MCPXAPUState *d)
{
    (void)d;
    apu_wav_close();
    if (xa2_is_active()) {
        xa2_shutdown();
        return;
    }
    if (!g_waveout.initialized) return;

    waveOutReset(g_waveout.hwo);
    for (int i = 0; i < WAVEOUT_NUM_BUFS; i++) {
        waveOutUnprepareHeader(g_waveout.hwo, &g_waveout.hdrs[i], sizeof(WAVEHDR));
    }
    waveOutClose(g_waveout.hwo);
    g_waveout.initialized = false;
    fprintf(stderr, "[APU] waveOut audio output shut down (%d frames written)\n",
            g_waveout.frames_written);
}

/* ============================================================
 * Host playback accounting (RECOMP_TRACE=apu or RECOMP_TRACE=audio_host)
 *
 * The WAV tap records every period handed to the device, back to back, so
 * it cannot show a period that reached the device late: the device plays
 * silence meanwhile and the WAV has no hole. This measures that from the
 * host side. At each submit, the device's consumed-sample count
 * (xa2_samples_played) is set against the wall clock since a baseline: a
 * deficit that grows by more than one device buffer is starvation, logged
 * as
 *   [AUDIO-HOST] starve wav=<sample index> ms=<length> ...
 * with the sample index into the WAV, so a check can splice that much
 * silence in and analyse what the speaker actually played. Also tracked:
 * the longest wall-clock gap between submits, and each spell with FECTL
 * trapped (frames produced: none) with its wall-clock length.
 * ============================================================ */

static struct {
    int      on;                /* -1 until the environment is read */
    int64_t  t0_us;             /* baseline wall time (0: rebase at next submit) */
    uint64_t played0;           /* device samples consumed at the baseline */
    int64_t  deficit_max;       /* largest deficit since the baseline, samples */
    uint64_t submitted;         /* samples submitted (= WAV sample index) */
    double   starved_ms;        /* total, all baselines */
    unsigned starves;
    int64_t  last_submit_us, gap_max_us;    /* gap_max: this report interval */
    int      q_min;                         /* this report interval */
    int64_t  trap_start_us, trap_max_us;    /* trap_max: this report interval */
    unsigned trap_spells, trap_long;        /* long: > 20 ms */
    int64_t  next_report_us;
    int64_t  first_submit_us;               /* for the rate lines */
} g_hs = { -1 };

static int hs_on(void)
{
    if (g_hs.on < 0)
        g_hs.on = recomp_env(RENV_APU_TRACE) != NULL ||
                  recomp_env(RENV_AUDIO_HOST) != NULL;
    return g_hs.on;
}

/* Called with the frame thread's view of FECTL each loop iteration. */
static void hs_trap(bool trapped)
{
    int64_t now;
    if (!hs_on())
        return;
    now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    if (trapped) {
        if (!g_hs.trap_start_us)
            g_hs.trap_start_us = now;
        return;
    }
    if (g_hs.trap_start_us) {
        int64_t dur = now - g_hs.trap_start_us;
        g_hs.trap_spells++;
        if (dur > 20000)
            g_hs.trap_long++;
        if (dur > g_hs.trap_max_us)
            g_hs.trap_max_us = dur;
        if (dur > 20000)
            fprintf(stderr, "[AUDIO-HOST] trap spell %.1f ms ending at wav=%llu\n",
                    dur / 1000.0, (unsigned long long)g_hs.submitted);
        g_hs.trap_start_us = 0;
    }
}

/* The frame thread is pausing on purpose: start a new baseline after it. */
static void hs_rebase(void)
{
    g_hs.t0_us = 0;
}

/* Before handing n samples (stereo frames) to the device. */
static void hs_submit(int n)
{
    int64_t now, gap, deficit;
    uint64_t played;
    int q;

    if (!hs_on() || !xa2_is_active())
        return;
    now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    played = xa2_samples_played();
    q = xa2_queued_samples();

    /* The sample-rate lines audio_check --rate reads: samples= is what was
     * submitted between the two times, so samples / (t_last - t_first) is
     * the rate the device was fed at, pauses included. */
    if (!g_hs.first_submit_us) {
        g_hs.first_submit_us = now;
        fprintf(stderr, "[APU] first submit t=%.6f\n", now / 1e6);
    }
    if (g_hs.t0_us == 0) {
        g_hs.t0_us = now;
        g_hs.played0 = played;
        g_hs.deficit_max = 0;
        g_hs.last_submit_us = now;
        g_hs.q_min = q;
        g_hs.next_report_us = now + 1000000;
    }

    gap = now - g_hs.last_submit_us;
    if (gap > g_hs.gap_max_us)
        g_hs.gap_max_us = gap;
    g_hs.last_submit_us = now;
    if (q < g_hs.q_min)
        g_hs.q_min = q;

    deficit = (now - g_hs.t0_us) * 48 / 1000 - (int64_t)(played - g_hs.played0);
    /* The device consumes a buffer at a time (and Wine mixes in its own
     * periods), so the deficit jitters by about one buffer; a rise beyond
     * that is time the device had nothing to play. */
    if (deficit > g_hs.deficit_max + xa2_get_buffer_size()) {
        int64_t lost = deficit - g_hs.deficit_max;
        g_hs.starves++;
        g_hs.starved_ms += lost / 48.0;
        fprintf(stderr, "[AUDIO-HOST] starve wav=%llu ms=%.1f queued=%d gap_ms=%.1f trapped=%d\n",
                (unsigned long long)g_hs.submitted, lost / 48.0, q, gap / 1000.0,
                g_hs.trap_start_us != 0);
        g_hs.deficit_max = deficit;
    } else if (deficit > g_hs.deficit_max) {
        g_hs.deficit_max = deficit;
    }
    g_hs.submitted += (uint64_t)n;

    if (now >= g_hs.next_report_us) {
        fprintf(stderr, "[AUDIO-HOST] wav=%llu starves=%u starved_ms=%.1f deficit=%lld"
                " gap_max_ms=%.1f q_min=%d trap_spells=%u trap_long=%u trap_max_ms=%.1f underruns=%u\n",
                (unsigned long long)g_hs.submitted, g_hs.starves, g_hs.starved_ms,
                (long long)deficit, g_hs.gap_max_us / 1000.0, g_hs.q_min,
                g_hs.trap_spells, g_hs.trap_long, g_hs.trap_max_us / 1000.0,
                xa2_underruns());
        fprintf(stderr, "[APU] last submit t=%.6f samples=%llu\n", now / 1e6,
                (unsigned long long)(g_hs.submitted - (uint64_t)n));
        g_hs.gap_max_us = 0;
        g_hs.trap_max_us = 0;
        g_hs.q_min = q;
        g_hs.next_report_us = now + 1000000;
    }
}

/* Saturating add of a 16-bit stereo block into another. */
static void mix_into(int16_t dst[][2], const int16_t src[][2], int n)
{
    for (int i = 0; i < n; i++) {
        for (int c = 0; c < 2; c++) {
            int32_t v = (int32_t)dst[i][c] + src[i][c];
            if (v > 32767)  v = 32767;
            if (v < -32768) v = -32768;
            dst[i][c] = (int16_t)v;
        }
    }
}

/* Hand one EP period (MIXER_FRAME_SAMPLES samples) to the waveOut arm. The
 * device buffers are larger than a period, so periods accumulate in the
 * current buffer and it is written when full: every sample rendered is
 * written once, none is rendered twice. */
static void waveout_submit(MCPXAPUState *d, const int16_t period[][2])
{
    static int fill;                     /* samples already in next_buf */
    int idx = g_waveout.next_buf;
    WAVEHDR *hdr = &g_waveout.hdrs[idx];

    if (fill == 0) {
        /* Wait if this buffer is still playing (with timeout) */
        int wait_loops = 0;
        while (!(hdr->dwFlags & WHDR_DONE) && (hdr->dwFlags & WHDR_INQUEUE)) {
            qemu_mutex_unlock(&d->lock);
            Sleep(1);
            qemu_mutex_lock(&d->lock);
            if (++wait_loops > 50) break;
        }
    }

    memcpy(g_waveout.bufs[idx][fill], period,
           MIXER_FRAME_SAMPLES * 2 * sizeof(int16_t));
    fill += MIXER_FRAME_SAMPLES;
    if (fill < WAVEOUT_BUF_SAMPLES)
        return;

    hdr->dwFlags &= ~WHDR_DONE;
    waveOutWrite(g_waveout.hwo, hdr, sizeof(WAVEHDR));
    g_waveout.next_buf = (idx + 1) % WAVEOUT_NUM_BUFS;
    g_waveout.frames_written++;
    fill = 0;
}

/* The 5.1 arm of mcpx_apu_monitor_frame: the six feeds the DSP stage wrote
 * to frame_buf6, the tone and software mixer (stereo) added to the front
 * pair, then to the device as they are, or folded to stereo (ITU) when the
 * device has two channels. */
/* One 5.1 period to the device: as it is, or folded to stereo (ITU) when
 * the device has two channels. */
static void submit_51(MCPXAPUState *d, int16_t period[][APU_SPK_CHANNELS])
{
    int16_t folded[MIXER_FRAME_SAMPLES][2];

    if (dev_paces()) {
        int ch = xa2_channels();
        hs_submit(MIXER_FRAME_SAMPLES);
        if (ch == APU_SPK_CHANNELS) {
            xa2_submit_samples(&period[0][0], MIXER_FRAME_SAMPLES);
            return;
        }
        apu_spk_downmix((const int16_t (*)[APU_SPK_CHANNELS])period, folded,
                        MIXER_FRAME_SAMPLES);
        xa2_submit_samples(&folded[0][0], MIXER_FRAME_SAMPLES);
        return;
    }
    if (g_waveout.initialized) {
        apu_spk_downmix((const int16_t (*)[APU_SPK_CHANNELS])period, folded,
                        MIXER_FRAME_SAMPLES);
        waveout_submit(d, (const int16_t (*)[2])folded);
    }
}

static void monitor_frame_51(MCPXAPUState *d)
{
    int16_t period[MIXER_FRAME_SAMPLES][APU_SPK_CHANNELS];
    int16_t extra[MIXER_FRAME_SAMPLES][2];

    memcpy(period, d->monitor.frame_buf6, sizeof(period));
    /* The DSP stage writes every slice of a period it runs for; a period
     * it does not run for (the lightweight branch) must be silence, not
     * this one again. */
    memset(d->monitor.frame_buf6, 0, sizeof(d->monitor.frame_buf6));
    if (g_audio_muted) {
        memset(period, 0, sizeof(period));
        cue_skip(MIXER_FRAME_SAMPLES);
    } else {
        memset(extra, 0, sizeof(extra));
        if (g_test_tone.active) {
            for (int i = 0; i < MIXER_FRAME_SAMPLES; i++) {
                int16_t s = (int16_t)(sin(g_test_tone.phase) * g_test_tone.amplitude);
                extra[i][0] = s;
                extra[i][1] = s;
                g_test_tone.phase += g_test_tone.phase_inc;
                if (g_test_tone.phase >= 2.0 * M_PI)
                    g_test_tone.phase -= 2.0 * M_PI;
            }
        }
        mixer_render(extra, MIXER_FRAME_SAMPLES);
        cue_render(extra, MIXER_FRAME_SAMPLES);
        for (int i = 0; i < MIXER_FRAME_SAMPLES; i++) {
            for (int c = 0; c < 2; c++) {
                int32_t v = (int32_t)period[i][c] + extra[i][c];
                period[i][c] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
            }
        }
    }

    apu_wav_write(&period[0][0], MIXER_FRAME_SAMPLES);
    submit_51(d, period);
}

/* Called once per 32-sample frame; acts on the last frame of each EP period
 * (8 frames, 256 samples, 5.33 ms).
 *
 * frame_buf holds the period the DSP stage just wrote (mcpx_apu_dsp_frame,
 * or the VP monitor point, which accumulates). The test tone and the
 * software mixer are rendered into a scratch period and added to it, and
 * exactly that one period is handed to the device -- once.
 *
 * This used to clear frame_buf before rendering the tone and the mixer into
 * it, so whatever the VP and DSP produced never reached the device, and it
 * rendered a whole device buffer (1024 samples) per 256-sample period. */
void mcpx_apu_monitor_frame(MCPXAPUState *d)
{
    int16_t period[MIXER_FRAME_SAMPLES][2];
    int16_t extra[MIXER_FRAME_SAMPLES][2];

    if ((d->ep_frame_div + 1) % 8) {
        return;
    }

    if (d->monitor.channels == APU_SPK_CHANNELS &&
        d->monitor.point != MCPX_APU_DEBUG_MON_VP) {
        monitor_frame_51(d);
        return;
    }

    memcpy(period, d->monitor.frame_buf, sizeof(period));
    /* The VP monitor point accumulates into frame_buf, so the next period
     * has to start from silence. */
    memset(d->monitor.frame_buf, 0, sizeof(d->monitor.frame_buf));

    if (g_audio_muted) {
        memset(period, 0, sizeof(period));
        cue_skip(MIXER_FRAME_SAMPLES);
    } else {
        memset(extra, 0, sizeof(extra));
        if (g_test_tone.active) {
            for (int i = 0; i < MIXER_FRAME_SAMPLES; i++) {
                int16_t s = (int16_t)(sin(g_test_tone.phase) * g_test_tone.amplitude);
                extra[i][0] = s;
                extra[i][1] = s;
                g_test_tone.phase += g_test_tone.phase_inc;
                if (g_test_tone.phase >= 2.0 * M_PI)
                    g_test_tone.phase -= 2.0 * M_PI;
            }
        }
        mixer_render(extra, MIXER_FRAME_SAMPLES);
        cue_render(extra, MIXER_FRAME_SAMPLES);
        mix_into(period, (const int16_t (*)[2])extra, MIXER_FRAME_SAMPLES);
    }

    apu_wav_write((const int16_t *)period, MIXER_FRAME_SAMPLES);

    if (dev_paces()) {
        hs_submit(MIXER_FRAME_SAMPLES);
        xa2_submit_samples((const int16_t *)period, MIXER_FRAME_SAMPLES);
        return;
    }
    if (g_waveout.initialized)
        waveout_submit(d, (const int16_t (*)[2])period);
}

/* ============================================================
 * Throttle (timing control for frame pacing)
 * ============================================================ */

/* One pacing decision, taken at an EP-period boundary. Returns 0 to render
 * the next period now, or how many microseconds to wait before asking again.
 *
 * Without a queue to read (waveOut, or no device), the host clock paces one
 * period per EP_FRAME_US, as before. With XAudio2 the device queue paces:
 *
 *   queued >= high   wait one period (the device has enough; the clock is
 *                    not advanced, so a stalled device stops rendering
 *                    at high and nothing is dropped)
 *   queued <= low    render ahead of the clock, but no further ahead of it
 *                    than the queue can hold (high samples), so a device
 *                    that stops consuming cannot run the APU ahead of guest
 *                    time. (Bounding it by one device buffer instead holds
 *                    the queue under any low mark larger than a buffer: the
 *                    clock then admits one period per period and the queue
 *                    never climbs.)
 *   otherwise        one period per EP_FRAME_US of host clock, counted
 *                    from now rather than from a schedule a render-ahead
 *                    pushed forward
 *
 * A clock that has fallen more than a period behind (after a stall, or the
 * first call) restarts from now instead of rendering the backlog in a burst. */
int64_t mcpx_apu_pace_step(MCPXAPUState *d, int64_t now_us)
{
    int64_t ahead_us = 0;
    int mid_band = 0;

    if (d->ep_frame_div % 8)
        return 0;

    if (dev_paces()) {
        int q    = xa2_queued_samples();
        int low  = d->monitor.queued_bytes_low / SAMPLE_BYTES;
        int high = d->monitor.queued_bytes_high / SAMPLE_BYTES;
        if (q >= high)
            return EP_FRAME_US;
        if (q <= low)
            ahead_us = (int64_t)high * EP_FRAME_US / MIXER_FRAME_SAMPLES;
        else
            mid_band = 1;
    }

    /* A run that does not wait for the clock moves it a frame at a time:
     * the periods of the time skipped are rendered one after another (up to
     * a quarter of a second's), so the APU's time stays the title's. */
    if (d->next_frame_time_us == 0 ||
        now_us - d->next_frame_time_us
            > (xbox_TimeWarpOn() ? 250000 : EP_FRAME_US))
        d->next_frame_time_us = now_us;

    /* In the band the lead a render-ahead built is already in the queue;
     * keeping it in the schedule as well would idle until the queue had
     * drained it. One period per period from here holds the level. */
    if (mid_band && d->next_frame_time_us - now_us > EP_FRAME_US)
        d->next_frame_time_us = now_us + EP_FRAME_US;

    if (d->next_frame_time_us - now_us > ahead_us)
        return d->next_frame_time_us - now_us - ahead_us;

    d->next_frame_time_us += EP_FRAME_US;
    return 0;
}

static void throttle(MCPXAPUState *d)
{
    int64_t start_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);

    while ((!d->pause_requested && !d->host_paused) || g_spk.active || g_cue.active) {
        int64_t wait_us = mcpx_apu_pace_step(d, guest_clock_us());
        if (wait_us <= 0)
            break;
        /* The pace renders a whole 256-sample EP period at once and then
         * sleeps up to 5.33 ms. What the title starts during that sleep is
         * reported now, not at the next period: a voice it turned off gets
         * its idle-voice trap as the hardware VP's next 32-sample frame
         * would give it (mcpx_apu_vp_idle_scan), and a notification raised
         * (a VOICE_OFF's SSLA_DONE, the trap) becomes the interrupt at once,
         * as xemu's frame thread raises it after every frame
         * (hw/xbox/mcpx/apu/apu.c, "if (d->set_irq)"). DirectSound's
         * StopEx-and-wait spins on Sleep(0) until its service routine has
         * seen the voice go idle: Burnout 3 stopping two crash sounds spent
         * ~10 ms of guest-main there, a late frame on the Deck (BO-78).
         * Only while the pipeline runs, as se_frame does. */
        {
            uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
            if (GET_MASK(qatomic_read(&d->regs[NV_PAPU_SECTL]),
                         NV_PAPU_SECTL_XCNTMODE) != NV_PAPU_SECTL_XCNTMODE_OFF
                && !(fectl & NV_PAPU_FECTL_FEMETHMODE_HALTED)
                && !g_test_tone.active && !g_spk.active && !CUE_PAUSED(d))
                mcpx_apu_vp_idle_scan(d);
        }
        if (d->set_irq) {
            mcpx_apu_frame_irq(d);
            apu_deliver_irq(d);
            continue;
        }
        /* The wait is the host's; a guest clock that may be moved under it
         * is looked at again every millisecond. */
        if (xbox_TimeWarpOn() && wait_us > 1000)
            wait_us = 1000;
        qemu_cond_timedwait(&d->cond, &d->lock,
                            (int)((wait_us + 999) / 1000));
    }

    d->sleep_acc_us += (int)(qemu_clock_get_us(QEMU_CLOCK_REALTIME) - start_us);
}

/* ============================================================
 * se_frame - Process one audio frame (VP -> GP -> EP pipeline)
 * ============================================================ */

static void se_frame(MCPXAPUState *d)
{
    mcpx_apu_update_dsp_preference(d);
    mcpx_debug_begin_frame();
    g_dbg.gp_realtime = d->gp.realtime;
    g_dbg.ep_realtime = d->ep.realtime;

    int64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int64_t elapsed_ms = now_ms - d->frame_count_time_ms;
    if (elapsed_ms >= 1000) {
        g_dbg.utilization = 1.0f - d->sleep_acc_us / (elapsed_ms * 1000.0f);
        g_dbg.frames_processed = (int)(d->frame_count * 1000.0 / elapsed_ms + 0.5);
        d->frame_count_time_ms = now_ms;
        d->frame_count = 0;
        d->sleep_acc_us = 0;
    }
    d->frame_count++;
    apu_irq_stats.se_frames++;

    /* Buffer for all mixbins for this frame */
    float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    memset(mixbins, 0, sizeof(mixbins));

    mcpx_apu_vp_frame(d, mixbins);
    mcpx_apu_dsp_frame(d, mixbins);
    mcpx_apu_xgscnt_advance(d, NUM_SAMPLES_PER_FRAME);
    mcpx_apu_monitor_frame(d);

    d->ep_frame_div++;

    mcpx_debug_end_frame();
}

/* ============================================================
 * APU frame thread (background processing)
 * ============================================================ */

void xbox_log_thread_role(const char *role, uint32_t routine);

static int s_frame_thread_done;      /* the frame thread has left its loop (atomic) */
static int s_xcnt_seen_on;           /* the title has had the sample counters on */
static int64_t s_xcnt_off_since;     /* realtime ms they went off, 0: on */
#define XCNT_OFF_MS 20
static int s_frame_thread_started;

/* A stretch without a frame (APU_GAP_WARN_US) is reported with what the
 * thread was doing meanwhile (upstream f2c43ea). No frame means no idle-voice
 * trap, so a title that stops a voice and waits for it to be retired
 * (DirectSound's StopEx, then GetStatus) waits all of it: upstream saw a
 * 102 ms stop freeze Burnout 3 once in ~5000. At most APU_GAP_WARN_MAX lines.
 * The start is the host's clock in ms, as other host-timed logs. */
#define APU_GAP_WARN_US 20000
#define APU_GAP_WARN_MAX 50

typedef struct {
    int64_t from_us;            /* the last frame; 0 after an idle pause */
    int64_t slept_us;           /* in throttle since */
    unsigned trapped, passes;
} ApuFrameGap;

static void apu_frame_gap_check(ApuFrameGap *g, int64_t now_us)
{
    static int shown;

    if (g->from_us && now_us - g->from_us > APU_GAP_WARN_US
            && shown < APU_GAP_WARN_MAX) {
        fprintf(stderr, "[APU] no frame for %.1f ms from %.3f ms: %u passes,"
                        " front end trapped %u, throttle slept %.1f ms,"
                        " %d queued now%s\n",
                (now_us - g->from_us) / 1000.0, g->from_us / 1000.0,
                g->passes, g->trapped, g->slept_us / 1000.0,
                xa2_is_active() ? xa2_queued_samples() : -1,
                ++shown == APU_GAP_WARN_MAX ? " (no more shown)" : "");
    }
    g->from_us = now_us;
    g->slept_us = 0;
    g->trapped = g->passes = 0;
}

static void *mcpx_apu_frame_thread(void *arg)
{
    MCPXAPUState *d = MCPX_APU_DEVICE(arg);
    /* Named (the OS, the hang report; on Android the hot threads' ADPF
     * session and the big cores, android_perf.c). Unnamed it carried the
     * name of the thread that made it: "Thread-8" on a phone. */
    xbox_log_thread_role("mcpx-apu", 0);
    ApuFrameGap gap = { 0 };
    qemu_mutex_lock(&d->lock);

    while (!qatomic_read(&d->exiting)) {
        if (!g_spk.active && !g_cue.active && (d->host_paused
            || (d->pause_requested && !g_test_tone.active && !g_mixer_active_count))) {
            gap.from_us = 0;
            d->is_idle = true;
            if (dev_paces())
                xa2_expect_drain();     /* a pause, not an underrun */
            hs_rebase();
            qemu_cond_signal(&d->idle_cond);
            qemu_cond_wait(&d->cond, &d->lock);
            d->is_idle = false;
            continue;
        }

        /* Always run the audio output loop — the software mixer and test tone
         * need continuous frame delivery regardless of APU register state.
         * The VP/DSP pipeline (se_frame) only runs when registers allow it. */
        int64_t throttle_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        uint64_t tl0 = xbox_TlNow();          /* RECOMP_TRACE=timeline */
        throttle(d);
        uint64_t tl1 = tl0 ? xbox_HostNowNs() : 0;
        if (tl0)
            xbox_TlSpan("apu throttle", tl0, tl1, 0);
        int64_t pass_us = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        gap.slept_us += pass_us - throttle_us;
        gap.passes++;
        int div0 = d->ep_frame_div;

        /* The doorbell ack stands in for the GP DSP, which on hardware runs
         * whatever the front end is doing. Tying it to se_frame stopped it
         * whenever FECTL was trapped or halted, and DirectSound then waits
         * forever to post its next command: Burnout 3 stalls in
         * sub_002F805E polling the same doorbell it was acked on at init. */
        mcpx_apu_dsp_ack_poll(d);

        int xcntmode = GET_MASK(qatomic_read(&d->regs[NV_PAPU_SECTL]),
                                NV_PAPU_SECTL_XCNTMODE);
        uint32_t fectl = qatomic_read(&d->regs[NV_PAPU_FECTL]);
        bool apu_active = (xcntmode != NV_PAPU_SECTL_XCNTMODE_OFF) &&
                          !(fectl & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) &&
                          !(fectl & NV_PAPU_FECTL_FEMETHMODE_HALTED);

        bool fe_trapped = (xcntmode != NV_PAPU_SECTL_XCNTMODE_OFF) &&
                          (fectl & NV_PAPU_FECTL_FEMETHMODE_TRAPPED) &&
                          !g_test_tone.active && !g_spk.active && !CUE_PAUSED(d);

        /* The sample counters stopped for a moment (SECTL XCNTMODE off) by a
         * title that has had its APU going: MechAssault 2's DirectSound
         * writes SECTL 0F -> 07 -> 0F many times a second around its voice
         * updates, and the off spells covered ~30% of the frame thread's
         * frames. Each went to the lightweight branch: a period of digital
         * zero handed to the device, 50-60 a second, a constant crackle
         * [measured: RECOMP_AUDIO_WAV, 3833 holes of 1-3 periods in 137 s].
         * Waiting the spells out instead (no frame, as for a trapped front
         * end) starved the device: the title waits on the APU while the
         * counters are off, so the frame thread fell to 70% of real time
         * (10794 underruns). So a short spell is rendered through as if the
         * counters ran -- on the console the EP's output does not stop for
         * them either: 11 holes, 0 underruns, real time [same run]. Off for
         * longer than XCNT_OFF_MS it is the title stopping its APU, and the
         * lightweight branch has it as before. */
        if (xcntmode != NV_PAPU_SECTL_XCNTMODE_OFF) {
            s_xcnt_seen_on = 1;
            s_xcnt_off_since = 0;
        } else if (s_xcnt_seen_on && !(fectl & (NV_PAPU_FECTL_FEMETHMODE_TRAPPED |
                                                 NV_PAPU_FECTL_FEMETHMODE_HALTED))) {
            int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
            if (!s_xcnt_off_since)
                s_xcnt_off_since = now;
            if (now - s_xcnt_off_since < XCNT_OFF_MS) {
                apu_active = true;
                apu_irq_stats.xcnt_off_frames++;
            }
        }

        hs_trap(fe_trapped);
        gap.trapped += fe_trapped;

        if (g_spk.active) {
            spk_test_frame(d);
        } else if (CUE_PAUSED(d)) {
            /* A menu sound while the title is paused: the cue alone. */
            mcpx_apu_monitor_frame(d);
            d->ep_frame_div++;
        } else if (apu_active && !g_test_tone.active) {
            /* Full pipeline: VP voices → DSP → monitor → waveOut */
            if (xbox_ProfOn()) {
                long long t0 = xbox_ProfNowUs();
                se_frame(d);
                xbox_ProfCount(XBOX_PROF_SE_FRAME, xbox_ProfNowUs() - t0);
            } else {
                se_frame(d);
            }
        } else if (fe_trapped) {
            /* The title has the APU on, but the front end is trapped (a voice
             * went idle under FETFORCE1) and stays so until DirectSound's
             * service routine clears FECTL. No frame is produced meanwhile,
             * as in xemu, which waits here and re-checks: the device queue
             * holds what is already paced into it. This used to fall through
             * to the lightweight branch, which advances the frame counter
             * and hands the device a period with this frame's 32 samples
             * silent -- one hole per trapped frame, four or five in a row
             * when the routine ran a DPC later (BLiNX 2: 32-160 samples of
             * digital zero in the music every few seconds). The interrupt is
             * delivered below; the wait is after it. */
            apu_irq_stats.fe_trapped_frames++;
            fe_trap_watch(d);
        } else {
            /* Lightweight: just monitor frame (test tone + software mixer) */
            mcpx_apu_monitor_frame(d);
            d->ep_frame_div++;
        }
        if (d->ep_frame_div != div0)
            apu_frame_gap_check(&gap, pass_us);

        /* What xemu's frame thread does after each frame: turn a pending
         * notification (set by the voice processor or a trapped method) into
         * the interrupt line. Nothing here ever did, so the line never rose
         * even before there was anything to deliver it to. */
        mcpx_apu_frame_irq(d);
        if (!fe_trapped)
            s_fe_trap_since = 0;
        apu_deliver_irq(d);
        if (tl1)                        /* the frame's work, arg its number */
            xbox_TlSpan("apu frame", tl1, xbox_HostNowNs(), (uint32_t)d->ep_frame_div);

        /* Let the guest in once per frame.
         *
         * The thread holds d->lock for its whole loop and only drops it inside
         * throttle()'s wait. Once voices really play, processing can run
         * behind real time, throttle never waits, and the lock is never
         * released -- while every VOICE_ON/OFF/RELEASE the title writes needs
         * it (voice_lock). A critical section is not fair, so the title's
         * thread starved there indefinitely: Burnout 3 froze on its vehicle
         * select, blocked in voice_lock at raised IRQL, which in turn held
         * off every USB interrupt. */
        qemu_mutex_unlock(&d->lock);
        SwitchToThread();
        qemu_mutex_lock(&d->lock);
        if (fe_trapped &&
            (qatomic_read(&d->regs[NV_PAPU_FECTL]) &
             NV_PAPU_FECTL_FEMETHMODE_TRAPPED)) {
            /* Still trapped after the delivery (held off at raised IRQL, or
             * cleared from a DPC): give the title a millisecond with the lock
             * dropped rather than spinning on it. */
            qemu_cond_timedwait(&d->cond, &d->lock, 1);
        }
    }

    qemu_mutex_unlock(&d->lock);
    qatomic_set(&s_frame_thread_done, 1);
    return NULL;
}

/* The way out (recomp_exit_hook.h, BO-206): the frame thread stops before the
 * window layer takes SDL, and the audio device with it, down; until then it
 * kept queueing to a device that was gone ("Invalid audio device ID", ten
 * lines at a quit on Windows). It is told to leave its loop and given up to
 * 500 ms; a thread that has not left by then is left alone (the process ends
 * next). The state stays allocated: the title's threads still write the
 * registers until the process is gone. */
#define APU_QUIT_WAIT_MS 500

static void apu_quit_hook(int stage)
{
    MCPXAPUState *d = g_state;
    int waited = 0, locked = 0;

    if (stage != RECOMP_QUIT_HELPERS || !d || !s_frame_thread_started
        || qatomic_read(&s_frame_thread_done))
        return;
    /* The lock is the thread's for its whole loop but for a moment each
     * frame; never waited on for good. */
    while (!(locked = TryEnterCriticalSection(&d->lock.cs) != 0) && waited < APU_QUIT_WAIT_MS) {
        Sleep(1);
        waited++;
    }
    if (locked) {
        qatomic_set(&d->exiting, true);
        qemu_cond_broadcast(&d->cond);
        qemu_mutex_unlock(&d->lock);
    }
    while (!qatomic_read(&s_frame_thread_done) && waited < APU_QUIT_WAIT_MS) {
        Sleep(1);
        waited++;
    }
    if (qatomic_read(&s_frame_thread_done)) {
        qemu_thread_join(&d->apu_thread);
        s_frame_thread_started = 0;
        XR_NOTICE("[APU] frame thread stopped before the audio device closes (%d ms)\n", waited);
    } else {
        XR_ERROR("[APU] the frame thread did not stop in %d ms; the audio device closes under it\n",
                 waited);
    }
}

/* The in-game overlay's pause (kernel_pause.h): the frame thread idles as
 * for pause_requested, but the title's own register writes (which clear
 * pause_requested to start the APU) do not wake it, and the software mixer's
 * keep-alive does not override it. Resume signals it awake. */
static void apu_host_pause(int paused)
{
    MCPXAPUState *d = g_state;

    if (!d)
        return;
    qemu_mutex_lock(&d->lock);
    d->host_paused = paused != 0;
    qemu_cond_broadcast(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

/* ============================================================
 * Wait for idle / resume helpers
 * ============================================================ */

static void mcpx_apu_wait_for_idle(MCPXAPUState *d)
{
    d->pause_requested = true;
    qemu_cond_signal(&d->cond);
    while (!d->is_idle) {
        qemu_cond_wait(&d->idle_cond, &d->lock);
    }
}

static void mcpx_apu_resume(MCPXAPUState *d)
{
    d->pause_requested = false;
    qemu_cond_signal(&d->cond);
}

/* ============================================================
 * Reset
 * ============================================================ */

static void mcpx_apu_reset_locked(MCPXAPUState *d)
{
    memset(d->regs, 0, sizeof(d->regs));
    mcpx_apu_vp_reset(d);

    /* Nothing of the GP or EP to reset: no DSP program runs (apu_dsp.c). */
    d->set_irq = false;
}

/* ============================================================
 * Public API: Init / Shutdown
 * ============================================================ */

MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr)
{
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(MCPXAPUState));
    if (!d) {
        XR_ERROR( "[APU] Failed to allocate MCPXAPUState\n");
        return NULL;
    }

    g_apu_ram_ptr = ram_ptr;
    g_state = d;
    d->ram_ptr = ram_ptr;

    /* RECOMP_DEBUG=apu_solo=<voice>: mute every other voice in the mix, for
     * telling which voice a sound (or a noise) comes from. */
    {
        const char *solo = recomp_env(RENV_APU_SOLO);
        if (solo && *solo) {
            g_dbg_voice_monitor = atoi(solo);
            fprintf(stderr, "[APU] solo: only voice %d is mixed\n",
                    g_dbg_voice_monitor);
        }
    }

    d->set_irq = false;
    d->exiting = false;
    d->is_idle = false;
    d->pause_requested = true;
    d->host_paused = false;
    xbox_HostPauseListener(apu_host_pause);

    qemu_mutex_init(&d->lock);
    qemu_mutex_lock(&d->lock);
    qemu_cond_init(&d->cond);
    qemu_cond_init(&d->idle_cond);

    /* RECOMP_APU_TRACE reporter: here, not on the first trapped access. */
    apu_hook_trace_start();

    /* Init VP (voice processor) */
    mcpx_apu_vp_init(d);

    /* Init DSP (GP/EP - stubbed) */
    mcpx_apu_dsp_init(d);

    /* Init software mixer for DirectSound bridge */
    mixer_init();

    /* Init monitor (waveOut output) */
    Error *local_err = NULL;
    mcpx_apu_monitor_init(d, &local_err);
    if (local_err) {
        warn_reportf_err(local_err, "mcpx_apu_monitor_init failed: ");
    }

    /* Start background frame thread */
    qemu_thread_create(&d->apu_thread, "mcpx.apu_thread",
                       mcpx_apu_frame_thread, d, QEMU_THREAD_JOINABLE);
    s_frame_thread_started = 1;
    recomp_quit_hook_add(apu_quit_hook);
    mcpx_apu_wait_for_idle(d);
    qemu_mutex_unlock(&d->lock);

    fprintf(stderr, "[APU] MCPX APU initialized (standalone)\n");
    fprintf(stderr, "[APU]   RAM pointer: %p\n", (void *)ram_ptr);
    fprintf(stderr, "[APU]   MMIO base: 0xFE800000 (512KB)\n");
    fprintf(stderr, "[APU]   VP: %d max voices, %d samples/frame\n",
            MCPX_HW_MAX_VOICES, NUM_SAMPLES_PER_FRAME);
    return d;
}

void mcpx_apu_shutdown(MCPXAPUState *d)
{
    if (!d) return;

    fprintf(stderr, "[APU] Shutting down MCPX APU...\n");

    qemu_mutex_lock(&d->lock);
    mcpx_apu_wait_for_idle(d);
    qatomic_set(&d->exiting, true);
    qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);

    qemu_thread_join(&d->apu_thread);
    mcpx_apu_vp_finalize(d);
    mcpx_apu_monitor_finalize(d);

    free(d);
    g_state = NULL;
    fprintf(stderr, "[APU] Shutdown complete\n");
}

/* ============================================================
 * VP MMIO handlers (sub-region at +0x20000)
 *
 * These are called when the game writes to the VP PIO registers
 * to configure voices, SSL, etc.
 * ============================================================ */

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size);
void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size);

/* Dispatch a VP-region access (offset 0x20000-0x2FFFF from APU base) */
void mcpx_apu_dispatch_mmio(MCPXAPUState *d, hwaddr addr, uint64_t val,
                             unsigned int size, bool is_write)
{
    if (addr >= 0x20000 && addr < 0x30000) {
        /* VP region */
        hwaddr vp_addr = addr - 0x20000;
        if (is_write) {
            mcpx_apu_vp_write(d, vp_addr, val, size);
        }
        /* VP reads handled by caller if needed */
    } else if (addr < 0x20000) {
        /* Main APU registers */
        if (is_write) {
            mcpx_apu_write(d, addr, val, size);
        }
    }
    /* GP (0x30000) and EP (0x50000) regions ignored for now */
}

/* ============================================================
 * Public MMIO API (called from VEH or MMIO hook)
 * addr is offset from APU base (0xFE800000)
 * ============================================================ */

/* RECOMP_ORACLE_CAP (apu_oracle_cap.c). */
int apu_ocap_on(void);
void apu_ocap_mmio(uint32_t addr, uint32_t val, unsigned size, int is_write);

uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size)
{
    if (!d) return 0;
    if (addr >= 0x30000 && apu_ocap_on())
        apu_ocap_mmio((uint32_t)addr, 0, size, 0);
    if (addr >= 0x20000 && addr < 0x30000) {
        return mcpx_apu_vp_read(d, addr - 0x20000, size);
    } else if (addr < 0x20000) {
        return mcpx_apu_read(d, (hwaddr)addr, size);
    }
    return 0;
}

void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val, unsigned int size)
{
    if (!d) return;
    if (addr >= 0x2000 && apu_ocap_on())
        apu_ocap_mmio((uint32_t)addr, (uint32_t)val, size, 1);
    mcpx_apu_dispatch_mmio(d, (hwaddr)addr, val, size, true);
}

/* ============================================================
 * APU Test Tone - Direct waveOut sine generator
 *
 * Bypasses the VP pipeline entirely and writes a 440Hz sine wave
 * directly to the monitor frame_buf. This verifies that waveOut
 * output works correctly.
 * ============================================================ */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

void mcpx_apu_play_test_tone(MCPXAPUState *d)
{
    if (!d) {
        fprintf(stderr, "[APU-TEST] No APU state\n");
        return;
    }

    if (g_test_tone.active) {
        /* Toggle off */
        g_test_tone.active = false;
        fprintf(stderr, "[APU-TEST] Test tone OFF\n");
        return;
    }

    /* 440Hz at 48kHz sample rate */
    g_test_tone.phase = 0.0;
    g_test_tone.phase_inc = 2.0 * M_PI * 440.0 / 48000.0;
    g_test_tone.amplitude = 6000;  /* ~18% of full scale */
    g_test_tone.active = true;

    /* Make sure waveOut is running - enable SECTL and resume APU thread */
    qemu_mutex_lock(&d->lock);
    d->regs[NV_PAPU_SECTL] = NV_PAPU_SECTL_XCNTMODE & ~NV_PAPU_SECTL_XCNTMODE_OFF;
    d->regs[NV_PAPU_FECTL] = NV_PAPU_FECTL_FEMETHMODE_FREE_RUNNING;
    /* Initialize empty voice lists so VP frame doesn't crash */
    d->regs[NV_PAPU_TVL2D] = 0xFFFF;
    d->regs[NV_PAPU_TVL3D] = 0xFFFF;
    d->regs[NV_PAPU_TVLMP] = 0xFFFF;
    mcpx_apu_resume(d);
    qemu_mutex_unlock(&d->lock);

    fprintf(stderr, "[APU-TEST] Test tone ON - 440Hz sine, amplitude=%d\n",
            g_test_tone.amplitude);
}

/* ============================================================
 * Software mixer - mixes DirectSound buffers to waveOut
 *
 * This bypasses the VP hardware voice pipeline entirely.
 * DirectSound buffers register PCM data here, and the APU
 * frame thread mixes them into the monitor frame_buf.
 * ============================================================ */

static void mixer_init(void)
{
    if (g_mixer_initialized) return;
    InitializeCriticalSection(&g_mixer_cs);
    memset(g_mixer_voices, 0, sizeof(g_mixer_voices));
    g_mixer_initialized = true;
}

int apu_mixer_alloc_voice(void)
{
    if (!g_mixer_initialized) mixer_init();
    EnterCriticalSection(&g_mixer_cs);
    for (int i = 0; i < APU_MIXER_MAX_VOICES; i++) {
        if (!g_mixer_voices[i].active && !g_mixer_voices[i].pcm_data) {
            g_mixer_voices[i].volume = 1.0f;
            g_mixer_voices[i].sample_rate = 44100;
            g_mixer_voices[i].num_channels = 2;
            LeaveCriticalSection(&g_mixer_cs);
            return i;
        }
    }
    LeaveCriticalSection(&g_mixer_cs);
    return -1;
}

void apu_mixer_free_voice(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    apu_mixer_stop(slot);
    g_mixer_voices[slot].pcm_data = NULL;
    g_mixer_voices[slot].pcm_bytes = 0;
    g_mixer_voices[slot].play_offset = 0;
    LeaveCriticalSection(&g_mixer_cs);
}

APUMixerVoice *apu_mixer_get_voice(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return NULL;
    return &g_mixer_voices[slot];
}

int apu_mixer_set_position(int slot, uint32_t byte_offset)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return 0;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    uint32_t frame_bytes = v->num_channels * sizeof(int16_t);
    int valid = (v->num_channels == 1 || v->num_channels == 2) &&
                byte_offset < v->pcm_bytes &&
                byte_offset / frame_bytes < v->pcm_bytes / frame_bytes;
    if (valid) v->play_offset = ((uint64_t)(byte_offset / frame_bytes)) << 16;
    LeaveCriticalSection(&g_mixer_cs);
    return valid;
}

void apu_mixer_get_state(int slot, uint32_t *byte_offset, int *active, int *looping)
{
    if (byte_offset) *byte_offset = 0;
    if (active) *active = 0;
    if (looping) *looping = 0;
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    if (byte_offset) *byte_offset = (uint32_t)(v->play_offset >> 16) *
                                    v->num_channels * sizeof(int16_t);
    if (active) *active = v->active;
    if (looping) *looping = v->active && v->looping;
    LeaveCriticalSection(&g_mixer_cs);
}

void apu_mixer_play(int slot, int looping)
{
    if (g_audio_muted) return;
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    APUMixerVoice *v = &g_mixer_voices[slot];
    if (!v->pcm_data || (v->num_channels != 1 && v->num_channels != 2) ||
        v->pcm_bytes < v->num_channels * sizeof(int16_t)) {
        LeaveCriticalSection(&g_mixer_cs);
        return;
    }
    v->looping = looping;
    if (!v->active) InterlockedIncrement((volatile LONG *)&g_mixer_active_count);
    v->active = 1;

    static int play_log_count = 0;
    if (play_log_count < 20) {
        fprintf(stderr, "[APU-MIX] Play voice %d: %u bytes, %u ch, %u Hz, vol=%.2f, loop=%d\n",
                slot, v->pcm_bytes, v->num_channels, v->sample_rate, v->volume, looping);
        play_log_count++;
    }
    LeaveCriticalSection(&g_mixer_cs);

    /* The frame thread takes the APU lock before the mixer lock. */
    extern MCPXAPUState *g_state;
    if (g_state) {
        qemu_mutex_lock(&g_state->lock);
        g_state->pause_requested = false;
        qemu_cond_signal(&g_state->cond);
        qemu_mutex_unlock(&g_state->lock);
    }
}

void apu_mixer_stop(int slot)
{
    if (slot < 0 || slot >= APU_MIXER_MAX_VOICES) return;
    EnterCriticalSection(&g_mixer_cs);
    if (g_mixer_voices[slot].active) {
        g_mixer_voices[slot].active = 0;
        InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
    }
    LeaveCriticalSection(&g_mixer_cs);
}

/* Mix all active voices into frame_buf. Called from mcpx_apu_monitor_frame.
 * Keep 16 fractional bits in a wide offset so buffers can exceed 65536 frames. */
static void mixer_render(int16_t frame_buf[][2], int num_samples)
{
    if (!g_mixer_initialized) return;
    EnterCriticalSection(&g_mixer_cs);

    for (int v = 0; v < APU_MIXER_MAX_VOICES; v++) {
        APUMixerVoice *voice = &g_mixer_voices[v];
        if (!voice->active || !voice->pcm_data || voice->pcm_bytes == 0)
            continue;

        uint32_t total_frames = voice->pcm_bytes / sizeof(int16_t);
        if (voice->num_channels == 2) total_frames /= 2;
        if (total_frames == 0) continue;

        /* Fixed-point 16.16 increment per output sample */
        uint64_t inc = ((uint64_t)voice->sample_rate << 16) / 48000;
        uint64_t pos = voice->play_offset;
        uint64_t end = (uint64_t)total_frames << 16;
        float vol = voice->volume;

        for (int i = 0; i < num_samples; i++) {
            uint32_t src_frame = pos >> 16;

            if (src_frame >= total_frames) {
                if (voice->looping) {
                    pos %= end;
                    src_frame = (uint32_t)(pos >> 16);
                } else {
                    pos = 0;
                    voice->active = 0;
                    InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
                    break;
                }
            }

            int32_t left, right;
            if (voice->num_channels >= 2) {
                left  = (int32_t)(voice->pcm_data[src_frame * 2] * vol);
                right = (int32_t)(voice->pcm_data[src_frame * 2 + 1] * vol);
            } else {
                left = right = (int32_t)(voice->pcm_data[src_frame] * vol);
            }

            /* Accumulate (mix) into frame_buf with clamping */
            int32_t mixed_l = frame_buf[i][0] + left;
            int32_t mixed_r = frame_buf[i][1] + right;
            if (mixed_l > 32767) mixed_l = 32767;
            if (mixed_l < -32768) mixed_l = -32768;
            if (mixed_r > 32767) mixed_r = 32767;
            if (mixed_r < -32768) mixed_r = -32768;
            frame_buf[i][0] = (int16_t)mixed_l;
            frame_buf[i][1] = (int16_t)mixed_r;

            pos += inc;
        }

        voice->play_offset = pos;
        uint32_t end_frame = pos >> 16;
        if (end_frame >= total_frames) {
            if (voice->looping) {
                voice->play_offset = pos % end;
            } else if (voice->active) {
                voice->play_offset = 0;
                voice->active = 0;
                InterlockedDecrement((volatile LONG *)&g_mixer_active_count);
            }
        }
    }
    LeaveCriticalSection(&g_mixer_cs);
}

/*
 * apu_voice.c -- the MCPX voice processor (VP) and the front end (FE) that
 * feeds it: the title's PIO methods, the voice lists walked every 32-sample
 * frame, each voice's samples fetched, resampled, enveloped, filtered and
 * summed into the 32 mix bins.
 *
 * AntBox's own file, under the project's MIT licence (LICENSE). It replaces
 * src/apu/apu_vp.c, which was extracted from xemu (LGPL-2.1-or-later) and is
 * gone from this commit on. Written clean room: the behaviour is specified
 * in ANTBOX.md, "Voice processor rewrite" (V1-V17), in our own words, from
 * the hardware measurements published with xemu PR #3105 (raddad772,
 * "MCPX improvements", 2026-10; measured with test programs on a console),
 * and this code was written from that spec. Where the spec says nothing, the
 * old apu_vp.c was run as a black box on the same inputs
 * (tools/apu_vp_compare) and its results kept; no code or comment of xemu or
 * of the PR is here.
 *
 * The parts that were AntBox's own work inside apu_vp.c -- the trapped front
 * end's method queue, PIO_FREE, the VOICE_LOCK wait, the sticky VOICE_OFF,
 * the idle scan, the list-walk guards, the host mixer and leveller hooks, the
 * GP model's return voices and the diagnostics (voice stats, ring monitor,
 * mix study and recorder, position trace) -- carry over with their
 * comments; the commits and forks each came from are named where it is used
 * (all MIT, see NOTICE).
 *
 * Threading: everything here runs under d->lock -- the frame thread holds it
 * for the frame and the idle scan, mcpx_apu_vp_write takes it for each title
 * method -- except mcpx_apu_vp_read's PIO_FREE and the atomic voice-word
 * stores, which say why.
 */

#include "apu_state.h"
#include "recomp_env.h"
#include "../kernel/kernel_prof.h"
#include "apu_bus.h"
#include "apu_level.h"
#include "apu.h"
#include "apu_speakers.h"

#include <time.h>

/* Register fields apu_regs.h does not name (V4): the LFO delay word, the
 * LFO depths, their methods, and the ParaEQ Q and LFO delay switches. */
#define VP_PIO_SET_VOICE_LFO_DELAY      0x00000350
#define VP_PIO_SET_VOICE_LFO_MOD        0x00000370
#define VP_PAVS_PAR_LFO_DELAY           0x00000050
#define VP_PAVS_PAR_LFO_DELAY_A         0x00007FFFu
#define VP_PAVS_PAR_LFO_DELAY_F         0x7FFF0000u
#define VP_PAVS_TAR_LFO_MOD             0x00000070
#define VP_PAVS_TAR_LFO_ENV_A_DELTA     (0x3FFu << 12)
#define VP_PAVS_TAR_LFO_ENV_F_DELTA     (0x3FFu << 22)
#define VP_PAVS_CFG_MISC_LFO_A_DELAYED  (1u << 14)
#define VP_PAVS_CFG_MISC_LFO_F_DELAYED  (1u << 15)
#define VP_PAVS_CFG_MISC_PARAEQ_Q       (7u << 18)

#define FRAME NUM_SAMPLES_PER_FRAME

/* The three voice lists: their top, current and next registers. */
static const struct {
    hwaddr top, current, next;
} s_lists[3] = {
    { NV_PAPU_TVL2D, NV_PAPU_CVL2D, NV_PAPU_NVL2D },
    { NV_PAPU_TVL3D, NV_PAPU_CVL3D, NV_PAPU_NVL3D },
    { NV_PAPU_TVLMP, NV_PAPU_CVLMP, NV_PAPU_NVLMP },
};

/* ============================================================
 * Voice words
 * ============================================================ */

/* A field of voice v's struct in guest RAM (NV_PAPU_VPVADDR, NV_PAVS_SIZE
 * bytes a voice), shifted down. */
static uint32_t vword(MCPXAPUState *d, uint16_t v, hwaddr off, uint32_t mask)
{
    hwaddr at = d->regs[NV_PAPU_VPVADDR] + (hwaddr)v * NV_PAVS_SIZE + off;
    return (ldl_le_phys(address_space_memory, at) & mask) >> ctz32(mask);
}

/* Stores a field, atomically against the other fields of the same word. The
 * frame thread writes a voice's envelope phase and count while the title's
 * methods (VOICE_OFF, PAUSE, RELEASE) write other fields of the same words;
 * a plain read-modify-write lost one of the two: a VOICE_OFF landing between
 * the frame thread's read and write of PAR_STATE came back active, so the
 * voice played its sample out before it went idle, and DirectSound's StopEx,
 * which waits for the idle-voice trap, waited with it (Burnout 3: 79-929 ms,
 * about once in 5000 stops; rtaranu daeac41f). */
static void vword_set(MCPXAPUState *d, uint16_t v, hwaddr off, uint32_t mask,
                      uint32_t val)
{
    hwaddr at = d->regs[NV_PAPU_VPVADDR] + (hwaddr)v * NV_PAVS_SIZE + off;
    volatile LONG *p = (volatile LONG *)mcpx_apu_phys(at);
    LONG was, now;

    do {
        was = *p;
        now = (LONG)(((uint32_t)was & ~mask) | ((val << ctz32(mask)) & mask));
        if (now == was)
            return;                     /* already so: nothing to store */
    } while (InterlockedCompareExchange(p, now, was) != was);
}

static bool voice_is_on(MCPXAPUState *d, uint16_t v)
{
    return vword(d, v, NV_PAVS_VOICE_PAR_STATE,
                 NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE) != 0;
}

/* A byte address in the voices' scatter-gather space (NV_PAPU_VPSGEADDR,
 * one 8-byte entry per 4 KB page, the page's address first) as a physical
 * address. */
static hwaddr sge_resolve(MCPXAPUState *d, uint32_t addr)
{
    hwaddr entry = d->regs[NV_PAPU_VPSGEADDR] + (hwaddr)(addr / TARGET_PAGE_SIZE) * 8;
    return (hwaddr)ldl_le_phys(address_space_memory, entry) + addr % TARGET_PAGE_SIZE;
}

/* ============================================================
 * Notifications, voice off, VOICE_LOCK
 * ============================================================ */

/* Voice v's notifier `which`: its status byte and the "written" byte before
 * it, in the notifier block at NV_PAPU_FENADDR (16 bytes a notifier), and
 * the front end's notify interrupt. */
static void notify(MCPXAPUState *d, uint32_t v, int which)
{
    hwaddr at = d->regs[NV_PAPU_FENADDR] +
                16 * (MCPX_HW_NOTIFIER_BASE_OFFSET + v * MCPX_HW_NOTIFIER_COUNT + which) + 15;

    stb_phys(address_space_memory, at, NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
    stb_phys(address_space_memory, at - 1, 1);
    qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FEVINTSTS | NV_PAPU_ISTS_FENINTSTS);
    d->set_irq = true;
}

/* ---- The lists paused, the front end's sync ---------------------------------
 *
 * DirectSound edits the voice lists between two methods (DS2's sub_0016B13D
 * and BLACK's copy of it at 0x00222405 [verified: disassembly]): 0x10C = 0
 * pauses the lists, 0x104 = 2 asks for a notification once the front end has
 * got there, it polls that for up to 667 turns of 1 us (one frame), edits,
 * and 0x10C = 1 lets the lists go on. It pauses only with the front end
 * running and SECTL's XCNTMODE on. Neither method was known here, so every
 * edit took the whole 667 us and the lists were walked during it.
 *
 * What they do is from recomplicated/xboxrecomp adde6ceb (0x10C) and 8c5f2d4b
 * (0x104), MIT, measured there on a console: the pause clears XCNTMODE (SECTL
 * 0F -> 07), turning the mode on again ends it, and the sync writes the
 * success status of the first notifier at FENADDR within 1 us, sequencer on
 * or off, with no ISTS bit. The code is ours, and one thing is done another
 * way. There the pausing write itself waits for a walk under way to end; here
 * no title thread waits: the sync is what tells DirectSound that the lists
 * are still, so with a walk under way it is answered when that ends
 * (walk_end). A walk holds d->lock except while it waits for a locked voice
 * (voice_wait_unlocked, about 2 ms at most), so only then can a pause land in
 * one; if DirectSound gives up first, it does so as it did before. */
static unsigned s_pauses;               /* pauses, for RECOMP_TRACE=apu */
static unsigned s_pause_waits;          /* frames that waited for the resume */
static unsigned s_pause_overruns;       /* and went on without it */
static unsigned s_syncs, s_syncs_late;  /* syncs, and those a walk held */

static void sync_done(MCPXAPUState *d, uint32_t fenaddr)
{
    (void)d;
    stb_phys(address_space_memory, (hwaddr)fenaddr + 15,
             NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS);
}

static void walk_end(MCPXAPUState *d)
{
    d->vp.walking = false;
    if (d->vp.sync_due)
        sync_done(d, d->vp.sync_fenaddr);
    d->vp.sync_due = false;
}

/* Paused by the method and still off. The mode is looked at too: a SECTL
 * write (which does not take d->lock) landing inside lists_pause could leave
 * the flag set with the sequencer on, and no idle voice would trap again. */
static bool lists_paused(MCPXAPUState *d)
{
    return qatomic_read(&d->vp.lists_paused)
        && (qatomic_read(&d->regs[NV_PAPU_SECTL]) & NV_PAPU_SECTL_XCNTMODE)
               == NV_PAPU_SECTL_XCNTMODE_OFF;
}

static void lists_pause(MCPXAPUState *d, uint32_t arg)
{
    if (arg == 0) {
        if (!lists_paused(d)) {
            d->vp.pause_waited = false;
            s_pauses++;                 /* a new one, not the same said again */
        }
        qatomic_and(&d->regs[NV_PAPU_SECTL], ~(uint32_t)NV_PAPU_SECTL_XCNTMODE);
        qatomic_set(&d->vp.lists_paused, 1);
    } else if (arg == 1) {
        if ((qatomic_read(&d->regs[NV_PAPU_SECTL]) & NV_PAPU_SECTL_XCNTMODE)
                == NV_PAPU_SECTL_XCNTMODE_OFF)
            qatomic_or(&d->regs[NV_PAPU_SECTL], NV_PAPU_SECTL_XCNTMODE_ON);
        qatomic_set(&d->vp.lists_paused, 0);
        qemu_cond_signal(&d->cond);     /* the frame thread may be waiting */
    }
}

/* The frame thread, about to render a frame. The console starts no walk while
 * the lists are paused; a pause lasts as long as a few writes to the lists,
 * so the frame waits for the resume. Once per pause and about a millisecond
 * (the device queue holds tens): a title whose thread is held up in the
 * middle must not hold up the sound, so after that its frames are rendered as
 * those of any short XCNTMODE-off spell are (apu_core.c). A pause that began
 * during the wait (the last one resumed while this thread was waking) gets a
 * millisecond of its own; the waits are whole milliseconds, so the call ends
 * within three at the very most. The wait drops d->lock, which the resume
 * needs. */
#define VP_PAUSE_WAIT_MAX_US 1000

bool mcpx_apu_vp_wait_resume(MCPXAPUState *d)
{
    int64_t start, began, now;
    unsigned pause;

    if (!lists_paused(d) || d->vp.pause_waited
        || qatomic_read(&d->pause_requested) || d->host_paused)
        return false;
    d->vp.pause_waited = true;
    pause = s_pauses;
    start = began = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    do {
        qemu_cond_timedwait(&d->cond, &d->lock, 1);
        now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        if (s_pauses != pause) {        /* another one */
            pause = s_pauses;
            began = now;
            d->vp.pause_waited = true;
        }
    } while (lists_paused(d) && !d->host_paused
             && !qatomic_read(&d->pause_requested) && !qatomic_read(&d->exiting)
             && now - began < VP_PAUSE_WAIT_MAX_US
             && now - start < 2 * VP_PAUSE_WAIT_MAX_US);
    s_pause_waits++;
    if (lists_paused(d))
        s_pause_overruns++;
    return true;
}

/* The host mixer (apu_bus.h): the runtime block of this VP frame, NULL with
 * the mixer off; each voice's turn-on count and, with the mixer or the mix
 * study on, the guest return addresses of who turned it on. */
static struct apu_bus_rt *s_bus_rt;
static int s_bus_audition;              /* this frame: an audition clip loops */
static unsigned s_von_serial[MCPX_HW_MAX_VOICES];
static uint32_t s_von_stack[MCPX_HW_MAX_VOICES][16];
static uint8_t s_von_nstack[MCPX_HW_MAX_VOICES];
static mcpx_apu_voice_tag_fn s_mix_tag_fn;
/* The mix study (RECOMP_MIX_TRACE, below). -1 unread, 0 off. */
static int s_mix_on = -1;
static void mix_trace_on_off(MCPXAPUState *d, unsigned v, int on);

/* A title VOICE_OFF still to be seen by the VP: 1 + the voice's VOICE_ON
 * serial at the off, 0 once checked or turned on again (voice_off_sticky). */
static unsigned s_off_pending[MCPX_HW_MAX_VOICES];
static unsigned long s_off_redone;
/* A voice went off since the last idle scan (mcpx_apu_vp_idle_scan). */
static volatile int s_idle_pending;

/* Off, and its buffer's (or its current segment list's) done notification. */
static void voice_off(MCPXAPUState *d, uint16_t v)
{
    int which = MCPX_HW_NOTIFIER_SSLA_DONE;

    s_idle_pending = 1;
    vword_set(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);
    if (vword(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_DATA_TYPE))
        which += d->vp.ssl[v].ssl_index & 1;
    notify(d, v, which);
}

/* The VP's first look at a voice since the title turned it off (the walk and
 * the idle scan, under d->lock). The hardware has no way from off back to on
 * but VOICE_ON, so a voice found on again with no VOICE_ON since had its off
 * undone behind the VP's back: soaks caught the ACTIVE bit back between the
 * title's VOICE_OFF and the next pass, with every FE method under d->lock, so
 * the store comes from outside the APU model (BO-138). The voice then played
 * to its own end (for good, if it loops) while DirectSound's StopEx-and-wait
 * (Burnout 3's 0x0020B590, Sleep(0) until the buffer stops) held guest-main:
 * mid-race freezes of 0.35-1.6 s. The off stands: the bit is cleared again and
 * the voice traps idle as it would have. The off already raised its
 * notification. */
static void voice_off_sticky(MCPXAPUState *d, uint16_t v)
{
    unsigned p;

    if (v >= MCPX_HW_MAX_VOICES || !(p = s_off_pending[v]))
        return;
    s_off_pending[v] = 0;
    if (p - 1 != s_von_serial[v] || !voice_is_on(d, v))
        return;
    vword_set(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 0);
    s_idle_pending = 1;
    if (++s_off_redone <= 20 || s_off_redone % 100 == 0)
        fprintf(stderr, "[APU] voice %u: the title's VOICE_OFF was undone"
                        " before the next VP pass; cleared again (%lu)\n",
                (unsigned)v, s_off_redone);
}

/* VOICE_LOCK's bitmap. The caller holds d->lock. */
static void voice_lock_set(MCPXAPUState *d, uint16_t v, bool lock)
{
    uint64_t bit = 1ULL << (v % 64);

    if (lock) {
        d->vp.voice_locked[v / 64] |= bit;
    } else {
        d->vp.voice_locked[v / 64] &= ~bit;
        d->vp.lock_wait_exempt[v / 64] &= ~bit;
    }
    qemu_cond_signal(&d->cond);
}

static bool voice_is_locked(MCPXAPUState *d, uint16_t v)
{
    return (qatomic_read(&d->vp.voice_locked[v / 64]) & (1ULL << (v % 64))) != 0;
}

/* How long one VP frame goes on waiting, all voices together, for voices the
 * title has locked (checked before each wait of up to 1 ms, so at most about
 * 3 ms). A title brackets a voice update with VOICE_LOCK(1) ... VOICE_LOCK(0),
 * a few PIO writes apart, so a wait normally ends at the first signal; the
 * bound only matters when the title's thread is preempted mid-update or
 * leaves a voice locked. A frame is 32 samples, 0.67 ms; a few frames' worth
 * is absorbed by the device queue (tens of ms). [guess: not measured in a
 * game yet] */
#define VP_LOCK_WAIT_MAX_US 2000

/* Frames that waited for a locked voice, and waits the bound cut short: for
 * the tests and RECOMP_TRACE=apu. */
static unsigned s_lock_waits, s_lock_wait_timeouts;

/* The frame does not mix a voice the title has locked: mixed mid-update, a
 * voice plays half-changed (new pitch with the old buffer, say), and what the
 * frame writes back to it (CBO, the envelope) can overwrite what the title
 * has just set. It waits in 1 ms steps on d->cond (the title's VOICE_LOCK
 * writes take d->lock, which the timed wait drops, and voice_lock_set
 * signals). Ideas from spriteice/xboxrecomp ed3345e and apexJCL/xboxrecomp
 * 25de848 (MIT): a wait without a bound would stop the whole mix behind one
 * voice a title leaves locked, so a frame waits at most VP_LOCK_WAIT_MAX_US
 * and a voice still locked then is mixed as it stands and not waited for
 * again until the title unlocks it; otherwise every frame after would cost
 * the bound, three times its own length. A pause or exit gives up the wait
 * at once. The caller holds d->lock; *start is the frame's first wait (0:
 * none yet). */
static void voice_wait_unlocked(MCPXAPUState *d, uint16_t v, int64_t *start)
{
    uint64_t bit = 1ULL << (v % 64);
    bool waited = false;

    while (voice_is_locked(d, v)) {
        int64_t now;
        if (d->vp.lock_wait_exempt[v / 64] & bit)
            break;
        if (qatomic_read(&d->pause_requested) || qatomic_read(&d->exiting))
            break;
        now = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
        if (!*start)
            *start = now;
        if (now - *start >= VP_LOCK_WAIT_MAX_US) {
            d->vp.lock_wait_exempt[v / 64] |= bit;
            if (++s_lock_wait_timeouts <= 8)
                fprintf(stderr, "[APU] voice %u stayed locked for %lld us; "
                        "mixed as it stands until the title unlocks it\n",
                        (unsigned)v, (long long)(now - *start));
            break;
        }
        waited = true;
        qemu_cond_timedwait(&d->cond, &d->lock, 1);
    }
    if (waited)
        s_lock_waits++;
}

/* ============================================================
 * Fixed tables: attenuation (V1) and the interpolator (V6)
 * ============================================================ */

static uint32_t s_db_node[64];          /* gain at each whole dB */
static float s_lagrange[257][APU_INTERP_POINTS];
static int s_tables_ready;

static void tables_build(void)
{
    if (s_tables_ready)
        return;
    for (int k = 0; k <= 48; k++)
        s_db_node[k] = (uint32_t)floor(4095.0 * pow(10.0, -k / 20.0) + 0.5);
    for (int k = 49; k < 64; k++)
        s_db_node[k] = s_db_node[48] * (uint32_t)(63 - k) / 15u;

    /* Row r: the weights of the samples at -3..+4 for a cursor r/256 of the
     * way from the centre sample to the next. */
    for (int r = 0; r <= 256; r++) {
        double t = r / 256.0;
        for (int i = 0; i < APU_INTERP_POINTS; i++) {
            int node = i - APU_INTERP_CENTRE;
            double w = 1.0;
            for (int j = 0; j < APU_INTERP_POINTS; j++) {
                int other = j - APU_INTERP_CENTRE;
                if (other != node)
                    w *= (t - other) / (double)(node - other);
            }
            s_lagrange[r][i] = (float)(round(w * 65536.0) / 65536.0);
        }
    }
    s_tables_ready = 1;
}

/* An attenuation in 1/64 dB as a gain in 1/16384 (V1). */
static uint32_t gain_of_attenuation(int att)
{
    uint32_t n0, n1;

    if (att <= 0)
        return 16384;
    if (att >= 63 * 64)
        return 0;
    n0 = s_db_node[att / 64];
    n1 = s_db_node[att / 64 + 1];
    return (256u * n0 - 4u * (n0 - n1) * (uint32_t)(att % 64)) >> 6;
}

/* ============================================================
 * Front end: the title's methods
 * ============================================================ */

/* Methods that store their argument whole into a word of the current voice
 * (NV_PAPU_FECV). */
static const struct {
    uint32_t method;
    uint32_t word;
} s_voice_word_methods[] = {
    { NV1BA0_PIO_SET_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN },
    { NV1BA0_PIO_SET_VOICE_CFG_FMT,  NV_PAVS_VOICE_CFG_FMT },
    { NV1BA0_PIO_SET_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENV0 },
    { NV1BA0_PIO_SET_VOICE_CFG_ENVA, NV_PAVS_VOICE_CFG_ENVA },
    { NV1BA0_PIO_SET_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV1 },
    { NV1BA0_PIO_SET_VOICE_CFG_ENVF, NV_PAVS_VOICE_CFG_ENVF },
    { NV1BA0_PIO_SET_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC },
    { NV1BA0_PIO_SET_VOICE_TAR_VOLA, NV_PAVS_VOICE_TAR_VOLA },
    { NV1BA0_PIO_SET_VOICE_TAR_VOLB, NV_PAVS_VOICE_TAR_VOLB },
    { NV1BA0_PIO_SET_VOICE_TAR_VOLC, NV_PAVS_VOICE_TAR_VOLC },
    { NV1BA0_PIO_SET_VOICE_LFO_ENV,  NV_PAVS_VOICE_TAR_LFO_ENV },
    { NV1BA0_PIO_SET_VOICE_TAR_FCA,  NV_PAVS_VOICE_TAR_FCA },
    { NV1BA0_PIO_SET_VOICE_TAR_FCB,  NV_PAVS_VOICE_TAR_FCB },
    { VP_PIO_SET_VOICE_LFO_DELAY,    VP_PAVS_PAR_LFO_DELAY },    /* V4 */
    { VP_PIO_SET_VOICE_LFO_MOD,      VP_PAVS_TAR_LFO_MOD },      /* V4 */
};

/* Methods that store their argument into one field of the current voice. */
static const struct {
    uint32_t method;
    uint32_t word, mask;
} s_voice_field_methods[] = {
    { NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA },
    { NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO,  NV_PAVS_VOICE_CUR_PSH_SAMPLE, NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO },
    { NV1BA0_PIO_SET_VOICE_BUF_CBO,      NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO },
    { NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO,  NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO },
    { NV1BA0_PIO_SET_VOICE_TAR_HRTF,     NV_PAVS_VOICE_CFG_HRTF_TARGET, NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE },
};

/* An HRIR tap byte (V14): sign, 3-bit exponent, 4-bit mantissa. */
static float hrir_tap(uint8_t b)
{
    unsigned e = (b >> 4) & 7, m = b & 15;
    float mag = (float)(e ? (16u + m) << (e - 1) : m) / 2048.0f;
    return (b & 0x80) ? -mag : mag;
}

static void hrir_store(MCPXAPUState *d, int tap, uint8_t left, uint8_t right)
{
    int e = d->vp.hrtf.current_entry;

    if (e < 0 || e >= HRTF_ENTRY_COUNT || tap < 0 || tap >= HRTF_NUM_TAPS)
        return;
    d->vp.hrtf.entries[e].hrir[0][tap] = hrir_tap(left);
    d->vp.hrtf.entries[e].hrir[1][tap] = hrir_tap(right);
}

/* An envelope's starting phase from VOICE_ON, and the count it starts with:
 * a delay or hold time is counted down in sixteenths, attack and decay count
 * up from 0 (V3). */
static void envelope_start(MCPXAPUState *d, uint16_t v, unsigned phase,
                           uint32_t phase_mask, uint32_t count_mask,
                           hwaddr time_word, hwaddr shape_word)
{
    uint32_t count;

    vword_set(d, v, NV_PAVS_VOICE_PAR_STATE, phase_mask, phase);
    switch (phase) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY:
        count = 16 * vword(d, v, time_word, NV_PAVS_VOICE_CFG_ENV0_EA_DELAYTIME);
        break;
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK:
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY:
        count = 0;
        break;
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD:
        count = 16 * vword(d, v, shape_word, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
        break;
    default:
        return;                         /* the count stays as it was */
    }
    vword_set(d, v, NV_PAVS_VOICE_CUR_ECNT, count_mask, count);
}

static void fe_voice_on(MCPXAPUState *d, uint32_t arg)
{
    uint16_t v = (uint16_t)(arg & NV1BA0_PIO_VOICE_ON_HANDLE);
    unsigned list = GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_LST);
    bool held;

    if (v >= MCPX_HW_MAX_VOICES)
        return;
    s_off_pending[v] = 0;
    held = voice_is_locked(d, v);
    if (!held)
        voice_lock_set(d, v, true);

    /* Into a list: at the top of the one FEAV names, or after the antecedent
     * voice FEAV holds. */
    if (list != NV1BA0_PIO_SET_ANTECEDENT_VOICE_LIST_INHERIT) {
        hwaddr top = s_lists[(list - 1) % 3].top;
        vword_set(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                  NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, d->regs[top]);
        d->regs[top] = v;
    } else {
        uint16_t before = (uint16_t)GET_MASK(d->regs[NV_PAPU_FEAV], NV_PAPU_FEAV_VALUE);
        if (before < MCPX_HW_MAX_VOICES) {
            uint32_t after = vword(d, before, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            vword_set(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                      NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, after);
            vword_set(d, before, NV_PAVS_VOICE_TAR_PITCH_LINK,
                      NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, v);
        }
    }

    vword_set(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
    d->vp.ssl[v].ssl_seg = 0;
    d->vp.ssl[v].ssl_index = 0;
    envelope_start(d, v, GET_MASK(arg, NV1BA0_PIO_VOICE_ON_ENVA),
                   NV_PAVS_VOICE_PAR_STATE_EACUR, NV_PAVS_VOICE_CUR_ECNT_EACOUNT,
                   NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA);
    envelope_start(d, v, GET_MASK(arg, NV1BA0_PIO_VOICE_ON_ENVF),
                   NV_PAVS_VOICE_PAR_STATE_EFCUR, NV_PAVS_VOICE_CUR_ECNT_EFCOUNT,
                   NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF);
    apu_voice_run_clear(&d->vp.voice_run[v]);                    /* V16 */
    vword_set(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE, 1);

    if (!held)
        voice_lock_set(d, v, false);
    s_von_serial[v]++;
    if ((s_mix_on || apu_bus_enabled() || apu_level_active()) && s_mix_tag_fn)
        s_von_nstack[v] = (uint8_t)s_mix_tag_fn(s_von_stack[v], 16);
    else
        s_von_nstack[v] = 0;
    if (s_mix_on)
        mix_trace_on_off(d, v, 1);
}

/* Both envelopes to release, each counting down from its release rate. */
static void fe_voice_release(MCPXAPUState *d, uint32_t arg)
{
    uint16_t v = (uint16_t)(arg & NV1BA0_PIO_VOICE_ON_HANDLE);
    bool held;

    if (v >= MCPX_HW_MAX_VOICES)
        return;
    held = voice_is_locked(d, v);
    if (!held)
        voice_lock_set(d, v, true);
    vword_set(d, v, NV_PAVS_VOICE_CUR_ECNT, NV_PAVS_VOICE_CUR_ECNT_EACOUNT,
              16 * vword(d, v, NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE));
    vword_set(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR,
              NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);
    vword_set(d, v, NV_PAVS_VOICE_CUR_ECNT, NV_PAVS_VOICE_CUR_ECNT_EFCOUNT,
              16 * vword(d, v, NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE));
    vword_set(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EFCUR,
              NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE);
    if (!held)
        voice_lock_set(d, v, false);
}

/* The VP found an idle voice (SE2FE_IDLE_VOICE): with the trap forced on
 * (FETFORCE1), the front end stops and raises its trap interrupt, and the
 * trapped method and its argument wait in FEDECMETH/FEDECPARAM for the ISR.
 * Only a trap writes them: every title method used to as well, and one
 * landing between the ISR's two reads paired the wrong argument with the
 * method (rtaranu 4ac621e0e5e2 / upstream #367, MIT: a Halo crash). With the
 * trap not forced, nothing happens (V16). */
static void order_trap_opened(MCPXAPUState *d);

static void fe_idle_trap(MCPXAPUState *d, uint32_t method, uint32_t v)
{
    static int lose = -1;

    if (!(d->regs[NV_PAPU_FETFORCE1] & NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE))
        return;
    d->regs[NV_PAPU_FEDECMETH] = method;
    d->regs[NV_PAPU_FEDECPARAM] = v;
    d->regs[NV_PAPU_FECTL] = (d->regs[NV_PAPU_FECTL] & ~NV_PAPU_FECTL_FEMETHMODE)
                             | NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    d->regs[NV_PAPU_FECTL] = (d->regs[NV_PAPU_FECTL] & ~NV_PAPU_FECTL_FETRAPREASON)
                             | NV_PAPU_FECTL_FETRAPREASON_REQUESTED;
    order_trap_opened(d);
    apu_irq_stats.traps++;
    /* RECOMP_DEBUG=apu_trap_lose=N: the Nth trap's interrupt is lost, for
     * testing what recovers from that (fe_trap_watch). */
    if (lose < 0) {
        const char *e = recomp_env(RENV_APU_TRAP_LOSE);
        lose = e ? atoi(e) : 0;
    }
    if (lose && --lose == 0) {
        fprintf(stderr, "[APU] apu_trap_lose: this trap's interrupt is lost\n");
        return;
    }
    /* Latched here, once per trap (update_irq does not re-derive it). */
    qatomic_or(&d->regs[NV_PAPU_ISTS], NV_PAPU_ISTS_FETINTSTS);
    d->set_irq = true;
}

/* One method, run now. d->lock held. */
static void fe_run(MCPXAPUState *d, uint32_t method, uint32_t arg)
{
    uint16_t cur = (uint16_t)d->regs[NV_PAPU_FECV];
    size_t i;

    for (i = 0; i < sizeof(s_voice_word_methods) / sizeof(s_voice_word_methods[0]); i++)
        if (s_voice_word_methods[i].method == method) {
            vword_set(d, cur, s_voice_word_methods[i].word, 0xFFFFFFFFu, arg);
            return;
        }
    for (i = 0; i < sizeof(s_voice_field_methods) / sizeof(s_voice_field_methods[0]); i++)
        if (s_voice_field_methods[i].method == method) {
            vword_set(d, cur, s_voice_field_methods[i].word, s_voice_field_methods[i].mask, arg);
            return;
        }

    switch (method) {
    case NV1BA0_PIO_SYNC:
        if (arg != NV1BA0_PIO_SYNC_NOTIFY)
            return;
        s_syncs++;
        /* Only behind a pause does it wait for the walk: with the sequencer
         * on, the console answers within 1 us (8c5f2d4b). */
        if (d->vp.walking && lists_paused(d)) {
            d->vp.sync_due = true;      /* answered by walk_end */
            d->vp.sync_fenaddr = d->regs[NV_PAPU_FENADDR];
            s_syncs_late++;
        } else {
            sync_done(d, d->regs[NV_PAPU_FENADDR]);
        }
        return;
    case NV1BA0_PIO_LIST_PROCESSING:
        lists_pause(d, arg);
        return;
    case NV1BA0_PIO_VOICE_LOCK:
        voice_lock_set(d, cur, arg & 1);
        return;
    case NV1BA0_PIO_SET_ANTECEDENT_VOICE:
        d->regs[NV_PAPU_FEAV] = arg;
        return;
    case NV1BA0_PIO_SET_CURRENT_VOICE:
        d->regs[NV_PAPU_FECV] = arg;
        return;
    case NV1BA0_PIO_VOICE_ON:
        fe_voice_on(d, arg);
        return;
    case NV1BA0_PIO_VOICE_RELEASE:
        fe_voice_release(d, arg);
        return;
    case NV1BA0_PIO_VOICE_OFF: {
        uint16_t v = (uint16_t)(arg & NV1BA0_PIO_VOICE_OFF_HANDLE);
        if (v >= MCPX_HW_MAX_VOICES)
            return;
        voice_off(d, v);
        s_off_pending[v] = s_von_serial[v] + 1;
        if (s_mix_on)
            mix_trace_on_off(d, v, 0);
        return;
    }
    case NV1BA0_PIO_VOICE_PAUSE:
        vword_set(d, (uint16_t)(arg & NV1BA0_PIO_VOICE_PAUSE_HANDLE), NV_PAVS_VOICE_PAR_STATE,
                  NV_PAVS_VOICE_PAR_STATE_PAUSED, (arg & NV1BA0_PIO_VOICE_PAUSE_ACTION) != 0);
        return;
    case NV1BA0_PIO_SET_VOICE_TAR_PITCH:
        vword_set(d, cur, NV_PAVS_VOICE_TAR_PITCH_LINK, NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH,
                  (arg & NV1BA0_PIO_SET_VOICE_TAR_PITCH_STEP) >> 16);
        return;
    case NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY:
        d->vp.hrtf.current_entry = GET_MASK(arg, NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY_HANDLE);
        return;
    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE:
        d->vp.inbuf_sge_handle = arg & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_HANDLE;
        return;
    case NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET:
        stl_le_phys(address_space_memory,
                    d->regs[NV_PAPU_VPSGEADDR] + (hwaddr)d->vp.inbuf_sge_handle * 8,
                    arg & NV1BA0_PIO_SET_CURRENT_INBUF_SGE_OFFSET_PARAMETER);
        return;
    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE:
        d->vp.outbuf_sge_handle = arg & NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_HANDLE;
        return;
    case NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET:
        /* Not into the voices' SGE table: on the console it is left as it
         * was, and writing it there silenced voices (V16). Where output
         * buffer pages go is not known; nothing here reads them. */
        return;
    case NV1BA0_PIO_SET_VOICE_SSL_A:
    case NV1BA0_PIO_SET_VOICE_SSL_B: {
        int which = method == NV1BA0_PIO_SET_VOICE_SSL_B;
        if (cur >= MCPX_HW_MAX_VOICES)
            return;
        d->vp.ssl[cur].base[which] = GET_MASK(arg, NV1BA0_PIO_SET_VOICE_SSL_A_BASE);
        d->vp.ssl[cur].count[which] = (uint8_t)GET_MASK(arg, NV1BA0_PIO_SET_VOICE_SSL_A_COUNT);
        return;
    }
    case NV1BA0_PIO_SET_CURRENT_SSL:
        if ((arg & 0x3F) == 0 && arg < MCPX_HW_MAX_SSL_PRDS * NV_PSGE_SIZE)
            d->vp.ssl_base_page = (int)arg;
        return;
    case NV1BA0_PIO_SET_HRTF_SUBMIXES:
        for (int k = 0; k < 4; k++)
            d->vp.hrtf_submix[k] = (uint8_t)((arg >> (8 * k)) & 0x1F);
        if (recomp_env_on(RENV_AUDIO_CHANNELS))
            fprintf(stderr, "[AUDIO-CH] HRTF submixes %u,%u,%u,%u (3D voices'"
                            " first four bins)\n",
                    d->vp.hrtf_submix[0], d->vp.hrtf_submix[1],
                    d->vp.hrtf_submix[2], d->vp.hrtf_submix[3]);
        return;
    case NV1BA0_PIO_SET_HRTF_HEADROOM:
        /* Kept, but it changes nothing measurable (V2). */
        d->vp.hrtf_headroom = (uint8_t)(arg & NV1BA0_PIO_SET_HRTF_HEADROOM_AMOUNT);
        return;
    case NV1BA0_PIO_SET_HRIR_X:
        hrir_store(d, 30, (uint8_t)GET_MASK(arg, NV1BA0_PIO_SET_HRIR_X_LEFT30),
                   (uint8_t)GET_MASK(arg, NV1BA0_PIO_SET_HRIR_X_RIGHT30));
        if (d->vp.hrtf.current_entry >= 0 && d->vp.hrtf.current_entry < HRTF_ENTRY_COUNT)
            d->vp.hrtf.entries[d->vp.hrtf.current_entry].itd =
                (int16_t)GET_MASK(arg, NV1BA0_PIO_SET_HRIR_X_ITD) / 512.0f;
        return;
    case SE2FE_IDLE_VOICE:
        fe_idle_trap(d, method, arg);
        return;
    default:
        break;
    }

    if (method >= NV1BA0_PIO_SET_HRIR && method < NV1BA0_PIO_SET_HRIR_X) {
        /* Two taps for each ear: left0, right0, left1, right1. */
        int tap = (int)((method - NV1BA0_PIO_SET_HRIR) / 4) * 2;
        hrir_store(d, tap, (uint8_t)GET_MASK(arg, NV1BA0_PIO_SET_HRIR_LEFT0),
                   (uint8_t)GET_MASK(arg, NV1BA0_PIO_SET_HRIR_RIGHT0));
        hrir_store(d, tap + 1, (uint8_t)GET_MASK(arg, NV1BA0_PIO_SET_HRIR_LEFT1),
                   (uint8_t)GET_MASK(arg, NV1BA0_PIO_SET_HRIR_RIGHT1));
    } else if (method >= NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET &&
               method < NV1BA0_PIO_SET_SSL_SEGMENT_LENGTH + 8 * 64) {
        /* A segment descriptor word, in the page SET_CURRENT_SSL chose. */
        if ((method & 3) == 0)
            stl_le_phys(address_space_memory,
                        d->regs[NV_PAPU_VPSSLADDR] + (hwaddr)d->vp.ssl_base_page * 8 +
                            (method - NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET), arg);
    } else if (method >= NV1BA0_PIO_SET_SUBMIX_HEADROOM &&
               method <= NV1BA0_PIO_SET_SUBMIX_HEADROOM + 4 * (NUM_MIXBINS - 1)) {
        unsigned bin = (method - NV1BA0_PIO_SET_SUBMIX_HEADROOM) / 4;
        if (method & 3)
            return;
        d->vp.submix_headroom[bin] = (uint8_t)(arg & NV1BA0_PIO_SET_SUBMIX_HEADROOM_AMOUNT);
        if (recomp_env_on(RENV_AUDIO_CHANNELS))
            fprintf(stderr, "[AUDIO-CH] submix headroom: bin %u = %u (mixed at 1/%u)\n",
                    bin, (unsigned)d->vp.submix_headroom[bin],
                    1u << d->vp.submix_headroom[bin]);
    }
    /* Anything else (the output buffer bases and lengths among them) is
     * ignored. */
}

/* ============================================================
 * Front end: the queue while trapped, PIO_FREE, the MMIO entry points
 * ============================================================ */

/* While the front end is trapped on an idle voice, DirectSound's interrupt
 * routine takes the voice out of its list -- reading the list top or the
 * voice before it and writing the link past it -- then resumes the front end
 * through FECTL. The hardware runs no method meanwhile: the title's methods
 * wait in the PIO FIFO. Run at once on the title's thread, beside the routine
 * running on another (the console has one CPU, so the two never overlapped
 * there), a VOICE_ON putting a new voice at a list's top between the
 * routine's read of the top and its write lost the voice (JSRF's level
 * music; Eric Moffett 875a825c31c5 and fcf1dbb22a1e, upstream #387, MIT).
 * So while trapped they queue, and run in order when the front end runs
 * again. Under d->lock, so "trapped? run : queue" is one step against the
 * trap being set; a method arriving after FECTL said "running" but before
 * the resume's drain runs the queue first, so it cannot overtake it. */
#define FE_QUEUE_MAX 4096
static uint32_t s_fe_queue[FE_QUEUE_MAX][2];
static volatile int s_fe_queued;
static unsigned s_fe_queued_total, s_fe_queued_peak;

static bool fe_trapped(MCPXAPUState *d)
{
    return (qatomic_read(&d->regs[NV_PAPU_FECTL]) & NV_PAPU_FECTL_FEMETHMODE)
           == NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
}

/* ---- The trap window, watched (RECOMP_TRACE=apu_order; D5) -------------
 *
 * While the front end is trapped, DirectSound's idle-voice routine edits the
 * lists by writing voice links in guest memory, in the order of its own
 * software list. A buffer the title started meanwhile is already in that
 * list, but its VOICE_ON waits in the queue above, so the hardware list does
 * not hold it yet. A link the routine writes into such a voice goes nowhere:
 * the voice before it in the hardware list keeps its old link, and the voices
 * after it are cut off (sp00nznet/xboxrecomp PR #402 describes this in JSRF;
 * MIT, read for the idea only). On the console the window between the trap
 * and the routine is an interrupt's latency; here the trap is posted to
 * whichever thread holds the dispatch gate and the title's other threads run
 * on meanwhile [guess: the cause; no AntBox game has shown it].
 *
 * So: the links of every voice as the trap opens, the VOICE_ONs queued in
 * the window, and at the resume (before the queue drains) each link that
 * changed in a voice no list reaches. Not a self-link (the routine's mark
 * for a voice it took out). Off: one branch per trap. */
static int s_order_trace = -1;
static bool s_order_open;
static uint16_t s_order_link[MCPX_HW_MAX_VOICES];
static uint8_t s_order_queued_on[MCPX_HW_MAX_VOICES];
static unsigned s_order_traps, s_order_found, s_order_found_queued, s_order_queued;
static uint16_t s_order_last;           /* the last voice found (tests) */
static volatile bool s_order_gave_up;

static uint16_t link_of(MCPXAPUState *d, uint16_t v)
{
    return (uint16_t)vword(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                           NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
}

static void order_trap_opened(MCPXAPUState *d)
{
    if (s_order_trace < 0)
        s_order_trace = recomp_env_on(RENV_APU_ORDER);
    if (!s_order_trace || !d->regs[NV_PAPU_VPVADDR])
        return;
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++)
        s_order_link[v] = link_of(d, (uint16_t)v);
    memset(s_order_queued_on, 0, sizeof(s_order_queued_on));
    s_order_queued = 0;
    s_order_gave_up = false;
    s_order_traps++;
    s_order_open = true;
}

/* Every voice the three lists reach now, walked as the frame walks them. */
static void lists_reach(MCPXAPUState *d, uint8_t reach[MCPX_HW_MAX_VOICES])
{
    memset(reach, 0, MCPX_HW_MAX_VOICES);
    for (int list = 0; list < 3; list++) {
        uint32_t h = d->regs[s_lists[list].top];
        for (int i = 0; h < MCPX_HW_MAX_VOICES && i < MCPX_HW_MAX_VOICES; i++) {
            uint16_t next;
            if (reach[h])
                break;
            reach[h] = 1;
            next = link_of(d, (uint16_t)h);
            if (next == h)
                break;
            h = next;
        }
    }
}

/* The front end runs again; the queue has not drained yet. d->lock held. */
static void order_trap_closed(MCPXAPUState *d)
{
    uint8_t reach[MCPX_HW_MAX_VOICES];

    if (!s_order_open)
        return;
    s_order_open = false;
    lists_reach(d, reach);
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        uint16_t now = link_of(d, (uint16_t)v);
        if (now == s_order_link[v] || now == v || reach[v])
            continue;
        s_order_found++;
        s_order_last = (uint16_t)v;
        if (s_order_queued_on[v])
            s_order_found_queued++;
        /* The ones with a queued VOICE_ON are the signature: their own,
         * larger budget, so other findings cannot crowd them out. */
        if (s_order_queued_on[v] ? s_order_found_queued <= 200 : s_order_found <= 40)
            fprintf(stderr, "[APU-ORDER] trap %u: voice %04X's link was written"
                    " %04X -> %04X while trapped, but no list reaches it%s;"
                    " %u method(s) queued%s (%u found)\n",
                    s_order_traps, (unsigned)v, (unsigned)s_order_link[v],
                    (unsigned)now,
                    s_order_queued_on[v] ? " (its VOICE_ON is still queued:"
                                           " the lists come apart)" : "",
                    s_order_queued,
                    s_order_gave_up ? ", PIO_FREE gave up waiting" : "",
                    s_order_found);
    }
}

static void order_method_queued(uint32_t method, uint32_t arg)
{
    if (!s_order_open)
        return;
    s_order_queued++;
    if (method == NV1BA0_PIO_VOICE_ON && (arg & NV1BA0_PIO_VOICE_ON_HANDLE) < MCPX_HW_MAX_VOICES)
        s_order_queued_on[arg & NV1BA0_PIO_VOICE_ON_HANDLE] = 1;
}

static void fe_drain(MCPXAPUState *d)
{
    int n = s_fe_queued;

    if (s_order_open && !fe_trapped(d))
        order_trap_closed(d);

    for (int i = 0; i < n; i++)
        fe_run(d, s_fe_queue[i][0], s_fe_queue[i][1]);
    s_fe_queued = 0;
}

/* NV1BA0_PIO_FREE: free bytes in the PIO FIFO, 32 entries of 4. DirectSound
 * waits for it to read 0x80 before editing the voice lists itself, so
 * methods held back in the queue are what the FIFO would still hold
 * (alokdhir 8c451f0cfa, MIT): answering empty let those edits run ahead of a
 * queued VOICE_ON. A front end stopped for 50 ms with methods queued answers
 * empty again, so a title that waits for the FIFO before resuming it cannot
 * hang on it [guess: none seen]. Read without d->lock: a stale count only
 * makes the title poll once more. */
static uint64_t fe_free_bytes(void)
{
    static int64_t busy_since_ms;
    static unsigned gave_up;
    int n = s_fe_queued;

    if (!n) {
        busy_since_ms = 0;
        return 0x80;
    }
    if (!busy_since_ms) {
        busy_since_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    } else if (qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - busy_since_ms > 50) {
        s_order_gave_up = true;
        if (gave_up++ < 4)
            fprintf(stderr, "[APU] front end trapped with %d method(s) queued "
                    "for 50 ms; PIO_FREE reads empty\n", n);
        return 0x80;
    }
    return n >= 32 ? 0 : (uint64_t)(0x80 - n * 4);
}

uint64_t mcpx_apu_vp_read(void *opaque, hwaddr addr, unsigned int size)
{
    (void)opaque; (void)size;
    return addr == NV1BA0_PIO_FREE ? fe_free_bytes() : 0;
}

/* FECTL was written (apu_core.c, mcpx_apu_write): if the front end runs
 * again, the methods sent while it was trapped run now, in order. */
void mcpx_apu_fe_resumed(MCPXAPUState *d)
{
    if (!s_fe_queued && s_order_trace <= 0)
        return;
    qemu_mutex_lock(&d->lock);
    if (s_order_open && !fe_trapped(d))
        order_trap_closed(d);
    if (s_fe_queued && !fe_trapped(d)) {
        fe_drain(d);
        if (d->set_irq || s_idle_pending)
            qemu_cond_signal(&d->cond);
    }
    qemu_mutex_unlock(&d->lock);
}

/* A title method. It runs under d->lock, as the frame thread's own work
 * does: both write the same voice words (PAR_STATE, PAR_OFFSET, the list
 * links), and unlocked, a VOICE_OFF landing inside the frame thread's
 * read-modify-write of PAR_STATE was undone, the voice played on to its own
 * end and DirectSound's StopEx-and-wait held guest-main that long (Burnout
 * 3's mid-race freezes of 0.35-1.6 s, BO-138). The frame thread drops the
 * lock in its pacing wait and once per frame. A notification raised or a
 * voice turned off wakes it out of that wait to report it (throttle,
 * apu_core.c); signalled under the lock, so it is not lost. */
void mcpx_apu_vp_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    MCPXAPUState *d = (MCPXAPUState *)opaque;
    (void)size;

    if (xbox_ProfOn()) {
        long long t0 = xbox_ProfNowUs();
        qemu_mutex_lock(&d->lock);
        xbox_ProfWait(XBOX_PROF_WAIT_APULOCK, xbox_ProfNowUs() - t0);
    } else {
        qemu_mutex_lock(&d->lock);
    }
    if (s_order_open && !fe_trapped(d))
        order_trap_closed(d);           /* resumed, not yet seen */
    if (s_fe_queued && !fe_trapped(d))
        fe_drain(d);                    /* resumed, not yet drained */
    if (fe_trapped(d) && s_fe_queued < FE_QUEUE_MAX) {
        order_method_queued((uint32_t)addr, (uint32_t)val);
        s_fe_queue[s_fe_queued][0] = (uint32_t)addr;
        s_fe_queue[s_fe_queued][1] = (uint32_t)val;
        s_fe_queued = s_fe_queued + 1;
        s_fe_queued_total++;
        if ((unsigned)s_fe_queued > s_fe_queued_peak)
            s_fe_queued_peak = (unsigned)s_fe_queued;
    } else {
        if (s_fe_queued == FE_QUEUE_MAX) {
            static int warned;
            if (!warned++)
                fprintf(stderr, "[APU] front end trapped with %d methods "
                        "queued; running the rest at once\n", s_fe_queued);
            /* The queued ones first: this one must not pass them (it ran
             * ahead of all 4096; moff3tt/xboxrecomp 556a2337, MIT). */
            fe_drain(d);
        }
        fe_run(d, (uint32_t)addr, (uint32_t)val);
    }
    if (d->set_irq || s_idle_pending)
        qemu_cond_signal(&d->cond);
    qemu_mutex_unlock(&d->lock);
}

/* ============================================================
 * Diagnostics: per-voice source statistics (RECOMP_APU_TRACE)
 *
 * What each voice fed the mixer over the last second: its format word, where
 * its data was read from and how that address resolved, the amplitude
 * envelope and the first two volumes/bins, plus the RMS and zero-crossing
 * rate of the fetched samples. The zero-crossing rate separates music
 * (~0.1-0.2) from white noise (~0.5) without a spectrum, so a voice that
 * reads garbage shows up by itself.
 *
 * RECOMP_APU_VOICE_DUMP=<voice> also writes that voice's fetched samples,
 * before gain, as raw s16 stereo 48 kHz to RECOMP_APU_VOICE_DUMP_FILE
 * (default voice_dump.raw in the working directory); =all, one file per
 * voice (<file>.<voice>.raw).
 * ============================================================ */

struct VpVoiceStat {
    uint32_t frames, zc;
    double   sq;
    float    last, ea, rate;
    uint32_t addr, fmt;
    uint16_t vol0, vol1;
    uint8_t  bin0, bin1;
    uint8_t  bins[8];                   /* all eight, 3D's first four HRTF */
    uint16_t vols[8];                   /* and their volumes (attenuation) */
    const char *cls;
};
static struct VpVoiceStat s_vstat[MCPX_HW_MAX_VOICES];
static int s_vstat_on = -1;
static int s_vdump_voice = -1;          /* -2: every voice, one file each */
static FILE *s_vdump;
static FILE *s_vdump_all[MCPX_HW_MAX_VOICES];
static char s_vdump_prefix[512];

static void vp_stat_init(void)
{
    const char *e, *path;

    /* RECOMP_TRACE=audio_channels too: which bins each voice feeds is half
     * of what that trace is for. */
    s_vstat_on = recomp_env_on(RENV_APU_TRACE) || recomp_env_on(RENV_AUDIO_CHANNELS);
    e = recomp_env(RENV_APU_VOICE_DUMP);
    if (!e || !*e)
        return;
    path = recomp_env(RENV_APU_VOICE_DUMP_FILE);
    if (!strcmp(e, "all")) {
        /* Voice slots are not stable between runs, so a sound cannot be
         * picked by number in advance. */
        s_vdump_voice = -2;
        snprintf(s_vdump_prefix, sizeof(s_vdump_prefix), "%s",
                 path && *path ? path : "voice_dump");
        fprintf(stderr, "[APU] voice dump: every voice -> %s.<voice>.raw\n", s_vdump_prefix);
        return;
    }
    s_vdump_voice = atoi(e);
    s_vdump = fopen(path && *path ? path : "voice_dump.raw", "wb");
    fprintf(stderr, "[APU] voice dump: voice %d -> %s\n", s_vdump_voice,
            s_vdump ? (path && *path ? path : "voice_dump.raw") : "(open failed)");
}

static void vp_stat_samples(uint32_t v, const float samples[][2], int n,
                            hwaddr first_addr, uint32_t fmt)
{
    struct VpVoiceStat *s = &s_vstat[v];
    FILE *df;

    if (s_vstat_on < 0)
        vp_stat_init();
    if ((!s_vstat_on && (int)v != s_vdump_voice && s_vdump_voice != -2) || n <= 0)
        return;
    if (s->frames == 0) {
        s->addr = (uint32_t)first_addr;
        s->cls = mcpx_apu_phys_class(first_addr);
        s->fmt = fmt;
    }
    for (int i = 0; i < n; i++) {
        float x = samples[i][0];
        s->sq += (double)x * x;
        if ((x < 0) != (s->last < 0))
            s->zc++;
        s->last = x;
    }
    s->frames += (uint32_t)n;
    if (s_vdump_voice == -2 && !s_vdump_all[v]) {
        char name[600];
        snprintf(name, sizeof(name), "%s.%u.raw", s_vdump_prefix, (unsigned)v);
        s_vdump_all[v] = fopen(name, "wb");
    }
    df = s_vdump_voice == -2 ? s_vdump_all[v] : (int)v == s_vdump_voice ? s_vdump : NULL;
    if (df) {
        int16_t out[FRAME * 2];
        int m = n < FRAME ? n : FRAME;
        for (int i = 0; i < m; i++)
            for (int c = 0; c < 2; c++) {
                float x = samples[i][c] * 32767.0f;
                out[2 * i + c] = (int16_t)(x > 32767.0f ? 32767.0f : x < -32768.0f ? -32768.0f : x);
            }
        fwrite(out, sizeof(int16_t) * 2, (size_t)m, df);
    }
}

static void vp_stat_report(void)
{
    static unsigned frames, secs;

    if (s_vstat_on <= 0 || ++frames % 1500)
        return;
    secs++;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct VpVoiceStat *s = &s_vstat[v];
        if (!s->frames)
            continue;
        fprintf(stderr, "[APU-VSTAT] t=%us v=%u fmt=%08X stream=%u st=%u ss=%u cs=%u spb=%u"
                " rate=%.3f ea=%.2f vol=%03X/%03X bin=%u/%u addr=%08X %s"
                " frames=%u rms=%.0f zcr=%.2f bins=%u,%u,%u,%u,%u,%u,%u,%u"
                " vols=%03X,%03X,%03X,%03X,%03X,%03X,%03X,%03X%s\n",
                secs, v, s->fmt,
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE) >> ctz32(NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE)),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE) >> ctz32(NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE)),
                (unsigned)((s->fmt & NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK) >> ctz32(NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK)),
                s->rate, s->ea, s->vol0, s->vol1, s->bin0, s->bin1, s->addr,
                s->cls ? s->cls : "?", s->frames,
                sqrt(s->sq / s->frames) * 32768.0, (double)s->zc / s->frames,
                s->bins[0], s->bins[1], s->bins[2], s->bins[3],
                s->bins[4], s->bins[5], s->bins[6], s->bins[7],
                s->vols[0], s->vols[1], s->vols[2], s->vols[3],
                s->vols[4], s->vols[5], s->vols[6], s->vols[7],
                v < MCPX_HW_MAX_3D_VOICES ? " 3d" : "");
        s->frames = 0; s->zc = 0; s->sq = 0;
    }
    if (s_lock_waits)
        fprintf(stderr, "[APU-VSTAT] t=%us voices waited for VOICE_LOCK %u, "
                "bound reached %u (since start)\n", secs, s_lock_waits, s_lock_wait_timeouts);
    if (s_pauses || s_syncs)
        fprintf(stderr, "[APU-VSTAT] t=%us voice lists paused %u times, frames "
                "that waited %u (went on still paused %u); syncs %u (held by a "
                "walk %u) (since start)\n", secs, s_pauses, s_pause_waits,
                s_pause_overruns, s_syncs, s_syncs_late);
    if (s_vdump)
        fflush(s_vdump);
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++)
        if (s_vdump_all[v])
            fflush(s_vdump_all[v]);
}

/* ============================================================
 * Diagnostics: the ring monitor (RECOMP_TRACE=apu_ring)
 *
 * A title that streams compressed audio decodes it on the CPU into a looping
 * PCM buffer voice and keeps writing ahead of the play cursor. If the writer
 * falls behind, the VP plays the previous lap's data again: no digital zero,
 * nothing a check on the mix can see, and only a stutter to the ear.
 *
 * Each looping PCM buffer is split into 1 KB blocks, and the samples the VP
 * fetches are hashed per block as it plays them. When the cursor leaves a
 * block it played whole, that hash is compared with the one from the
 * block's previous play. Once some block of a buffer has played differently
 * on two laps, the buffer is a ring (one loaded once and looped -- a sound
 * effect -- never changes and is never judged). In a ring, a non-silent
 * block that plays exactly as it did one lap before is a stale-lap replay.
 *
 * "lead" is how far ahead of the cursor the writer is: the blocks after the
 * one being entered whose memory has changed since they were last played,
 * in source frames.
 *
 *   [APU-RING] stale v=<voice> blk=<b>/<n> lap=<laps> ms=<wall ms>
 *       first 200 stale-lap replays
 *   [APU-RING] t=<s> v=<voice> bytes=<ring size> entries=<blocks played>
 *       stale=<this second> stale_total=<run> lead_min=<frames> lead_avg=<frames>
 *       once a VP second for each ring that played
 * ============================================================ */

#define RING_BLK      1024u
#define RING_MAX_BLKS 1024u

struct VpRing {
    uint32_t ba, bytes, nblk;
    uint32_t cur;                       /* block being played, ~0: none */
    uint32_t cur_frames;                /* frames of it played so far */
    uint64_t acc;                       /* hash of those frames */
    bool     acc_sound;
    uint32_t laps;
    bool     dynamic;
    uint32_t entries, stale, stale_total;
    uint32_t lead_min, lead_n;
    uint64_t lead_sum;
    uint64_t played[RING_MAX_BLKS];     /* hash of its last whole play */
    uint64_t mem[RING_MAX_BLKS];        /* memory hash when it was last entered */
    uint8_t  seen[RING_MAX_BLKS];       /* bit 0: played, bit 1: mem valid */
};
static struct VpRing *s_ring[MCPX_HW_MAX_VOICES];
static int s_ring_on = -1;
static unsigned s_ring_logged;

static uint64_t ring_hash_block(MCPXAPUState *d, uint32_t ba, uint32_t off, uint32_t len)
{
    uint64_t h = 0x9E3779B97F4A7C15ull;

    while (len) {
        uint32_t lin = ba + off;
        uint32_t run = TARGET_PAGE_SIZE - lin % TARGET_PAGE_SIZE;
        const uint8_t *p;
        uint32_t i = 0;
        if (run > len)
            run = len;
        p = mcpx_apu_phys(sge_resolve(d, lin));
        for (; i + 8 <= run; i += 8) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            h = (h ^ w) * 0x100000001B3ull;
            h ^= h >> 29;
        }
        for (; i < run; i++)
            h = (h ^ p[i]) * 0x100000001B3ull;
        off += run;
        len -= run;
    }
    return h;
}

/* The cursor left block r->cur. */
static void ring_close_block(struct VpRing *r, uint32_t v, uint32_t frames_per_blk)
{
    uint32_t b = r->cur;

    if (b == ~0u || r->cur_frames < frames_per_blk)
        return;                         /* not played whole */
    if (r->seen[b] & 1) {
        if (r->acc != r->played[b]) {
            r->dynamic = true;
        } else if (r->dynamic && r->acc_sound) {
            r->stale++;
            r->stale_total++;
            if (s_ring_logged < 200) {
                s_ring_logged++;
                fprintf(stderr, "[APU-RING] stale v=%u blk=%u/%u lap=%u ms=%llu\n",
                        v, b, r->nblk, r->laps,
                        (unsigned long long)(qemu_clock_get_us(QEMU_CLOCK_REALTIME) / 1000));
            }
        }
    }
    r->played[b] = r->acc;
    r->seen[b] |= 1;
}

/* The VP fetched n frames of a looping PCM buffer voice, the first at
 * offset first; frames are frame_bytes apart in the buffer. */
static void vp_ring_check(MCPXAPUState *d, uint32_t v, uint32_t ba, uint32_t ebo,
                          uint32_t frame_bytes, uint32_t first,
                          const float samples[][2], int n)
{
    struct VpRing *r;
    uint32_t bytes = (ebo + 1) * frame_bytes;
    uint32_t fpb;

    if (s_ring_on < 0)
        s_ring_on = recomp_env_on(RENV_APU_RING);
    if (!s_ring_on || v >= MCPX_HW_MAX_VOICES || bytes < 2 * RING_BLK ||
        frame_bytes == 0 || RING_BLK % frame_bytes)
        return;
    fpb = RING_BLK / frame_bytes;
    r = s_ring[v];
    if (!r) {
        r = s_ring[v] = calloc(1, sizeof(*r));
        if (!r)
            return;
        r->ba = ~0u;
    }
    if (r->ba != ba || r->bytes != bytes) {     /* a new buffer on this voice */
        uint32_t keep_total = r->stale_total;
        memset(r, 0, sizeof(*r));
        r->ba = ba;
        r->bytes = bytes;
        r->nblk = bytes / RING_BLK;             /* a partial last block is skipped */
        if (r->nblk > RING_MAX_BLKS)
            r->nblk = RING_MAX_BLKS;
        r->cur = ~0u;
        r->lead_min = ~0u;
        r->stale_total = keep_total;
    }

    for (int i = 0; i < n; i++) {
        uint32_t b = (first + (uint32_t)i) / fpb;
        if (b != r->cur) {
            ring_close_block(r, v, fpb);
            if (b < r->cur && r->cur != ~0u)
                r->laps++;
            r->cur = b;
            r->cur_frames = 0;
            r->acc = 0x9E3779B97F4A7C15ull;
            r->acc_sound = false;
            if (b < r->nblk) {
                /* Entering b: the writer's lead, then b's memory hash. */
                uint64_t h = ring_hash_block(d, ba, b * RING_BLK, RING_BLK);
                r->entries++;
                if (r->dynamic) {
                    uint32_t lead = 0;
                    for (uint32_t k = 1; k < r->nblk; k++) {
                        uint32_t bb = (b + k) % r->nblk;
                        if (!(r->seen[bb] & 2) ||
                            ring_hash_block(d, ba, bb * RING_BLK, RING_BLK) == r->mem[bb])
                            break;
                        lead++;
                    }
                    lead *= fpb;
                    if (lead < r->lead_min)
                        r->lead_min = lead;
                    r->lead_sum += lead;
                    r->lead_n++;
                }
                r->mem[b] = h;
                r->seen[b] |= 2;
            }
        }
        if (b >= r->nblk)
            continue;
        {
            uint32_t w[2];
            memcpy(w, samples[i], sizeof(w));
            r->acc = (r->acc ^ (((uint64_t)w[0] << 32) | w[1])) * 0x100000001B3ull;
            r->acc ^= r->acc >> 29;
            if (w[0] | w[1])
                r->acc_sound = true;
            r->cur_frames++;
        }
    }
}

static void vp_ring_report(unsigned secs)
{
    if (s_ring_on <= 0)
        return;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct VpRing *r = s_ring[v];
        if (!r || !r->entries || !r->dynamic) {
            if (r)
                r->entries = 0;
            continue;
        }
        fprintf(stderr, "[APU-RING] t=%us v=%u bytes=%u entries=%u stale=%u"
                " stale_total=%u lead_min=%u lead_avg=%llu\n",
                secs, v, r->bytes, r->entries, r->stale, r->stale_total,
                r->lead_n ? r->lead_min : 0,
                (unsigned long long)(r->lead_n ? r->lead_sum / r->lead_n : 0));
        r->entries = 0;
        r->stale = 0;
        r->lead_min = ~0u;
        r->lead_sum = 0;
        r->lead_n = 0;
    }
}

/* ============================================================
 * Source: a voice's samples from its buffer or its stream segments
 * ============================================================ */

/* RECOMP_APU_SSL_ADVANCE=1: a stream voice passes through an empty segment
 * list to the other one, and a list it has played is empty until the title
 * writes it again.
 *
 * A stream voice whose next list is empty used to stay on that list for
 * good, repeating its done notification every frame, and replay a finished
 * list the title had not refilled yet. DirectSound (XDK 5849) refills the
 * list that just finished and expects the voice to go on through an empty
 * one: starved for a moment, it puts the next packet in the other list.
 * Held behind the empty list, that packet was played after later segments
 * or replayed, and DirectSound's lists stayed out of step with the voice for
 * the rest of the stream: Burnout 3's attract-mode trailer dropped 15-40 ms
 * at every packet (every 0.8-1.5 s) from the first starved moment to the end
 * of the movie (rtaranu 58b75aed). With this the stream misses one frame or
 * a few and carries on. Off by default: one title so far. */
static int s_ssl_advance = -1;

static bool ssl_advance_on(void)
{
    if (s_ssl_advance < 0) {
        const char *e = recomp_env(RENV_APU_SSL_ADVANCE);
        s_ssl_advance = e && *e && strcmp(e, "0");
    }
    return s_ssl_advance != 0;
}

/* A sample of `size` (the format's sample size code) at a physical address,
 * as a float in [-1, 1). */
static float sample_at(hwaddr at, unsigned size)
{
    switch (size) {
    case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
        return ((int)ldub_phys(address_space_memory, at) - 128) / 128.0f;
    case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
        return (int16_t)lduw_le_phys(address_space_memory, at) / 32768.0f;
    case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
        /* The low three bytes of a dword, sign in bit 23. */
        return (float)((int32_t)(ldl_le_phys(address_space_memory, at) << 8) / 2147483648.0);
    case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
        return (float)((int32_t)ldl_le_phys(address_space_memory, at) / 2147483648.0);
    default:
        return 0.0f;
    }
}

/* n PCM frames from host memory p, frame_bytes apart (the second channel
 * sample_bytes after the first), as sample_at reads them. */
static void pcm_run(const uint8_t *p, float (*out)[2], int n, uint32_t frame_bytes,
                    uint32_t sample_bytes, unsigned size, bool stereo)
{
    int channels = stereo ? 2 : 1;

    for (int c = 0; c < channels; c++) {
        const uint8_t *q = p + (uint32_t)c * sample_bytes;
        switch (size) {
        case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8:
            for (int i = 0; i < n; i++, q += frame_bytes)
                out[i][c] = ((int)q[0] - 128) / 128.0f;
            break;
        case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16:
            for (int i = 0; i < n; i++, q += frame_bytes) {
                int16_t x;
                memcpy(&x, q, 2);
                out[i][c] = x / 32768.0f;
            }
            break;
        case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24:
            for (int i = 0; i < n; i++, q += frame_bytes) {
                uint32_t x;
                memcpy(&x, q, 4);
                out[i][c] = (float)((int32_t)(x << 8) / 2147483648.0);
            }
            break;
        case NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32:
            for (int i = 0; i < n; i++, q += frame_bytes) {
                int32_t x;
                memcpy(&x, q, 4);
                out[i][c] = (float)(x / 2147483648.0);
            }
            break;
        default:
            for (int i = 0; i < n; i++)
                out[i][c] = 0.0f;
            break;
        }
    }
    if (!stereo)
        for (int i = 0; i < n; i++)
            out[i][1] = out[i][0];
}

/* Up to `want` of voice v's next source samples (both channels; a mono
 * voice's second is its first), from CBO on; CBO is moved past them. Stops
 * early at the buffer's end (EBO, inclusive: DirectSound writes it as the
 * sample count - 1, Wreckless's XDK DSound 0x0012DE35; apexJCL 0f84e15,
 * MIT), where a loop wraps to LBO, a one-shot turns the voice off with CBO
 * left at EBO, and a stream moves to its next segment or list. Returns the
 * count, or -1 for none because the voice is paused, has ended or its stream
 * list is empty. */
static int voice_fetch(MCPXAPUState *d, uint16_t v, float (*out)[2], int want)
{
    static const unsigned container_bytes[4] = { 1, 2, 0, 4 };
    uint32_t fmt = vword(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFFu);
    bool stereo = (fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    bool stream = (fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    bool loop = (fmt & NV_PAVS_VOICE_CFG_FMT_LOOP) != 0;
    bool persist = (fmt & NV_PAVS_VOICE_CFG_FMT_PERSIST) != 0;
    unsigned channels = stereo ? 2 : 1;
    unsigned size = GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE);
    unsigned container = GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE);
    /* A sample's bytes come from the format word even for a stream, whose
     * segment only says whether it is ADPCM (the old code's rule, kept). */
    unsigned sample_bytes = container_bytes[container];
    unsigned blocks = 1 + GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_SAMPLES_PER_BLOCK);
    uint32_t ebo = vword(d, v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO);
    uint32_t cbo = vword(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO);
    uint32_t lbo = vword(d, v, NV_PAVS_VOICE_CUR_PSH_SAMPLE, NV_PAVS_VOICE_CUR_PSH_SAMPLE_LBO);
    uint32_t ba = vword(d, v, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA);
    MCPXAPUVPSSLData *ssl = &d->vp.ssl[v];
    ApuVoiceRun *run = &d->vp.voice_run[v];
    const int16_t *pcm = NULL;
    hwaddr seg_at = 0;
    uint32_t frame_bytes;
    bool adpcm;
    int got = 0;
    hwaddr first_at = 0;
    /* ADPCM: one block of `blocks` 36-byte chunks per channel, and its
     * decode; room for the largest the format can name. */
    uint32_t block_raw[36 * ADPCM_MAX_BLOCKS / 4];
    int16_t block_pcm[65 * ADPCM_MAX_BLOCKS * 2];
    int block_held = -1;

    vword_set(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_NEW_VOICE, 0);
    if (vword(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED))
        return -1;

    if (stream) {
        int count;
        uint32_t desc;
        unsigned seg_container;

        /* A stream without persist ends unless its amplitude envelope is
         * releasing (the old code's rule, kept: nothing measured). */
        if (!persist && vword(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR)
                            < NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE) {
            voice_off(d, v);
            return -1;
        }
        count = ssl->count[ssl->ssl_index];
        /* An empty list is passed through like a finished one when the
         * other holds segments the title wrote since it was played. */
        if (count == 0 && persist && ssl_advance_on() && ssl->count[ssl->ssl_index ^ 1]) {
            notify(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl->ssl_index);
            ssl->ssl_index ^= 1;
            ssl->ssl_seg = 0;
            vword_set(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            cbo = 0;
            count = ssl->count[ssl->ssl_index];
        }
        if (count == 0) {
            vword_set(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO, 0);
            ssl->ssl_seg = 0;
            if (!persist) {
                ssl->ssl_index = 0;
                voice_off(d, v);
            } else {
                notify(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + ssl->ssl_index);
            }
            return -1;
        }
        /* The segment descriptor: its address, then length (16 bits),
         * container (2), samples per block (5) and stereo (1). */
        {
            hwaddr page = d->regs[NV_PAPU_VPSSLADDR] +
                          (hwaddr)(ssl->base[ssl->ssl_index] + ssl->ssl_seg) * 8;
            seg_at = ldl_le_phys(address_space_memory, page);
            desc = ldl_le_phys(address_space_memory, page + 4);
        }
        if (!seg_at || !(desc & 0xFFFF))
            return -1;
        seg_container = (desc >> 16) & 3;
        container = seg_container;
        if (seg_container == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM)
            size = NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24;
        ebo = (desc & 0xFFFF) - 1;
    }

    adpcm = container == NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM;
    if (adpcm && blocks > ADPCM_MAX_BLOCKS) {
        static int warned;
        if (!warned++)
            fprintf(stderr, "[APU] voice %u: ADPCM samples per block %u "
                    "is above %d; voice skipped\n", v, blocks, ADPCM_MAX_BLOCKS);
        return -1;
    }
    frame_bytes = (adpcm ? 36u : sample_bytes) * blocks;

    for (; got < want && cbo <= ebo; got++, cbo++) {
        if (adpcm) {
            int block = (int)(cbo / ADPCM_SAMPLES_PER_BLOCK);
            unsigned at = cbo % ADPCM_SAMPLES_PER_BLOCK;
            uint32_t lin = (uint32_t)block * frame_bytes;
            if (got == 0)
                first_at = stream ? seg_at + lin : sge_resolve(d, ba + lin);
            if (block != block_held) {
                if (stream) {
                    memcpy(block_raw, mcpx_apu_phys(seg_at + lin), frame_bytes);
                } else {
                    for (unsigned w = 0; w < frame_bytes / 4; w++)
                        block_raw[w] = ldl_le_phys(address_space_memory,
                                                   sge_resolve(d, ba + lin + 4 * w));
                }
                if (frame_bytes <= sizeof(run->adpcm_raw)) {
                    /* Decoded already, unless its bytes changed. */
                    uint16_t key = (uint16_t)(frame_bytes | channels << 8);
                    if (run->adpcm_held != key || memcmp(run->adpcm_raw, block_raw, frame_bytes)) {
                        adpcm_decode_block(run->adpcm_pcm, (const uint8_t *)block_raw,
                                           frame_bytes, (int)channels);
                        memcpy(run->adpcm_raw, block_raw, frame_bytes);
                        run->adpcm_held = key;
                    }
                    pcm = run->adpcm_pcm;
                } else {
                    adpcm_decode_block(block_pcm, (const uint8_t *)block_raw, frame_bytes, (int)channels);
                    pcm = block_pcm;
                }
                block_held = block;
            }
            out[got][0] = pcm[at * channels] / 32768.0f;
            out[got][1] = stereo ? pcm[at * channels + 1] / 32768.0f : out[got][0];
        } else {
            /* PCM: the samples left in this 4 KB page are read as one run
             * from the page's host memory; a frame that straddles a page
             * is read sample by sample at its physical addresses. */
            hwaddr at = stream ? seg_at + (hwaddr)cbo * frame_bytes
                               : sge_resolve(d, ba + cbo * frame_bytes);
            uint32_t room = TARGET_PAGE_SIZE - (uint32_t)(at % TARGET_PAGE_SIZE);
            int run = (int)(room / frame_bytes);
            if (got == 0)
                first_at = at;
            if (run > want - got)
                run = want - got;
            if ((uint32_t)run > ebo - cbo + 1)
                run = (int)(ebo - cbo + 1);
            if (run <= 1) {
                out[got][0] = sample_at(at, size);
                out[got][1] = stereo ? sample_at(at + sample_bytes, size) : out[got][0];
            } else {
                pcm_run(mcpx_apu_phys(at), out + got, run, frame_bytes, sample_bytes, size, stereo);
                got += run - 1;
                cbo += (uint32_t)run - 1;
            }
        }
    }

    vp_stat_samples(v, (const float (*)[2])out, got, first_at, fmt);
    if (!stream && loop && !adpcm && got > 0)
        vp_ring_check(d, v, ba, ebo, frame_bytes, cbo - (uint32_t)got,
                      (const float (*)[2])out, got);

    if (cbo > ebo) {                    /* sample ebo has been read */
        if (stream) {
            cbo = 0;
            if (++ssl->ssl_seg >= ssl->count[ssl->ssl_index]) {
                int done = ssl->ssl_index;
                if (ssl_advance_on())
                    ssl->count[done] = 0;
                ssl->ssl_index = done ^ 1;
                ssl->ssl_seg = 0;
                notify(d, v, MCPX_HW_NOTIFIER_SSLA_DONE + done);
            }
        } else if (loop) {
            cbo = lbo;
        } else {
            cbo = ebo;
            voice_off(d, v);
        }
    }
    vword_set(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO, cbo);
    return got;
}

/* `want` samples into out, across a loop's wraps and a stream's segment
 * boundaries, stopping where the voice ends or runs dry. */
static int voice_fetch_run(MCPXAPUState *d, uint16_t v, float (*out)[2], int want)
{
    int got = 0;

    for (int calls = 0; got < want && calls < 64; calls++) {
        int n = voice_fetch(d, v, out + got, want - got);
        if (n <= 0)
            break;
        got += n;
        if (!voice_is_on(d, v))
            break;
    }
    return got;
}

/* ============================================================
 * Envelopes (V3) and LFOs (V4)
 * ============================================================ */

typedef struct EnvRegs {
    hwaddr   time_word;                 /* attack rate, delay time */
    hwaddr   shape_word;                /* decay rate, hold time, sustain */
    hwaddr   release_word;
    uint32_t release_mask;
    hwaddr   level_word;
    uint32_t level_mask;
    uint32_t count_mask;                /* in CUR_ECNT */
    uint32_t phase_mask;                /* in PAR_STATE */
    bool     amplitude;
} EnvRegs;

static const EnvRegs s_env_a = {
    NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENVA,
    NV_PAVS_VOICE_TAR_LFO_ENV, NV_PAVS_VOICE_TAR_LFO_ENV_EA_RELEASERATE,
    NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL,
    NV_PAVS_VOICE_CUR_ECNT_EACOUNT, NV_PAVS_VOICE_PAR_STATE_EACUR, true,
};
static const EnvRegs s_env_f = {
    NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENVF,
    NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_EF_RELEASERATE,
    NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EFLVL,
    NV_PAVS_VOICE_CUR_ECNT_EFCOUNT, NV_PAVS_VOICE_PAR_STATE_EFCUR, false,
};

/* The level byte for `units` 2048ths, and the level as a fraction. */
static float env_level(MCPXAPUState *d, uint16_t v, const EnvRegs *e, double units)
{
    int byte = (int)units / 8;
    vword_set(d, v, e->level_word, e->level_mask, (uint32_t)(byte > 255 ? 255 : byte));
    return (float)(units / 2048.0);
}

/* One frame of an envelope: its level for the frame, 0..1. */
static float envelope_step(MCPXAPUState *d, uint16_t v, const EnvRegs *e)
{
    unsigned phase = vword(d, v, NV_PAVS_VOICE_PAR_STATE, e->phase_mask);
    uint32_t count = vword(d, v, NV_PAVS_VOICE_CUR_ECNT, e->count_mask);
    uint32_t sustain = vword(d, v, e->shape_word, NV_PAVS_VOICE_CFG_ENVA_EA_SUSTAINLEVEL);
    double sustain_units = floor(sustain * 2048.0 / 255.0);
    double units;
    uint32_t rate;

#define ENV_NEXT() vword_set(d, v, NV_PAVS_VOICE_PAR_STATE, e->phase_mask, phase + 1)
#define ENV_COUNT(c) vword_set(d, v, NV_PAVS_VOICE_CUR_ECNT, e->count_mask, (c))
    switch (phase) {
    case NV_PAVS_VOICE_PAR_STATE_EFCUR_OFF:
        ENV_COUNT(0);
        return env_level(d, v, e, e->amplitude ? 2048.0 : 0.0);

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY:
        if (count == 0)
            ENV_NEXT();
        else
            ENV_COUNT(count - 1);
        return env_level(d, v, e, 0.0);

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK:
        rate = vword(d, v, e->time_word, NV_PAVS_VOICE_CFG_ENV0_EA_ATTACKRATE);
        count = count < 0xFFFF ? count + 1 : 0xFFFF;
        units = rate ? fmin(2048.0, floor(2048.0 * count / (16.0 * rate))) : 2048.0;
        if (rate == 0 || count >= 16 * rate) {
            ENV_NEXT();
            count = 16 * vword(d, v, e->shape_word, NV_PAVS_VOICE_CFG_ENVA_EA_HOLDTIME);
        }
        ENV_COUNT(count);
        return env_level(d, v, e, units);

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD:
        if (count == 0)
            ENV_NEXT();
        else
            ENV_COUNT(count - 1);
        return env_level(d, v, e, 2048.0);

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_DECAY:
        rate = vword(d, v, e->shape_word, NV_PAVS_VOICE_CFG_ENVA_EA_DECAYRATE);
        if (rate == 0) {
            units = 2048.0;
        } else {
            count = count < 0xFFFF ? count + 1 : 0xFFFF;
            units = floor(2048.0 * exp(-(double)count / (2.0 * rate)));
        }
        if (rate == 0 || units <= sustain_units) {
            if (rate)
                units = sustain_units;
            ENV_NEXT();
            count = 0;
        }
        ENV_COUNT(count);
        return env_level(d, v, e, units);

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN:
        ENV_COUNT(0);
        vword_set(d, v, e->level_word, e->level_mask, sustain);
        return (float)(sustain_units / 2048.0);

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE: {
        double start, fall, tail;
        uint32_t t;
        rate = vword(d, v, e->release_word, e->release_mask);
        t = 16 * rate > count ? 16 * rate - count : 0;
        if (rate == 0 || t >= 15 * rate) {
            ENV_NEXT();
            ENV_COUNT(0);
            return 0.0f;
        }
        ENV_COUNT(count ? count - 1 : 0);
        start = 8.0 * vword(d, v, e->level_word, e->level_mask);
        fall = floor(start * exp(-(double)t / (2.0 * rate)));
        tail = floor(start * 2.0 * (15.0 * rate - t) / (2048.0 * rate) + 0.5);
        return (float)((t < 11 * rate ? fmax(fall, tail) : tail) / 2048.0);
    }

    case NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE:
        if (e->amplitude)
            voice_off(d, v);
        return 0.0f;

    default: {
        static int warned;
        if (warned++ < 8)
            fprintf(stderr, "[APU] voice %u: envelope phase %u\n", (unsigned)v, phase);
        return 0.0f;
    }
    }
#undef ENV_NEXT
#undef ENV_COUNT
}

typedef struct LfoOut {
    float attenuation;                  /* 1/64 dB */
    float pitch;                        /* 1/4096 octave */
    float cutoff;                       /* 1/4096 octave */
} LfoOut;

static LfoOut lfo_step(MCPXAPUState *d, uint16_t v)
{
    ApuVoiceRun *r = &d->vp.voice_run[v];
    static const uint32_t delta_mask[2] = { VP_PAVS_TAR_LFO_ENV_A_DELTA, VP_PAVS_TAR_LFO_ENV_F_DELTA };
    uint32_t mod = vword(d, v, VP_PAVS_TAR_LFO_MOD, 0xFFFFFFFFu);
    float wave[2] = { 0.0f, 0.0f };
    LfoOut o;

    if (!r->lfo_started) {
        uint32_t misc = vword(d, v, NV_PAVS_VOICE_CFG_MISC, 0xFFFFFFFFu);
        r->lfo_delay[0] = (misc & VP_PAVS_CFG_MISC_LFO_A_DELAYED)
            ? (uint16_t)vword(d, v, VP_PAVS_PAR_LFO_DELAY, VP_PAVS_PAR_LFO_DELAY_A) : 0;
        r->lfo_delay[1] = (misc & VP_PAVS_CFG_MISC_LFO_F_DELAYED)
            ? (uint16_t)vword(d, v, VP_PAVS_PAR_LFO_DELAY, VP_PAVS_PAR_LFO_DELAY_F) : 0;
        r->lfo_started = true;
    }
    for (int k = 0; k < 2; k++) {
        int p;
        if (r->lfo_delay[k]) {
            r->lfo_delay[k]--;
            continue;
        }
        r->lfo_phase[k] = (uint16_t)(r->lfo_phase[k] + vword(d, v, NV_PAVS_VOICE_TAR_LFO_ENV, delta_mask[k]));
        p = r->lfo_phase[k];
        wave[k] = (float)(p < 0x4000 ? p : p < 0xC000 ? 0x8000 - p : p - 0x10000) / 16384.0f;
    }
    o.attenuation = (int8_t)(mod & 0xFF) * 8.0f * wave[0];
    o.pitch = ((int8_t)((mod >> 8) & 0xFF) * wave[0] + (int8_t)(mod >> 24) * wave[1]) * 32.0f;
    o.cutoff = (int8_t)((mod >> 16) & 0xFF) * 256.0f * wave[0];
    return o;
}

/* ============================================================
 * Resampler (V6)
 * ============================================================ */

/* The interpolator's two inner steps: a row of weights between two table
 * rows, and the 8-point sum. Both are written once with SSE2 (every x86-64)
 * and once in plain C for other hosts, in the same order of operations: the
 * sum adds w[l] x[l] + w[l+4] x[l+4] for each of the four lanes, then lanes
 * 0+2 and 1+3, then those two, so the two paths give the same floats (no
 * fused multiply-add on either: the plain C keeps each product its own
 * statement). */
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
static inline void interp_weights(const float *lo, const float *hi, float a, float *wt)
{
    __m128 va = _mm_set1_ps(a);
    __m128 l0 = _mm_loadu_ps(lo), l1 = _mm_loadu_ps(lo + 4);
    _mm_storeu_ps(wt, _mm_add_ps(l0, _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(hi), l0), va)));
    _mm_storeu_ps(wt + 4, _mm_add_ps(l1, _mm_mul_ps(_mm_sub_ps(_mm_loadu_ps(hi + 4), l1), va)));
}

static inline float interp_dot(const float *wt, const float *x)
{
    __m128 s = _mm_add_ps(_mm_mul_ps(_mm_loadu_ps(wt), _mm_loadu_ps(x)),
                          _mm_mul_ps(_mm_loadu_ps(wt + 4), _mm_loadu_ps(x + 4)));
    s = _mm_add_ps(s, _mm_movehl_ps(s, s));
    s = _mm_add_ss(s, _mm_shuffle_ps(s, s, 1));
    return _mm_cvtss_f32(s);
}
#else
static inline void interp_weights(const float *lo, const float *hi, float a, float *wt)
{
    for (int j = 0; j < APU_INTERP_POINTS; j++) {
        float t = hi[j] - lo[j];
        t = t * a;
        wt[j] = lo[j] + t;
    }
}

static inline float interp_dot(const float *wt, const float *x)
{
    float lane[4];
    for (int l = 0; l < 4; l++) {
        float p = wt[l] * x[l];
        float q = wt[l + 4] * x[l + 4];
        lane[l] = p + q;
    }
    {
        float even = lane[0] + lane[2];
        float odd = lane[1] + lane[3];
        return even + odd;
    }
}
#endif

/* Up to n outputs of voice v into out, the cursor moving step[i] after
 * output i. Source samples are fetched as the cursor reaches them. Returns
 * the outputs made: n, or fewer when an active voice has no data (an
 * underrun: the cursor waits there for the next frame); a voice that ended
 * in the fetch runs on into silence to the end of the n. `mono`: the
 * second channel is a copy of the first (computed once).
 *
 * The window is a sliding view into one buffer per channel that holds it and
 * the samples fetched after it, so moving the cursor on is an index step,
 * not a copy; the buffer is compacted only when a fetch needs the room. */
#define SRC_CHUNK 256
static int voice_resample(MCPXAPUState *d, uint16_t v, float (*out)[2],
                          const uint32_t *step, int n, bool mono)
{
    enum { CAP = APU_INTERP_POINTS + SRC_CHUNK };
    ApuVoiceRun *r = &d->vp.voice_run[v];
    float buf[2][CAP];
    float got_pairs[SRC_CHUNK][2];
    int base = 0, filled = APU_INTERP_POINTS, k;
    uint64_t reach, need;
    uint32_t ahead;
    bool dry = false, ended = false;

    if (n <= 0)
        return 0;
    tables_build();
    if (!r->primed) {
        memset(r->win, 0, sizeof(r->win));
        r->ahead = APU_INTERP_START;
        r->pending = 0;
        r->primed = true;
    }
    /* Samples taken in before the last output: every whole unit the cursor
     * passes before it. */
    reach = r->ahead;
    for (k = 0; k < n - 1; k++)
        reach += step[k];
    need = reach >> 16;
    memcpy(buf[0], r->win[0], sizeof(r->win[0]));
    memcpy(buf[1], r->win[1], sizeof(r->win[1]));
    ahead = r->ahead;

    for (k = 0; k < n; k++) {
        uint32_t frac;
        while (ahead >= 0x10000) {
            if (base + APU_INTERP_POINTS == filled) {
                /* The window's next sample is not in the buffer yet. */
                if (filled == CAP || (need && !dry && !ended && CAP - filled < 32)) {
                    memmove(buf[0], buf[0] + base, sizeof(float) * APU_INTERP_POINTS);
                    memmove(buf[1], buf[1] + base, sizeof(float) * APU_INTERP_POINTS);
                    filled = APU_INTERP_POINTS;
                    base = 0;
                }
                if (need && !dry && !ended) {
                    int want = need < (uint64_t)(CAP - filled) ? (int)need : CAP - filled;
                    int got = voice_fetch_run(d, v, got_pairs, want);
                    for (int i = 0; i < got; i++) {
                        buf[0][filled + i] = got_pairs[i][0];
                        buf[1][filled + i] = got_pairs[i][1];
                    }
                    filled += got;
                    need -= (uint64_t)got;
                    if (got < want) {
                        if (voice_is_on(d, v))
                            dry = true;
                        else
                            ended = true;
                    }
                }
                if (base + APU_INTERP_POINTS == filled) {
                    if (!ended) {
                        /* Underrun: no output from here. */
                        memcpy(r->win[0], buf[0] + base, sizeof(r->win[0]));
                        memcpy(r->win[1], buf[1] + base, sizeof(r->win[1]));
                        r->ahead = ahead;
                        return k;
                    }
                    buf[0][filled] = buf[1][filled] = 0.0f;    /* past the end */
                    filled++;
                } else if (r->pending < APU_INTERP_POINTS - 1 - APU_INTERP_CENTRE) {
                    r->pending++;
                }
            } else if (r->pending < APU_INTERP_POINTS - 1 - APU_INTERP_CENTRE) {
                r->pending++;
            }
            base++;
            ahead -= 0x10000;
        }
        frac = ahead;
        if (frac == 0) {
            out[k][0] = buf[0][base + APU_INTERP_CENTRE];
            out[k][1] = buf[1][base + APU_INTERP_CENTRE];
        } else {
            float wt[APU_INTERP_POINTS];
            interp_weights(s_lagrange[frac >> 8], s_lagrange[(frac >> 8) + 1],
                           (frac & 0xFF) / 256.0f, wt);
            out[k][0] = interp_dot(wt, buf[0] + base);
            out[k][1] = mono ? out[k][0] : interp_dot(wt, buf[1] + base);
        }
        ahead += step[k];
    }
    memcpy(r->win[0], buf[0] + base, sizeof(r->win[0]));
    memcpy(r->win[1], buf[1] + base, sizeof(r->win[1]));
    r->ahead = ahead;
    return n;
}

/* The resampler forgets its window (the GP return voices, which skip it). */
static void resampler_forget(ApuVoiceRun *r)
{
    memset(r->win, 0, sizeof(r->win));
    r->primed = false;
    r->pending = 0;
}

/* ============================================================
 * Filters (V9-V13) and HRTF (V14)
 * ============================================================ */

/* A filter's f from a cutoff value in 1/4096 octave (V9). */
static float filter_f(double x)
{
    int k = (int)floor(x / 4.0);
    int octave = (int)floor(k / 1024.0);
    double c = ldexp(exp2((k - octave * 1024) / 1024.0) * 65536.0, octave);
    return (float)(fmin(round(c), 65535.0) / 65536.0);
}

/* Filter values are kept to 1/524288 (a 16th of a 24-bit step), halves
 * rounded up (V10). The filters work in those units -- every value scaled by
 * 2^19 -- which changes no result (scaling by a power of two commutes with
 * float rounding) and leaves only the rounding itself in each step.
 *
 * round_up_half(y) = floor(y + 0.5), without the library call (SSE2 has no
 * floor instruction): below 2^22 in magnitude, adding and taking away
 * 1.5 * 2^23 rounds a float to a whole number (to nearest, the host's
 * default mode), and one step down where that went up makes it the floor.
 * Filter values (under 8.0 full scale) are always there; a larger one takes
 * the slow way, and one that is not a number is cleared, as it would hold
 * the voice silent for good. */
#define FILTER_UNITS 524288.0f

static inline float round_up_half(float y)
{
    const float magic = 12582912.0f;
    float z = y + 0.5f, w;

    if (fabsf(z) < 4194304.0f) {
        w = z + magic;
        w = w - magic;                  /* IEEE arithmetic: not folded away */
        return w > z ? w - 1.0f : w;
    }
    return z == z ? floorf(z) : 0.0f;
}

static float fround(float x)
{
    return round_up_half(x * FILTER_UNITS) * (1.0f / FILTER_UNITS);
}

/* One sample through a state variable filter, all in filter units: the band
 * output is left in s->band, the low-pass is returned. */
static inline float svf_step(ApuSvfState *s, float f, float q, float in)
{
    float high = round_up_half(in - s->low - q * s->band);
    s->band = round_up_half(s->band + f * high);
    s->low = round_up_half(s->low + f * s->band);
    return s->low;
}

/* What the HRTF did this run, for the one log line (apu_core.c): the voices
 * it filtered (each counted once) and voice-frames. The first one is logged
 * as it happens. Frame thread only. */
static uint64_t s_hrtf_seen[MCPX_HW_MAX_VOICES / 64];
static unsigned s_hrtf_voices, s_hrtf_frames;

static void hrtf_count(uint16_t v, uint16_t handle)
{
    s_hrtf_frames++;
    if (s_hrtf_seen[v / 64] & (1ull << (v % 64)))
        return;
    s_hrtf_seen[v / 64] |= 1ull << (v % 64);
    if (!s_hrtf_voices++)
        fprintf(stderr, "[APU] HRTF: first 3D voice filtered (voice %u, entry %u)\n",
                (unsigned)v, (unsigned)handle);
}

void mcpx_apu_vp_hrtf_stats(unsigned *voices, unsigned *frames)
{
    *voices = s_hrtf_voices;
    *frames = s_hrtf_frames;
}

/* The HRTF's two ears for a frame of mono input (V14); taps and ITD move
 * from last frame's to the entry's across the frame. */
static void hrtf_run(ApuVoiceRun *r, const float taps[2][HRTF_NUM_TAPS], float itd,
                     const float in[FRAME][2], float ears[FRAME][2])
{
    float from_tap[2][HRTF_NUM_TAPS];
    float from_itd;

    itd = fmaxf(-(float)APU_HRTF_MAX_DELAY, fminf(itd, (float)APU_HRTF_MAX_DELAY));
    if (!r->hrtf_ran) {
        memcpy(from_tap, taps, sizeof(from_tap));
        from_itd = itd;
    } else {
        memcpy(from_tap, r->hrtf_tap, sizeof(from_tap));
        from_itd = r->hrtf_itd;
    }
    for (int n = 0; n < FRAME; n++) {
        float w = n / (float)FRAME;
        float now_itd = from_itd + (itd - from_itd) * w;
        for (int ear = 0; ear < 2; ear++) {
            float *line = r->hrtf_line[ear];
            float delay = ear == 0 ? now_itd : -now_itd;
            int whole;
            float part, acc = 0.0f;
            line[r->hrtf_at] = in[n][ear];
            if (delay < 0.0f)
                delay = 0.0f;
            whole = (int)delay;
            part = delay - (float)whole;
            for (int k = 0; k < HRTF_NUM_TAPS; k++) {
                int at = (r->hrtf_at - whole - k + 2 * APU_HRTF_LINE) % APU_HRTF_LINE;
                float x = line[at];
                if (part > 0.0f)
                    x = x * (1.0f - part) + line[(at - 1 + APU_HRTF_LINE) % APU_HRTF_LINE] * part;
                acc += (from_tap[ear][k] + (taps[ear][k] - from_tap[ear][k]) * w) * x;
            }
            ears[n][ear] = acc;
        }
        r->hrtf_at = (r->hrtf_at + 1) % APU_HRTF_LINE;
    }
    memcpy(r->hrtf_tap, taps, sizeof(r->hrtf_tap));
    r->hrtf_itd = itd;
    r->hrtf_ran = true;
}

/* ============================================================
 * Diagnostics: the mix study (RECOMP_MIX_TRACE=<file>, BO-114)
 *
 * What a host mixer could tell apart, measured: nothing here feeds back
 * into the mix, and with the variable unset each hook is one branch.
 *
 *   ON id=<n> v=<voice> f=<vp frame> stack=<a>,<b>,...
 *       a voice turned on (NV1BA0_PIO_VOICE_ON): the title's return
 *       addresses on the guest stack of the thread that did it, innermost
 *       first (mcpx_apu_set_voice_tag_hook)
 *   OFF id=<n> v=<voice> f=<vp frame>
 *   V t=<s> id=<n> v=<voice> 3d= st= stream= fmt= fmode= hrtf= rate= ea=
 *     ba=<buffer base> ebo=<end offset> frames=<vp frames mixed> src=<rms of
 *     the samples before gain, s16 units> bins=<8> vols=<8, attenuation>
 *     spk=<sum of squares the voice put into each speaker: FL FR C LFE SL SR
 *     in 5.1, L R in stereo> peak=<its largest speaker sample>
 *       once a second for every voice that mixed anything
 *   O t=<s> ch=<n> sq=<sum of squares per channel> peak=<per channel, before
 *     the clamp> over=<samples past full scale per channel> n=<samples>
 * ============================================================ */

static FILE *s_mix_f;
static unsigned s_mix_serial, s_mix_frames, s_mix_secs;
static struct MixVoice {
    unsigned id, frames;
    double src_sq, spk_sq[APU_SPK_CHANNELS];
    float peak, rate, ea;
    uint32_t fmt, ba, ebo;
    uint8_t bins[8], fmode, hrtf, d3;
    uint16_t vols[8];
} s_mix_v[MCPX_HW_MAX_VOICES];
static double s_mix_out_sq[APU_SPK_CHANNELS];
static float s_mix_out_peak[APU_SPK_CHANNELS];
static unsigned s_mix_out_over[APU_SPK_CHANNELS], s_mix_out_n, s_mix_out_ch;

void mcpx_apu_set_voice_tag_hook(mcpx_apu_voice_tag_fn fn) { s_mix_tag_fn = fn; }

int mcpx_apu_mix_trace_on(void)
{
    if (s_mix_on < 0) {
        const char *e = recomp_env(RENV_MIX_TRACE);
        s_mix_f = e && *e && *e != '0' ? fopen(e, "w") : NULL;
        s_mix_on = s_mix_f != NULL;
        if (e && *e && *e != '0')
            fprintf(stderr, "[APU] mix trace -> %s%s\n", e, s_mix_f ? "" : " (open failed)");
    }
    return s_mix_on;
}

void mcpx_apu_mix_trace_out(const float *acc, int nch, int n)
{
    s_mix_out_ch = (unsigned)nch;
    for (int i = 0; i < n; i++)
        for (int c = 0; c < nch && c < APU_SPK_CHANNELS; c++) {
            float x = acc[i * nch + c], a = fabsf(x);
            s_mix_out_sq[c] += (double)x * x;
            if (a > s_mix_out_peak[c]) s_mix_out_peak[c] = a;
            if (a > 1.0f) s_mix_out_over[c]++;
        }
    s_mix_out_n += (unsigned)n;
}

static void mix_trace_on_off(MCPXAPUState *d, unsigned v, int on)
{
    const uint32_t *st;
    char line[16 * 9 + 1];
    int len = 0;

    (void)d;
    if (!mcpx_apu_mix_trace_on() || v >= MCPX_HW_MAX_VOICES)
        return;
    if (!on) {
        fprintf(s_mix_f, "OFF id=%u v=%u f=%u\n", s_mix_v[v].id, v, s_mix_frames);
        return;
    }
    st = s_von_stack[v];
    line[0] = 0;
    for (int i = 0; i < s_von_nstack[v]; i++)
        len += snprintf(line + len, sizeof(line) - (size_t)len, "%s%08X", i ? "," : "", st[i]);
    s_mix_v[v].id = ++s_mix_serial;
    fprintf(s_mix_f, "ON id=%u v=%u f=%u stack=%s\n", s_mix_v[v].id, v, s_mix_frames, line);
}

/* gain[b]: route b's gain into its bin this frame, headroom included. */
static void mix_trace_voice(MCPXAPUState *d, unsigned v, const float samples[FRAME][2],
                            unsigned channels, const int bin[8], const uint16_t vol[8],
                            const float gain[8], float ea, float rate, int fmode)
{
    struct MixVoice *m = &s_mix_v[v];
    static apu_spk_map map;
    static int have_map;
    float spk[APU_SPK_CHANNELS][FRAME];
    int six = d->monitor.channels == APU_SPK_CHANNELS;
    int nsp = six ? APU_SPK_CHANNELS : 2;

    if (!have_map) { mcpx_apu_speaker_map_get(map); have_map = 1; }
    memset(spk, 0, sizeof(spk));
    for (int b = 0; b < 8; b++) {
        float g = gain[b];
        int sp;
        if (six) {
            sp = map[bin[b]];
            g *= mcpx_apu_bin_feed_gain(bin[b]);
        } else {
            sp = bin[b] & 1;            /* the stereo fold: even left, odd right */
        }
        if (sp < 0 || sp >= nsp || g == 0.0f)
            continue;
        for (int i = 0; i < FRAME; i++)
            spk[sp][i] += g * samples[i][(unsigned)b % channels];
    }
    for (int c = 0; c < nsp; c++)
        for (int i = 0; i < FRAME; i++) {
            float a = fabsf(spk[c][i]);
            m->spk_sq[c] += (double)spk[c][i] * spk[c][i];
            if (a > m->peak) m->peak = a;
        }
    for (int i = 0; i < FRAME; i++)
        m->src_sq += (double)samples[i][0] * samples[i][0];
    m->frames++;
    m->rate = rate; m->ea = ea; m->fmode = (uint8_t)fmode;
    m->d3 = v < MCPX_HW_MAX_3D_VOICES;
    m->hrtf = m->d3 && vword(d, (uint16_t)v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                             NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE) != HRTF_NULL_HANDLE;
    m->fmt = vword(d, (uint16_t)v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFFu);
    m->ba = vword(d, (uint16_t)v, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA);
    m->ebo = vword(d, (uint16_t)v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO);
    for (int b = 0; b < 8; b++) { m->bins[b] = (uint8_t)bin[b]; m->vols[b] = vol[b]; }
    if (!(m->fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE)) {
        /* A buffer's bytes, once: which wave of the title's wave
         * dictionaries it is (matched against the disc's files offline).
         * ba is an offset into the VP's scatter-gather space; the pages
         * behind it need not be contiguous, so each chunk stays in a page. */
        static uint32_t seen[4096];
        uint32_t pa = (uint32_t)sge_resolve(d, m->ba);
        uint32_t h = (pa * 2654435761u) >> 20, k;
        for (k = 0; k < 4096 && seen[(h + k) & 4095] && seen[(h + k) & 4095] != pa; k++) {}
        if (pa && k < 4096 && !seen[(h + k) & 4095]) {
            uint32_t o2 = 0x400;
            seen[(h + k) & 4095] = pa;
            if (((m->ba + o2) & 0xFFF) > 0x1000 - 32) o2 += 0x40;
            fprintf(s_mix_f, "B ba=%06X pa=%08X ebo=%u fmt=%08X o2=%u hex=", m->ba, pa, m->ebo, m->fmt, o2);
            for (int c = 0; c < 2; c++) {
                uint32_t a = c ? (uint32_t)sge_resolve(d, m->ba + o2) : pa;
                const uint8_t *p8 = (const uint8_t *)mcpx_apu_phys(a);
                int lim = 0x1000 - (int)(a & 0xFFF);
                if (lim > 32) lim = 32;
                for (int i = 0; p8 && i < lim; i++) fprintf(s_mix_f, "%02X", p8[i]);
                fputc(c ? '\n' : ',', s_mix_f);
            }
        }
        m->ba = pa;                     /* reported as the physical address: the wave's identity */
    }
}

/* RECOMP_MIX_TRACE_REC=<file> (with RECOMP_MIX_TRACE): the mix loop's
 * inputs and its result, raw, for tests/apu_bus's replay: per voice a 'V'
 * record (voice, channels, the eight bins and gains, the 32 samples), per
 * VP frame an 'F' record (the 32 mixbins after every voice). From
 * RECOMP_MIX_TRACE_REC_START seconds (default 0) for
 * RECOMP_MIX_TRACE_REC_SECONDS (default 10). RECOMP_MIX_TRACE_REC_START=@path:
 * from the moment the file path exists (looked for once a second), for a
 * driver that knows when the race is on. The gains recorded are the frame's
 * targets; the mix itself ramps to them across the frame (V2). */
static FILE *s_rec_f;
static int s_rec_state = -1;            /* -1 unread, 0 off, 1 waiting, 2 recording, 3 done */
static unsigned s_rec_start, s_rec_frames_left, s_rec_multipass;
static char s_rec_trigger[1024];

static int mix_rec_on(void)
{
    if (s_rec_state < 0) {
        const char *e = getenv("RECOMP_MIX_TRACE_REC"), *t;
        s_rec_state = 0;
        if (e && *e && mcpx_apu_mix_trace_on() && (s_rec_f = fopen(e, "wb")) != NULL) {
            t = getenv("RECOMP_MIX_TRACE_REC_START");
            s_rec_start = t && *t != '@' ? (unsigned)atoi(t) * 1500u : 0;
            if (t && *t == '@')
                snprintf(s_rec_trigger, sizeof(s_rec_trigger), "%s", t + 1);
            t = getenv("RECOMP_MIX_TRACE_REC_SECONDS");
            s_rec_frames_left = (t ? (unsigned)atoi(t) : 10u) * 1500u;
            s_rec_state = 1;
        }
    }
    return s_rec_state == 2;
}

static void mix_rec_voice(unsigned v, const float samples[FRAME][2], unsigned channels,
                          const int bin[8], const float gain[8], int multipass)
{
    struct { uint8_t tag, channels; uint16_t v; int32_t bin[8]; float g[8]; } h;

    memset(&h, 0, sizeof(h));
    h.tag = 'V'; h.channels = (uint8_t)channels; h.v = (uint16_t)v;
    for (int b = 0; b < 8; b++) {
        h.bin[b] = bin[b];
        h.g[b] = gain[b];
    }
    if (multipass)
        s_rec_multipass++;
    fwrite(&h, sizeof(h), 1, s_rec_f);
    fwrite(samples, sizeof(float) * 2, FRAME, s_rec_f);
}

static void mix_rec_frame(const float mixbins[NUM_MIXBINS][FRAME])
{
    if (s_rec_state == 1 && s_rec_trigger[0]) {
        FILE *t = s_mix_frames % 1500 == 0 ? fopen(s_rec_trigger, "rb") : NULL;
        if (t) { fclose(t); s_rec_trigger[0] = 0; s_rec_start = 0; }
    }
    if (s_rec_state == 1 && !s_rec_trigger[0] && s_mix_frames >= s_rec_start) {
        s_rec_state = 2;                /* from the next frame's first voice */
        return;
    }
    if (s_rec_state != 2)
        return;
    fputc('F', s_rec_f);
    fwrite(mixbins, sizeof(float) * FRAME, NUM_MIXBINS, s_rec_f);
    if (--s_rec_frames_left == 0) {
        fclose(s_rec_f);
        s_rec_f = NULL;
        s_rec_state = 3;
        fprintf(stderr, "[APU] mix trace: recording done (%u multipass voice frames)\n",
                s_rec_multipass);
    }
}

static void mix_trace_report(MCPXAPUState *d)
{
    if (!mcpx_apu_mix_trace_on() || ++s_mix_frames % 1500)
        return;
    s_mix_secs++;
    for (unsigned v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        struct MixVoice *m = &s_mix_v[v];
        if (!m->frames)
            continue;
        fprintf(s_mix_f, "V t=%u id=%u v=%u 3d=%u st=%u stream=%u fmt=%08X fmode=%u hrtf=%u"
                " rate=%.4f ea=%.3f ba=%08X ebo=%u frames=%u src=%.1f"
                " bins=%u,%u,%u,%u,%u,%u,%u,%u vols=%03X,%03X,%03X,%03X,%03X,%03X,%03X,%03X"
                " spk=%.6g,%.6g,%.6g,%.6g,%.6g,%.6g peak=%.5f\n",
                s_mix_secs, m->id, v, m->d3,
                (unsigned)((m->fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0),
                (unsigned)((m->fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0),
                m->fmt, m->fmode, m->hrtf, m->rate, m->ea, m->ba, m->ebo, m->frames,
                sqrt(m->src_sq / ((double)m->frames * FRAME)) * 32768.0,
                m->bins[0], m->bins[1], m->bins[2], m->bins[3],
                m->bins[4], m->bins[5], m->bins[6], m->bins[7],
                m->vols[0], m->vols[1], m->vols[2], m->vols[3],
                m->vols[4], m->vols[5], m->vols[6], m->vols[7],
                m->spk_sq[0], m->spk_sq[1], m->spk_sq[2], m->spk_sq[3],
                m->spk_sq[4], m->spk_sq[5], m->peak);
        m->frames = 0; m->src_sq = 0; m->peak = 0;
        memset(m->spk_sq, 0, sizeof(m->spk_sq));
    }
    fprintf(s_mix_f, "T t=%u wall=%ld\n", s_mix_secs, (long)time(NULL));
    if (s_bus_rt) {
        /* The mixer's own meters: each bus's level into the mix and its
         * sounding voices. */
        apu_bus_meters mm;
        apu_bus_get_meters(&mm);
        fprintf(s_mix_f, "M t=%u", s_mix_secs);
        for (int b = 0; b < apu_bus_count(); b++) {
            char key[32];
            apu_bus_key(b, key, sizeof(key));
            fprintf(s_mix_f, " %s=%.1f/%.1f", key, mm.bus_rms_db[b], mm.bus_voices[b]);
        }
        fprintf(s_mix_f, " duck=%.1f lim=%.1f\n", mm.duck_db, mm.limiter_db);
    }
    fprintf(s_mix_f, "O t=%u ch=%u sq=%.6g,%.6g,%.6g,%.6g,%.6g,%.6g"
            " peak=%.4f,%.4f,%.4f,%.4f,%.4f,%.4f over=%u,%u,%u,%u,%u,%u n=%u"
            " hrtf_sub=%u,%u,%u,%u hrtf_hr=%u\n", s_mix_secs, s_mix_out_ch,
            s_mix_out_sq[0], s_mix_out_sq[1], s_mix_out_sq[2], s_mix_out_sq[3],
            s_mix_out_sq[4], s_mix_out_sq[5],
            s_mix_out_peak[0], s_mix_out_peak[1], s_mix_out_peak[2],
            s_mix_out_peak[3], s_mix_out_peak[4], s_mix_out_peak[5],
            s_mix_out_over[0], s_mix_out_over[1], s_mix_out_over[2],
            s_mix_out_over[3], s_mix_out_over[4], s_mix_out_over[5], s_mix_out_n,
            d->vp.hrtf_submix[0], d->vp.hrtf_submix[1], d->vp.hrtf_submix[2],
            d->vp.hrtf_submix[3], d->vp.hrtf_headroom);
    {
        /* RECOMP_MIX_TRACE_GP=<from>-<to> (hex offsets into the effects
         * image): its states as the title has them now, every 10 s. */
        static int gp = -1;
        static unsigned long g0, g1;
        if (gp < 0) {
            const char *e = getenv("RECOMP_MIX_TRACE_GP");
            gp = e && sscanf(e, "%lx-%lx", &g0, &g1) == 2 && g1 > g0;
        }
        if (gp && s_mix_secs % 10 == 0) {
            extern void mcpx_apu_mix_trace_gp(MCPXAPUState *, FILE *, unsigned, uint32_t, uint32_t);
            mcpx_apu_mix_trace_gp(d, s_mix_f, s_mix_secs, (uint32_t)g0, (uint32_t)g1);
        }
    }
    memset(s_mix_out_sq, 0, sizeof(s_mix_out_sq));
    memset(s_mix_out_peak, 0, sizeof(s_mix_out_peak));
    memset(s_mix_out_over, 0, sizeof(s_mix_out_over));
    s_mix_out_n = 0;
    fflush(s_mix_f);
}

/* RECOMP_ORACLE_CAP (apu_oracle_cap.c): plain dumps, off by default. */
int apu_ocap_on(void);
void apu_ocap_voice(const void *a, uint32_t an, const void *b, uint32_t bn);

/* A voice buffer in the GP model's export block (apu_dsp.c): 1 + its
 * mixbin, else 0. */
int mcpx_apu_gp_export_buffer(MCPXAPUState *d, uint32_t pa);
int apu_gp_wired(void);

/* What the mixer's classifier is told about voice v (apu_bus.h). */
struct bus_fill_ctx { MCPXAPUState *d; unsigned v; const int *bin; uint32_t pa, ba; };

static int bus_fill(void *ctx_, apu_bus_voice *o)
{
    struct bus_fill_ctx *c = (struct bus_fill_ctx *)ctx_;
    MCPXAPUState *d = c->d;
    uint32_t fmt = vword(d, (uint16_t)c->v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFFu);
    uint32_t ebo = vword(d, (uint16_t)c->v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO);

    o->stream = (fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) != 0;
    o->stereo = (fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    o->fmt = fmt;
    for (int b = 0; b < 8; b++)
        o->bins[b] = (uint8_t)c->bin[b];
    /* At least this many bytes: ADPCM is the densest, 36 bytes for 64. */
    o->bytes = (ebo + 1) / 16 * 9 * (o->stereo ? 2u : 1u);
    if (!o->stream && c->pa) {
        static const uint32_t offs[2] = { 0x400, 0x440 };
        const uint8_t *at[2] = { NULL, NULL };
        if ((c->ba & 0xFFF) <= 0x1000 - 16)
            o->head = mcpx_apu_phys(c->pa);
        for (int k = 0; k < 2; k++)
            if (o->bytes >= offs[k] + 16 && ((c->ba + offs[k]) & 0xFFF) <= 0x1000 - 16)
                at[k] = mcpx_apu_phys(sge_resolve(d, c->ba + offs[k]));
        o->at_400 = at[0];
        o->at_440 = at[1];
    }
    o->stack = s_von_stack[c->v];
    o->nstack = s_von_nstack[c->v];
    o->gp_return = !o->stream && c->pa ? mcpx_apu_gp_export_buffer(d, c->pa) : 0;
    return 1;
}

/* ============================================================
 * One voice's frame
 * ============================================================ */

/* A looping 32-bit buffer voice at pitch 0 whose buffer lies in the GP
 * model's export block (apu_dsp.c): a title's return voice (BO-119). */
static bool voice_plays_gp_export(MCPXAPUState *d, uint16_t v, double pitch)
{
    uint32_t fmt;

    if (!apu_gp_wired() || pitch != 0.0)
        return false;
    fmt = vword(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFFu);
    if ((fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE) || !(fmt & NV_PAVS_VOICE_CFG_FMT_LOOP) ||
        GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE) != NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B32)
        return false;
    return mcpx_apu_gp_export_buffer(d, (uint32_t)sge_resolve(d,
               vword(d, v, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA))) != 0;
}

/* The GP return voice's frame: the block as it is, one frame after the bins
 * it was made from (the voices are mixed before the GP stage runs), not
 * through the interpolator, whose look-ahead would take each frame's first
 * samples from the block before. Returns the samples made. */
static int voice_gp_export_frame(MCPXAPUState *d, uint16_t v, float samples[FRAME][2])
{
    ApuVoiceRun *r = &d->vp.voice_run[v];
    int made = 0;

    if (r->pending) {
        /* Back over what the interpolator fetched and has not played. */
        uint32_t len = 1 + vword(d, v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO);
        uint32_t cbo = vword(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO);
        vword_set(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO,
                  (cbo + len - r->pending % len) % len);
    }
    resampler_forget(r);
    for (int tries = 0; made < FRAME && tries < 4 && voice_is_on(d, v); tries++) {
        int n = voice_fetch(d, v, samples + made, FRAME - made);
        if (n < 0)
            break;
        made += n;
    }
    return made;
}

/* Gain of route b into its bin, as a factor, for a gain in 1/16384 (V2). */
static float bin_scale(MCPXAPUState *d, int bin)
{
    return 1.0f / (float)(16384u << d->vp.submix_headroom[bin & 31]);
}

/* The host mixer on: the voice's routes by bus. A 3D voice's routes take
 * different signals (the ears, the room), so they go in one call per
 * signal, each with only its own routes' gains. Gains are the frame's
 * targets (no in-frame ramp) [AntBox choice]. */
static void bus_mix(MCPXAPUState *d, uint16_t v, float mixbins[NUM_MIXBINS][FRAME],
                    const float *route_src[8], const int bin[8], const float g[8],
                    const float (*samples)[2], unsigned channels, bool plain)
{
    struct bus_fill_ctx fc = { d, v, bin, 0, 0 };
    int bus;

    if (!vword(d, v, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_DATA_TYPE)) {
        fc.ba = vword(d, v, NV_PAVS_VOICE_CUR_PSL_START, NV_PAVS_VOICE_CUR_PSL_START_BA);
        fc.pa = (uint32_t)sge_resolve(d, fc.ba);
    }
    bus = apu_bus_voice_bus(v, s_von_serial[v], fc.pa, bus_fill, &fc);
    if (s_bus_audition)
        return;                         /* a clip loops in their place */
    if (bus == APU_BUS_BYPASS) {
        /* The input of an in-place GP effect: as with the mixer off. */
        for (int b = 0; b < 8; b++)
            for (int i = 0; i < FRAME; i++)
                mixbins[bin[b]][i] += g[b] * route_src[b][i];
        return;
    }
    if (plain) {
        apu_bus_mix_voice(s_bus_rt, bus, mixbins, samples, channels, bin, g);
        return;
    }
    /* One call per distinct signal, with only its routes' gains. */
    for (int b = 0; b < 8; b++) {
        float gg[8] = { 0 }, mono[FRAME][2];
        bool first = true;
        for (int c = 0; c < b; c++)
            if (route_src[c] == route_src[b])
                first = false;
        if (!first)
            continue;
        for (int c = 0; c < 8; c++)
            if (route_src[c] == route_src[b])
                gg[c] = g[c];
        for (int i = 0; i < FRAME; i++)
            mono[i][0] = mono[i][1] = route_src[b][i];
        apu_bus_mix_voice(s_bus_rt, bus, mixbins, (const float (*)[2])mono, 1, bin, gg);
    }
}

static void voice_process(MCPXAPUState *d, float mixbins[NUM_MIXBINS][FRAME],
                          float monitor[FRAME][2], uint16_t v)
{
    ApuVoiceRun *r = &d->vp.voice_run[v];
    struct McpxApuDebugVoice *dbg = &g_dbg.vp.v[v];
    uint32_t fmt = vword(d, v, NV_PAVS_VOICE_CFG_FMT, 0xFFFFFFFFu);
    bool stereo = (fmt & NV_PAVS_VOICE_CFG_FMT_STEREO) != 0;
    bool three_d = v < MCPX_HW_MAX_3D_VOICES;
    bool multipass = (fmt & NV_PAVS_VOICE_CFG_FMT_MULTIPASS) != 0;
    unsigned channels;
    float ef, ea, rate;
    double pitch, pitch_from;
    LfoOut lfo;
    uint32_t step[FRAME];
    float samples[FRAME][2];
    int made = 0;
    int bin[8];
    uint16_t vol[8];
    uint32_t target[8];
    float gain_now[8];
    uint16_t handle = HRTF_NULL_HANDLE;
    bool spatial, dls2, peq, i3dl2;
    int fmode;
    double bend;
    float room[FRAME], ears[FRAME][2];
    uint32_t level;

    dbg->active = true;
    dbg->stereo = stereo;
    dbg->paused = vword(d, v, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_PAUSED) != 0;
    if (dbg->paused)
        return;

    /* Envelopes, LFOs and pitch, once a frame before it plays (V3-V5). */
    ef = envelope_step(d, v, &s_env_f);
    lfo = lfo_step(d, v);
    pitch = (int16_t)vword(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK, NV_PAVS_VOICE_TAR_PITCH_LINK_PITCH)
          + (int8_t)vword(d, v, NV_PAVS_VOICE_CFG_ENV0, NV_PAVS_VOICE_CFG_ENV0_EF_PITCHSCALE) * 32.0 * ef
          + lfo.pitch;
    {
        double speed = exp2(pitch / 4096.0);
        rate = (float)(1.0 / speed);
        dbg->rate = rate;
        pitch_from = r->has_pitch ? r->pitch : pitch;
        if (pitch_from == pitch) {
            /* A steady pitch: every sample's step is the same. */
            uint32_t s = (uint32_t)(speed * 65536.0);
            for (int i = 0; i < FRAME; i++)
                step[i] = s;
        } else {
            for (int i = 0; i < FRAME; i++)
                step[i] = (uint32_t)(exp2((pitch_from + (pitch - pitch_from) * i / (double)FRAME)
                                          / 4096.0) * 65536.0);
        }
    }
    r->pitch = pitch;
    r->has_pitch = true;
    ea = envelope_step(d, v, &s_env_a);

    memset(samples, 0, sizeof(samples));
    dbg->multipass = multipass;
    if (multipass) {
        /* Its bin, read as 24-bit samples and scaled back up (V15). */
        int mp = (int)GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_MULTIPASS_BIN);
        int headroom = (int)GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_HEADROOM);
        dbg->multipass_bin = (uint8_t)mp;
        for (int i = 0; i < FRAME; i++) {
            float x = floorf(mixbins[mp][i] * 8388608.0f + 0.5f);
            x = fminf(fmaxf(x, -8388608.0f), 8388607.0f) / 8388608.0f;
            samples[i][0] = samples[i][1] = ldexpf(x, headroom);
        }
        if (fmt & NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX)
            memset(mixbins[mp], 0, sizeof(mixbins[0]));
        made = voice_is_on(d, v) ? FRAME : 0;   /* not if its envelope ended it */
    } else if (!voice_is_on(d, v)) {
        return;                         /* ended by its envelope */
    } else if (voice_plays_gp_export(d, v, pitch)) {
        made = voice_gp_export_frame(d, v, samples);
    } else {
        made = voice_resample(d, v, samples, step, FRAME, !stereo);
    }
    /* Ended this frame with nothing made: nothing to mix. A voice that
     * ended inside the frame keeps what it made (its last samples, sample
     * EBO among them; apexJCL e80b05e, MIT). */
    if (made == 0 && !voice_is_on(d, v))
        return;

    bin[0] = (int)vword(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V0BIN);
    bin[1] = (int)vword(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V1BIN);
    bin[2] = (int)vword(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V2BIN);
    bin[3] = (int)vword(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V3BIN);
    bin[4] = (int)vword(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V4BIN);
    bin[5] = (int)vword(d, v, NV_PAVS_VOICE_CFG_VBIN, NV_PAVS_VOICE_CFG_VBIN_V5BIN);
    bin[6] = (int)GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_V6BIN);
    bin[7] = (int)GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_V7BIN);
    if (three_d)
        for (int b = 0; b < 4; b++)
            bin[b] = d->vp.hrtf_submix[b];
    {
        uint32_t va = vword(d, v, NV_PAVS_VOICE_TAR_VOLA, 0xFFFFFFFFu);
        uint32_t vb = vword(d, v, NV_PAVS_VOICE_TAR_VOLB, 0xFFFFFFFFu);
        uint32_t vc = vword(d, v, NV_PAVS_VOICE_TAR_VOLC, 0xFFFFFFFFu);
        vol[0] = (uint16_t)GET_MASK(va, NV_PAVS_VOICE_TAR_VOLA_VOLUME0);
        vol[1] = (uint16_t)GET_MASK(va, NV_PAVS_VOICE_TAR_VOLA_VOLUME1);
        vol[2] = (uint16_t)GET_MASK(vb, NV_PAVS_VOICE_TAR_VOLB_VOLUME2);
        vol[3] = (uint16_t)GET_MASK(vb, NV_PAVS_VOICE_TAR_VOLB_VOLUME3);
        vol[4] = (uint16_t)GET_MASK(vc, NV_PAVS_VOICE_TAR_VOLC_VOLUME4);
        vol[5] = (uint16_t)GET_MASK(vc, NV_PAVS_VOICE_TAR_VOLC_VOLUME5);
        vol[6] = (uint16_t)((GET_MASK(vc, NV_PAVS_VOICE_TAR_VOLC_VOLUME6_B11_8) << 8) |
                            (GET_MASK(vb, NV_PAVS_VOICE_TAR_VOLB_VOLUME6_B7_4) << 4) |
                            GET_MASK(va, NV_PAVS_VOICE_TAR_VOLA_VOLUME6_B3_0));
        vol[7] = (uint16_t)((GET_MASK(vc, NV_PAVS_VOICE_TAR_VOLC_VOLUME7_B11_8) << 8) |
                            (GET_MASK(vb, NV_PAVS_VOICE_TAR_VOLB_VOLUME7_B7_4) << 4) |
                            GET_MASK(va, NV_PAVS_VOICE_TAR_VOLA_VOLUME7_B3_0));
    }
    for (int b = 0; b < 8; b++) {
        dbg->bin[b] = (uint8_t)bin[b];
        dbg->vol[b] = vol[b];
        s_vstat[v].bins[b] = (uint8_t)bin[b];
        s_vstat[v].vols[b] = vol[b];
    }
    s_vstat[v].ea = ea;
    s_vstat[v].rate = rate;
    s_vstat[v].vol0 = vol[0]; s_vstat[v].vol1 = vol[1];
    s_vstat[v].bin0 = (uint8_t)bin[0]; s_vstat[v].bin1 = (uint8_t)bin[1];

    if ((g_dbg_voice_monitor >= 0 && v != g_dbg_voice_monitor) || mcpx_apu_debug_is_muted(v))
        return;

    /* A 3D voice plays its first channel alone (V7). */
    if (three_d && stereo) {
        for (int i = 0; i < FRAME; i++)
            samples[i][1] = samples[i][0];
        stereo = false;
    }
    channels = stereo ? 2 : 1;
    if (three_d)
        handle = (uint16_t)vword(d, v, NV_PAVS_VOICE_CFG_HRTF_TARGET,
                                 NV_PAVS_VOICE_CFG_HRTF_TARGET_HANDLE);
    spatial = three_d && handle != HRTF_NULL_HANDLE;

    /* Filters (V8-V13). */
    fmode = (int)vword(d, v, NV_PAVS_VOICE_CFG_MISC, NV_PAVS_VOICE_CFG_MISC_FMODE);
    if (spatial) {
        dls2 = fmode == 1;
        peq = fmode == 2;
    } else if (stereo) {
        dls2 = fmode == 1;
        peq = fmode == 2;
    } else {
        dls2 = (fmode & 1) != 0;
        peq = fmode >= 2;
    }
    i3dl2 = spatial && fmode != 0;
    bend = (int8_t)vword(d, v, NV_PAVS_VOICE_CFG_ENV1, NV_PAVS_VOICE_CFG_ENV1_EF_FCSCALE) * 256.0 * ef
         + lfo.cutoff;
    /* A mono voice's two channels are the same signal through the same
     * coefficients: each filter runs on the first and is copied. */
    if (dls2) {
        for (int ch = 0; ch < (int)channels; ch++) {
            uint32_t w = vword(d, v, NV_PAVS_VOICE_TAR_FCA + ch * 4, 0xFFFFFFFFu);
            float f = filter_f((int16_t)(w & 0xFFFF) + bend);
            float q = (float)(w >> 16) / 32768.0f;
            float f0 = r->dls2_ran ? r->dls2_f[ch] : f;
            for (int i = 0; i < FRAME; i++)
                samples[i][ch] = svf_step(&r->dls2[ch], f0 + (f - f0) * (i / (float)FRAME), q,
                                          samples[i][ch] * FILTER_UNITS) * (1.0f / FILTER_UNITS);
            r->dls2_f[ch] = f;
        }
        if (channels == 1) {
            for (int i = 0; i < FRAME; i++)
                samples[i][1] = samples[i][0];
            r->dls2[1] = r->dls2[0];
            r->dls2_f[1] = r->dls2_f[0];
        }
    }
    r->dls2_ran = dls2;
    if (peq) {
        float q = ldexpf(1.0f, -(int)vword(d, v, NV_PAVS_VOICE_CFG_MISC, VP_PAVS_CFG_MISC_PARAEQ_Q));
        for (int ch = 0; ch < (int)channels; ch++) {
            hwaddr word = spatial ? NV_PAVS_VOICE_TAR_FCA
                        : stereo ? NV_PAVS_VOICE_TAR_FCA + ch * 4 : NV_PAVS_VOICE_TAR_FCB;
            uint32_t w = vword(d, v, word, 0xFFFFFFFFu);
            float f = filter_f((int16_t)(w & 0xFFFF) + bend);
            float g = (int16_t)(w >> 16) / 8192.0f * q;
            float f0 = r->peq_ran ? r->peq_f[ch] : f;
            for (int i = 0; i < FRAME; i++) {
                float x = samples[i][ch] * FILTER_UNITS;
                svf_step(&r->peq[ch], f0 + (f - f0) * (i / (float)FRAME), q, x);
                samples[i][ch] = round_up_half(x + g * r->peq[ch].band) * (1.0f / FILTER_UNITS);
            }
            r->peq_f[ch] = f;
        }
        if (channels == 1) {
            for (int i = 0; i < FRAME; i++)
                samples[i][1] = samples[i][0];
            r->peq[1] = r->peq[0];
            r->peq_f[1] = r->peq_f[0];
        }
    }
    r->peq_ran = peq;
    if (i3dl2) {
        uint32_t w = vword(d, v, NV_PAVS_VOICE_TAR_FCB, 0xFFFFFFFFu);
        float a_direct = (float)(w & 0xFFFF) / 65536.0f;
        float a_room = (float)(w >> 16) / 65536.0f;
        for (int i = 0; i < FRAME; i++) {
            float x = samples[i][0];
            r->direct = fround(x + (r->direct - x) * a_direct);
            r->room = fround(x + (r->room - x) * a_room);
            samples[i][0] = samples[i][1] = r->direct;
            room[i] = r->room;
        }
    }

    /* The ears (V14). audio.hrtf / RECOMP_APU_HRTF=0 turns the filter off
     * (mcpx_apu_hrtf_on, apu_core.c); the ears then hear the voice. */
    if (spatial) {
        if (handle < HRTF_ENTRY_COUNT && mcpx_apu_hrtf_on()) {
            hrtf_run(r, (const float (*)[HRTF_NUM_TAPS])d->vp.hrtf.entries[handle].hrir,
                     d->vp.hrtf.entries[handle].itd, (const float (*)[2])samples, ears);
            hrtf_count(v, handle);
        } else {
            memcpy(ears, samples, sizeof(ears));
        }
    }

    /* Route gains (V2). */
    level = (uint32_t)lrintf(ea * 2048.0f);
    for (int b = 0; b < 8; b++) {
        if (three_d && b < 4 && !spatial)
            target[b] = 0;
        else if (vol[b] == 0xFFF)
            target[b] = 0;
        else
            target[b] = (gain_of_attenuation(vol[b] + (int)floorf(lfo.attenuation)) * level) >> 11;
        gain_now[b] = (float)target[b] * bin_scale(d, bin[b]);
    }

    if (mcpx_apu_mix_trace_on()) {
        mix_trace_voice(d, v, (const float (*)[2])samples, channels, bin, vol, gain_now,
                        ea, rate, fmode);
        if (mix_rec_on())
            mix_rec_voice(v, (const float (*)[2])samples, channels, bin, gain_now, multipass);
    }

    /* The custom soundtrack's leveller (apu_level.h): the song's samples
     * scaled before the title's sends and the mixer's buses see them. Not a
     * thing for any other voice, and not run at all when off. */
    if (apu_level_active() && (fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE)) {
        struct bus_fill_ctx lc = { d, v, bin, 0, 0 };
        apu_level_voice(v, s_von_serial[v], bus_fill, &lc, samples, channels);
    }

    /* What each route carries, one plain array a signal. */
    {
        float sig_ch[2][FRAME], sig_ear[2][FRAME];
        const float *route_src[8];
        for (int i = 0; i < FRAME; i++) {
            sig_ch[0][i] = samples[i][0];
            sig_ch[1][i] = samples[i][1];
        }
        if (spatial)
            for (int i = 0; i < FRAME; i++) {
                sig_ear[0][i] = ears[i][0];
                sig_ear[1][i] = ears[i][1];
            }
        for (int b = 0; b < 8; b++) {
            if (three_d && b < 4)
                route_src[b] = spatial ? sig_ear[b / 2] : sig_ch[0];   /* silent if not */
            else if (i3dl2 && (b == 5 || b == 7))
                route_src[b] = room;
            else
                route_src[b] = sig_ch[b % channels];
        }

        if (s_bus_rt) {
            bus_mix(d, v, mixbins, route_src, bin, gain_now, (const float (*)[2])samples,
                    channels, !three_d);
        } else {
            for (int b = 0; b < 8; b++) {
                int from = r->has_gain ? (int)r->gain[b] : 0;
                int delta = (int)target[b] - from;
                float scale = bin_scale(d, bin[b]);
                float *dst = mixbins[bin[b]];
                const float *src = route_src[b];
                if (from == 0 && delta == 0)
                    continue;
                if (delta == 0) {
                    /* A steady gain: one factor for the frame. */
                    float gs = (float)from * scale;
                    for (int i = 0; i < FRAME; i++)
                        dst[i] += src[i] * gs;
                    continue;
                }
                for (int i = 0; i < FRAME; i++) {
                    int part = delta * i;
                    int g = from + (part >= 0 ? part / FRAME : -((-part + FRAME - 1) / FRAME));
                    dst[i] += src[i] * ((float)g * scale);
                }
            }
        }
    }
    for (int b = 0; b < 8; b++)
        r->gain[b] = target[b];
    r->has_gain = true;

    /* RECOMP_ORACLE_CAP (apu_oracle_cap.c): a voice playing 32-bit
     * containers (DirectSound's buffers over DSP memory): where its buffer
     * is and the gain it has into each of its bins this frame. */
    if (apu_ocap_on() && GET_MASK(fmt, NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE) ==
                             NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B32 &&
        !(fmt & NV_PAVS_VOICE_CFG_FMT_DATA_TYPE)) {
        uint32_t w[5 + 8];
        w[0] = v;
        w[1] = fmt;
        w[2] = (uint32_t)sge_resolve(d, vword(d, v, NV_PAVS_VOICE_CUR_PSL_START,
                                              NV_PAVS_VOICE_CUR_PSL_START_BA));
        w[3] = vword(d, v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO);
        w[4] = vword(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO);
        for (int b = 0; b < 8; b++)
            w[5 + b] = (uint32_t)bin[b] | ((uint32_t)vol[b] << 8) | ((uint32_t)(dls2 ? 1 : 0) << 24);
        apu_ocap_voice(w, sizeof(w), gain_now, sizeof(gain_now));
    }

    /* The VP monitor: every voice at its loudest route's gain. */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        float g = 0.0f;
        for (int b = 0; b < 8; b++)
            if (gain_now[b] > g)
                g = gain_now[b];
        for (int i = 0; i < FRAME; i++) {
            monitor[i][0] += g * samples[i][0];
            monitor[i][1] += g * samples[i][1];
        }
    }
}

/* ============================================================
 * The frame: the voice lists, the idle trap
 * ============================================================ */

/* RECOMP_APU_TRACE: every 60 VP frames, each active voice's play offset and
 * end offset, in samples (CBO and EBO as the VP holds them). This is the
 * audio clock Sofdec follows; the drift measurement compares how far these
 * advance with the flip count. */
static void vp_trace_positions(MCPXAPUState *d)
{
    static int trace = -1;
    static unsigned frames;

    if (trace < 0)
        trace = recomp_env(RENV_APU_TRACE) != NULL;
    if (!trace || ++frames % 60)
        return;
    for (int list = 0; list < 3; list++) {
        uint32_t h = d->regs[s_lists[list].top];
        for (int i = 0; h < MCPX_HW_MAX_VOICES && i < MCPX_HW_MAX_VOICES; i++) {
            uint16_t v = (uint16_t)h;
            if (voice_is_on(d, v))
                fprintf(stderr, "[APU] voice %u pos=%u/%u\n", (unsigned)v,
                        vword(d, v, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_CBO),
                        vword(d, v, NV_PAVS_VOICE_PAR_NEXT, NV_PAVS_VOICE_PAR_NEXT_EBO));
            h = vword(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK, NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
        }
    }
}

/* Idle voices a walk found: the first in walk order, and the first after
 * the voice trapped last time (idle traps take turns: from the head every
 * time, a voice the title leaves listed takes every trap and the ones behind
 * it are never reported; upstream 9a4ef85 / rtaranu 43ae6b12 -- MechAssault
 * spun for ever stopping its menu music, voice 0xF2 trapped every frame,
 * 0xF4 never). */
typedef struct IdlePick {
    uint16_t first, after_last;
    bool past_last;
} IdlePick;

static void idle_pick_init(MCPXAPUState *d, IdlePick *p)
{
    p->first = p->after_last = 0xFFFF;
    p->past_last = d->vp.idle_trap_last == 0xFFFF;
}

static void idle_pick_see(MCPXAPUState *d, IdlePick *p, uint16_t v, bool idle)
{
    if (idle) {
        if (p->first == 0xFFFF)
            p->first = v;
        if (p->past_last && p->after_last == 0xFFFF)
            p->after_last = v;
    }
    if (v == d->vp.idle_trap_last)
        p->past_last = true;
}

static uint16_t idle_pick_result(const IdlePick *p)
{
    return p->after_last != 0xFFFF ? p->after_last : p->first;
}

/* The idle-voice trap of a VP frame, without the frame.
 *
 * The hardware VP walks its voice lists every 32-sample frame (0.67 ms) and
 * traps the front end on the first voice it finds off (SE2FE_IDLE_VOICE),
 * which is how DirectSound learns that a VOICE_OFF took effect. The frame
 * thread here renders a whole 256-sample EP period at once and then waits
 * for real time to catch up, so a voice turned off during that wait was only
 * reported at the next period, up to 5.33 ms later -- per voice, since one
 * trap is taken at a time. DirectSound's StopEx-and-wait spins on Sleep(0)
 * until then: Burnout 3 stopping two crash sounds held guest-main ~10 ms, a
 * late frame on the Deck (BO-78). The frame thread's pacing wait calls this
 * when a voice went off, so the trap comes as soon as on hardware; the voice
 * is already silent, so the audio is the same. Returns 1 when it trapped, 0
 * when nothing went off or no listed voice is idle, -1 when the front end
 * is already trapped or the lists are paused (tried again on the next call). */
int mcpx_apu_vp_idle_scan(MCPXAPUState *d)
{
    IdlePick pick;
    uint16_t v;

    if (!s_idle_pending)
        return 0;
    if (fe_trapped(d) || lists_paused(d))
        return -1;
    /* Once per VOICE_OFF: a voice the service routine leaves in the list
     * until its DPC must not trap again and again here (the frame keeps
     * finding it at the frame rate, as the hardware would). */
    s_idle_pending = 0;
    idle_pick_init(d, &pick);
    for (int list = 0; list < 3; list++) {
        uint32_t h = d->regs[s_lists[list].top];
        for (int i = 0; h < MCPX_HW_MAX_VOICES && i < MCPX_HW_MAX_VOICES; i++) {
            uint32_t next;
            v = (uint16_t)h;
            voice_off_sticky(d, v);
            idle_pick_see(d, &pick, v, !voice_is_on(d, v));
            next = vword(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                         NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            if (next == v)
                break;                  /* linked to itself: see the frame */
            h = next;
        }
    }
    v = idle_pick_result(&pick);
    if (v == 0xFFFF)
        return 0;
    fe_run(d, SE2FE_IDLE_VOICE, v);
    if (fe_trapped(d)) {
        d->vp.idle_trap_last = v;
        return 1;
    }
    return 0;                           /* the title does not trap idle voices */
}

/* ---- Voices cut off from their list (RECOMP_APU_ORPHANS=1; D5) ---------
 *
 * A stop-gap, off by default: not hardware (the console's VP never puts a
 * voice back), but a repair for the lists coming apart as the trap-window
 * note above describes. The idea is sp00nznet/xboxrecomp PR #402's (Eric
 * Moffett, MIT; read, not copied): a voice the walk last saw in a list, and
 * now missing from every list for two frames while the front end runs, not
 * linked to itself (the routine's mark for a voice it took out) and not in a
 * list that still loops, goes back after the end of that list -- a chain of
 * such voices whole, from its head, in its own link order (one at a time in
 * handle order turned a chain round, and the next stop unlinked by the wrong
 * order again). With it on, an active self-linked voice is cut out instead
 * of ending the walk (V17), so what was behind it can come back. */
static int s_orphans = -1;
static int8_t s_home[MCPX_HW_MAX_VOICES];       /* the list last seen in; -1 none */
static uint8_t s_gone[MCPX_HW_MAX_VOICES];      /* frames missing since */
static unsigned s_orphans_back;

static void orphans_reset(void)
{
    memset(s_home, -1, sizeof(s_home));
    memset(s_gone, 0, sizeof(s_gone));
}

static int orphans_on(void)
{
    if (s_orphans < 0) {
        const char *e = recomp_env(RENV_APU_ORPHANS);
        s_orphans = (e && *e) ? atoi(e) != 0 : 0;
        orphans_reset();
        if (s_orphans)
            fprintf(stderr, "[APU] apu_orphans: voices cut off from their list"
                            " go back after its end (a stop-gap, not hardware)\n");
    }
    return s_orphans;
}

/* After the walk: seen[v] is 1 + the list the walk met v in, 0 if none;
 * tail[list] the list's last voice (0xFFFF empty), loops[list] whether its
 * walk ran into a cycle. */
static void orphans_pass(MCPXAPUState *d, const uint8_t seen[MCPX_HW_MAX_VOICES],
                         uint16_t tail[3], const bool loops[3])
{
    uint8_t cand[MCPX_HW_MAX_VOICES], pointed[MCPX_HW_MAX_VOICES];
    uint8_t missing[MCPX_HW_MAX_VOICES];
    int n = 0;

    memset(cand, 0, sizeof(cand));
    memset(missing, 0, sizeof(missing));
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++) {
        if (seen[v]) {
            s_home[v] = (int8_t)(seen[v] - 1);
            s_gone[v] = 0;
            continue;
        }
        if (s_home[v] < 0 || loops[s_home[v]])
            continue;
        if (link_of(d, (uint16_t)v) == v) {     /* taken out by the title */
            s_home[v] = -1;
            s_gone[v] = 0;
            continue;
        }
        if (s_gone[v] < 255)
            s_gone[v]++;
        missing[v] = 1;
        if (s_gone[v] >= 2) {
            cand[v] = 1;
            n++;
        }
    }
    if (!n)
        return;

    /* A chain's head: a candidate no missing voice of the same list links
     * to. A voice behind one that went missing a frame later waits for it,
     * so the two go back together, in order. A detached ring of missing
     * voices has no head and stays out (a list that loops is left alone). */
    memset(pointed, 0, sizeof(pointed));
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++)
        if (missing[v]) {
            uint16_t nx = link_of(d, (uint16_t)v);
            if (nx < MCPX_HW_MAX_VOICES && missing[nx] && s_home[nx] == s_home[v])
                pointed[nx] = 1;
        }
    for (int h = 0; h < MCPX_HW_MAX_VOICES; h++) {
            int list, len = 0;
            uint16_t cur, last;
            if (!cand[h] || pointed[h])
                continue;
            list = s_home[h];
            /* A tail the walk met in another list: the lists share a voice,
             * and a put-back here would be one there too. Left alone. */
            if (tail[list] != 0xFFFF && seen[tail[list]] != list + 1)
                continue;
            {
                /* The whole chain eligible, or it waits a frame: a link into
                 * a voice missing for one frame only would cut it. */
                int ready = 1, k = 0;
                for (cur = (uint16_t)h; k < MCPX_HW_MAX_VOICES; k++) {
                    uint16_t nx = link_of(d, cur);
                    if (nx >= MCPX_HW_MAX_VOICES || !missing[nx] || s_home[nx] != list)
                        break;
                    if (!cand[nx]) { ready = 0; break; }
                    cur = nx;
                }
                if (!ready)
                    continue;
            }
            for (cur = (uint16_t)h, last = cur; ; ) {
                uint16_t nx;
                cand[cur] = 0;
                s_gone[cur] = 0;
                last = cur;
                len++;
                nx = link_of(d, cur);
                if (nx >= MCPX_HW_MAX_VOICES || !cand[nx] || s_home[nx] != list)
                    break;
                cur = nx;
            }
            vword_set(d, last, NV_PAVS_VOICE_TAR_PITCH_LINK,
                      NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xFFFF);
            if (tail[list] == 0xFFFF)
                d->regs[s_lists[list].top] = (uint32_t)h;
            else
                vword_set(d, tail[list], NV_PAVS_VOICE_TAR_PITCH_LINK,
                          NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, (uint32_t)h);
            if (++s_orphans_back <= 20)
                fprintf(stderr, "[APU] list %d: voice %04X%s fell out of the list:"
                        " put back after %04X (%u)\n", list, (unsigned)h,
                        len > 1 ? " and the voices it links to" : "",
                        (unsigned)tail[list], s_orphans_back);
            tail[list] = last;
    }
}

void mcpx_apu_vp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    IdlePick pick;
    int64_t lock_wait_start = 0;
    const int orphans = orphans_on();
    uint8_t seen[MCPX_HW_MAX_VOICES];
    uint16_t tail[3] = { 0xFFFF, 0xFFFF, 0xFFFF };
    bool loops[3] = { false, false, false };

    if (orphans)
        memset(seen, 0, sizeof(seen));

    tables_build();
    memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));

    /* The host mixer: off (the default) this is one branch. */
    if (apu_bus_enabled()) {
        static int8_t map[32];
        mcpx_apu_speaker_map_get(map);  /* each frame: the send policy is live */
        s_bus_rt = apu_bus_frame_begin(d->monitor.channels, map);
        s_bus_audition = s_bus_rt && apu_bus_audition_playing();
    } else {
        s_bus_rt = NULL;
        s_bus_audition = 0;
    }

    idle_pick_init(d, &pick);
    d->vp.walking = true;
    for (int list = 0; list < 3; list++) {
        hwaddr top = s_lists[list].top, current = s_lists[list].current, next = s_lists[list].next;
        uint16_t prev = 0xFFFF;

        d->regs[current] = d->regs[top];
        for (int i = 0; d->regs[current] != 0xFFFF; i++) {
            uint16_t v;
            bool idle;
            if (i >= MCPX_HW_MAX_VOICES) {
                loops[list] = true;
                break;                  /* a cycle */
            }
            /* A handle past the voice table (a link read while DirectSound
             * rewrites it) ends the list (MarkPremier 46a36953a, MIT:
             * Turok). */
            if (d->regs[current] >= MCPX_HW_MAX_VOICES) {
                static unsigned bad;
                if (bad++ < 8)
                    fprintf(stderr, "[APU] list %d: voice handle %04X past the "
                            "table after %04X: list ends\n", list,
                            (unsigned)d->regs[current], prev);
                break;
            }
            v = (uint16_t)d->regs[current];
            voice_off_sticky(d, v);
            /* Before the link is read: the wait drops d->lock, and the
             * title may relink or turn off the voice meanwhile. */
            if (voice_is_on(d, v) && voice_is_locked(d, v))
                voice_wait_unlocked(d, v, &lock_wait_start);
            d->regs[next] = vword(d, v, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                  NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE);
            idle = !voice_is_on(d, v);

            /* A voice linked to itself. DirectSound's idle-voice routine
             * (JSRF sub_001A2E2E) takes a stopped buffer's voices out by
             * pointing the voice before them past them and linking each to
             * itself. When the voice before was not the one it took for the
             * predecessor -- the list and DirectSound's own order had come
             * apart -- the removed voice stayed reachable and the walk went
             * round it up to 256 times a frame: the only idle voice the trap
             * ever reached, the ones behind it never reported (JSRF froze;
             * Eric Moffett f6bd4aaeefb8, upstream #387, MIT). An idle one is
             * cut out of the list, as the routine meant; an active one is
             * played once and ends the walk. */
            if (d->regs[next] == v) {
                d->regs[next] = 0xFFFF;
                if (!idle && orphans) {
                    /* RECOMP_APU_ORPHANS: cut out, played this once; the
                     * orphan pass puts back what was behind it. */
                    static unsigned cut;
                    if (prev == 0xFFFF)
                        d->regs[top] = 0xFFFF;
                    else
                        vword_set(d, prev, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                  NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xFFFF);
                    if (++cut <= 20)
                        fprintf(stderr, "[APU] list %d: active voice %04X links "
                                "to itself but is still listed after %04X: "
                                "unlinked (%u)\n", list, v, prev, cut);
                    voice_process(d, mixbins, d->vp.sample_buf, v);
                    idle_pick_see(d, &pick, v, idle);
                    break;
                }
                if (idle) {
                    static unsigned healed;
                    if (prev == 0xFFFF)
                        d->regs[top] = 0xFFFF;
                    else
                        vword_set(d, prev, NV_PAVS_VOICE_TAR_PITCH_LINK,
                                  NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xFFFF);
                    if (++healed <= 20)
                        fprintf(stderr, "[APU] list %d: idle voice %04X links "
                                "to itself but is still listed after %04X: "
                                "unlinked (%u)\n", list, v, prev, healed);
                    break;
                }
            }
            if (!idle)
                voice_process(d, mixbins, d->vp.sample_buf, v);
            idle_pick_see(d, &pick, v, idle);
            if (orphans && !seen[v])
                seen[v] = (uint8_t)(list + 1);
            prev = v;
            d->regs[current] = d->regs[next];
        }
        tail[list] = (d->regs[top] == 0xFFFF) ? 0xFFFF : prev;
    }
    if (orphans && !fe_trapped(d) && !lists_paused(d))
        orphans_pass(d, seen, tail, loops);
    walk_end(d);

    /* One trap at a time: a second idle voice in the same frame would
     * overwrite FEDECPARAM before the ISR has read the first; the rest trap
     * on later frames, once the ISR has resumed the front end. None while the
     * title has the lists paused: the ISR would edit them beside it. */
    {
        uint16_t v = idle_pick_result(&pick);
        if (v != 0xFFFF && !fe_trapped(d) && !lists_paused(d)) {
            fe_run(d, SE2FE_IDLE_VOICE, v);
            d->vp.idle_trap_last = v;
        }
    }

    if (s_bus_rt) {
        if (s_bus_audition)
            apu_bus_audition_mix(s_bus_rt, mixbins);
        apu_bus_frame_end(s_bus_rt, mixbins);
    }
    if (s_mix_on > 0 && s_rec_state > 0)
        mix_rec_frame((const float (*)[NUM_SAMPLES_PER_FRAME])mixbins);

    vp_trace_positions(d);
    vp_stat_report();
    mix_trace_report(d);
    {
        static unsigned ring_frames, ring_secs;
        if (s_ring_on > 0 && ++ring_frames % 1500 == 0)
            vp_ring_report(++ring_secs);
    }

    /* The VP monitor: the voices alone, into the monitor's frame. */
    if (d->monitor.point == MCPX_APU_DEBUG_MON_VP) {
        int off = (d->ep_frame_div % 8) * NUM_SAMPLES_PER_FRAME;
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            for (int c = 0; c < 2; c++) {
                float x = d->vp.sample_buf[i][c] * 32767.0f;
                d->monitor.frame_buf[off + i][c] +=
                    (int16_t)(x > 32767.0f ? 32767.0f : x < -32768.0f ? -32768.0f : x);
            }
        memset(d->vp.sample_buf, 0, sizeof(d->vp.sample_buf));
        memset(mixbins, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    }
}

/* ============================================================
 * Init, finalize, reset
 * ============================================================ */

void mcpx_apu_vp_init(MCPXAPUState *d)
{
    (void)d;
    tables_build();
}

void mcpx_apu_vp_finalize(MCPXAPUState *d)
{
    (void)d;
}

void mcpx_apu_vp_reset(MCPXAPUState *d)
{
    tables_build();
    /* Methods queued behind a trap belong to the state being reset; they
     * ran at the next resume, against the new state (moff3tt 556a2337). */
    s_fe_queued = 0;
    d->vp.ssl_base_page = 0;
    d->vp.hrtf_headroom = 0;
    memset(d->vp.ssl, 0, sizeof(d->vp.ssl));
    memset(d->vp.hrtf_submix, 0, sizeof(d->vp.hrtf_submix));
    memset(d->vp.submix_headroom, 0, sizeof(d->vp.submix_headroom));
    memset(d->vp.voice_locked, 0, sizeof(d->vp.voice_locked));
    memset(d->vp.lock_wait_exempt, 0, sizeof(d->vp.lock_wait_exempt));
    d->vp.idle_trap_last = 0xFFFF;
    d->vp.lists_paused = 0;
    d->vp.sync_due = false;
    for (int v = 0; v < MCPX_HW_MAX_VOICES; v++)
        apu_voice_run_clear(&d->vp.voice_run[v]);
    orphans_reset();
    s_order_open = false;
}

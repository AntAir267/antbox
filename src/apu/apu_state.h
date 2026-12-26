/*
 * The APU's state: one MCPXAPUState holds the register file, the frame
 * thread's bookkeeping, the voice processor's own state and the output
 * stage's buffers. apu_core.c owns it; apu_voice.c and apu_dsp.c work on it.
 *
 * AntBox's own file (MIT, see LICENSE), 2026-12-09. It replaced the
 * xemu-derived state header (LGPL); the field names the toolkit's APU code
 * uses are kept, and fields nothing used (worker-thread dispatch, the GP/EP
 * register files and DSP markers, QEMU device and memory-region members,
 * the throttle statistics) are gone.
 */
#pragma once

#include "apu_shim.h"
#include "apu_regs.h"
#include "apu_debug.h"
#include "apu_adpcm.h"   /* adpcm_decode_block (BSD-3-Clause) */
#include "apu_voice.h"   /* ApuVoiceRun, HRTF_NUM_TAPS */

typedef struct MCPXAPUState MCPXAPUState;

/* ---- Voice processor --------------------------------------------------- */

/* A stream voice's two scatter-gather lists (SSL A and B): where each
 * list's entries start, how many there are, and the one playing. */
typedef struct MCPXAPUVPSSLData {
    uint32_t base[MCPX_HW_SSLS_PER_VOICE];
    uint8_t count[MCPX_HW_SSLS_PER_VOICE];
    int ssl_index;              /* the list playing: 0 = A, 1 = B */
    int ssl_seg;                /* the entry within it */
} MCPXAPUVPSSLData;

typedef struct MCPXAPUVPState {
    ApuVoiceRun voice_run[MCPX_HW_MAX_VOICES];  /* running state per voice */
    MCPXAPUVPSSLData ssl[MCPX_HW_MAX_VOICES];
    int ssl_base_page;

    /* Headroom (a right shift) per mixbin, and the HRTF routes' own. */
    uint8_t submix_headroom[NUM_MIXBINS];
    uint8_t hrtf_headroom;
    uint8_t hrtf_submix[4];

    /* Voices the title holds with VOICE_LOCK, one bit each, and those the
     * frame stopped waiting for (mixed as they stand until unlocked). */
    uint64_t voice_locked[4];
    uint64_t lock_wait_exempt[4];
    uint16_t idle_trap_last;    /* the idle voice trapped last */

    /* The title's pause of the voice lists (PIO 0x10C) and its sync (0x104),
     * apu_voice.c. All under d->lock but lists_paused, which a SECTL write
     * also clears (without the lock: read it through lists_paused()). */
    int  lists_paused;          /* by the method, and not resumed yet */
    bool pause_waited;          /* the frame thread has waited for this pause */
    bool walking;               /* a frame's walk of the lists is under way */
    bool sync_due;              /* a sync to answer when the walk ends, */
    uint32_t sync_fenaddr;      /* and FENADDR as it was sent */

    /* HRTF filter table the title loads: per entry, two ears' taps and the
     * interaural delay. */
    struct {
        int current_entry;
        struct {
            float hrir[2][HRTF_NUM_TAPS];
            float itd;
        } entries[HRTF_ENTRY_COUNT];
    } hrtf;

    float sample_buf[NUM_SAMPLES_PER_FRAME][2];   /* the frame's monitor mix */

    uint32_t inbuf_sge_handle;
    uint32_t outbuf_sge_handle;
} MCPXAPUVPState;

/* ---- GP and EP ---------------------------------------------------------
 * No DSP program runs (apu_dsp.c); each processor only reports that it is
 * not real-time. */
typedef struct MCPXAPUGPState { bool realtime; } MCPXAPUGPState;
typedef struct MCPXAPUEPState { bool realtime; } MCPXAPUEPState;

/* ---- The APU ------------------------------------------------------------ */
struct MCPXAPUState {
    /* The frame thread and its hand-shakes with the title's threads. */
    QemuThread apu_thread;
    QemuMutex lock;
    QemuCond cond;
    QemuCond idle_cond;
    bool exiting;
    bool set_irq;               /* re-evaluate the interrupt line after the frame */
    bool pause_requested;
    bool host_paused;           /* the in-game overlay (kernel_pause.h) */
    bool is_idle;

    uint8_t *ram_ptr;           /* the guest's RAM */

    MCPXAPUVPState vp;
    MCPXAPUGPState gp;
    MCPXAPUEPState ep;

    uint32_t regs[0x20000];     /* the MMIO block, one word per byte offset */

    /* Frame timing: 8 frames of 32 samples make one EP period. */
    int ep_frame_div;
    int sleep_acc_us;
    int frame_count;
    int64_t frame_count_time_ms;
    int64_t next_frame_time_us;

    /* What the host hears. */
    struct {
        McpxApuDebugMonitorPoint point;
        int16_t frame_buf[256][2];
        /* 5.1 (channels 6): the output stage writes the six speaker feeds
         * here instead of frame_buf (apu_speakers.h order). channels is the
         * layout the title mixes for, fixed at init: 2 or 6. */
        int channels;
        int16_t frame_buf6[256][6];
        void *stream;           /* unused by the backends; kept NULL */
        int queued_bytes_low, queued_bytes_high;
    } monitor;
};

/* ---- Entry points between the APU's files ---------------------------- */

/* Voice processor (apu_voice.c) */
void mcpx_apu_vp_init(MCPXAPUState *d);
void mcpx_apu_vp_finalize(MCPXAPUState *d);
void mcpx_apu_vp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME]);
int  mcpx_apu_vp_idle_scan(MCPXAPUState *d);
/* The lists are paused by the title: waits a moment for the resume, once per
 * pause (apu_voice.c). d->lock held; true when it waited. */
bool mcpx_apu_vp_wait_resume(MCPXAPUState *d);
void mcpx_apu_vp_reset(MCPXAPUState *d);
/* FECTL was written: runs the methods queued while the front end was trapped
 * (apu_voice.c). */
void mcpx_apu_fe_resumed(MCPXAPUState *d);
/* The voices the HRTF filtered since start-up, and voice-frames (apu_voice.c). */
void mcpx_apu_vp_hrtf_stats(unsigned *voices, unsigned *frames);

/* XGSCNT, the global sample counter: advanced by the frame thread, one
 * frame's samples at a time (apu_core.c). */
void mcpx_apu_xgscnt_advance(MCPXAPUState *d, uint32_t samples);

/* Output stage (apu_dsp.c): no DSP program runs */
void mcpx_apu_dsp_init(MCPXAPUState *d);
void mcpx_apu_update_dsp_preference(MCPXAPUState *d);
void mcpx_apu_dsp_frame(MCPXAPUState *d, float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME]);
void mcpx_apu_dsp_ack_poll(MCPXAPUState *d);

/* Monitor (host output): call after each 32-sample frame; on the last frame
 * of an EP period it adds the software mixer and test tone to frame_buf and
 * hands those 256 samples to the device. */
void mcpx_apu_monitor_frame(MCPXAPUState *d);

/* Frame-thread pacing at an EP-period boundary: 0 = render the next period
 * now, else microseconds to wait before asking again. See apu_core.c. */
int64_t mcpx_apu_pace_step(MCPXAPUState *d, int64_t now_us);

/* Debug globals */
extern MCPXAPUState *g_state;
extern struct McpxApuDebug g_dbg, g_dbg_cache;
extern int g_dbg_voice_monitor;
extern uint64_t g_dbg_muted_voices[4];

/* RECOMP_APU_TRACE: idle-voice traps against interrupt deliveries. Traps are
 * counted under the APU lock, holder_delivered by the gate holder, the rest
 * by the frame thread. */
typedef struct {
    unsigned traps, delivered, held_frames, forced;
    unsigned posted;            /* found the gate held: left for its holder */
    unsigned holder_delivered;  /* run by the gate holder at a safe point */
    unsigned se_frames;         /* VP/DSP frames run (se_frame), cumulative */
    unsigned fe_trapped_frames; /* frames that found FECTL trapped */
    unsigned xcnt_off_frames;   /* frames rendered through SECTL's counters off a moment */
} ApuIrqStats;
extern ApuIrqStats apu_irq_stats;

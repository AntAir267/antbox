/*
 * The APU's debug view: a per-frame snapshot the voice processor and the
 * output stage write for inspection (a debugger, a trace), and the monitor
 * point that chooses which stage the host hears.
 *
 * AntBox's own file (MIT, see LICENSE), 2026-12-09. Only what the APU code
 * writes is here; nothing in the toolkit reads the snapshot back yet.
 */
#ifndef MCPX_APU_DEBUG_H
#define MCPX_APU_DEBUG_H

#include <stdbool.h>
#include <stdint.h>

/* Which stage's output reaches the host. The state starts zeroed, so the
 * first value (the normal output) is the default; MON_VP means the voice
 * processor's mix is heard directly and the output stage stays out of it. */
typedef enum McpxApuDebugMonitorPoint {
    MCPX_APU_DEBUG_MON_AC97 = 0,
    MCPX_APU_DEBUG_MON_VP,
    MCPX_APU_DEBUG_MON_GP,
    MCPX_APU_DEBUG_MON_EP,
    MCPX_APU_DEBUG_MON_GP_OR_EP
} McpxApuDebugMonitorPoint;

/* One voice as the voice processor last played it. */
struct McpxApuDebugVoice {
    bool active, paused, stereo, multipass;
    uint8_t multipass_bin;
    uint8_t bin[8];        /* the eight routes' mixbins */
    uint16_t vol[8];       /* and their volumes, as the voice holds them */
    float rate;            /* the playback rate the voice processor worked out */
};

struct McpxApuDebugVp {
    struct McpxApuDebugVoice v[256];
};

struct McpxApuDebugDsp {
    int cycles;            /* always 0: no DSP program runs */
};

struct McpxApuDebug {
    struct McpxApuDebugVp vp;
    struct McpxApuDebugDsp gp, ep;
    int frames_processed;
    float utilization;
    bool gp_realtime, ep_realtime;
};

#ifdef __cplusplus
extern "C" {
#endif

/* Per-voice mute for debugging: none is muted. */
static inline bool mcpx_apu_debug_is_muted(uint16_t v) { (void)v; return false; }

#ifdef __cplusplus
}
#endif

#endif /* MCPX_APU_DEBUG_H */

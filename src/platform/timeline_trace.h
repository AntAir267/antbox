/*
 * timeline_trace.h - RECOMP_TRACE=timeline=<file.json>: one timeline across
 * the runtime's threads, in the Chrome trace-event format that
 * ui.perfetto.dev (and chrome://tracing) opens.
 *
 * The per-second lines (pb_cpu, pacing, frametime) say how much; this says
 * when, and beside what: a row per thread, each span where it happened, so
 * a late frame can be followed from the guest's swap through the
 * executor's walk and vblank hold to the Vulkan present, with the APU and
 * KeTickCount threads' wakes and the guest's waits alongside.
 *
 * What is recorded (each where the work is, see the call sites):
 *   nv2a-ack     walk (a push-buffer segment), hold (FLIP_STALL's vblank
 *                wait, inside its walk), on_flip (the backend's present,
 *                inside its walk), idle (from one walk's end to the next's
 *                start: the ack loop polling or asleep)
 *   guest frames a row of its own: from the walk that first read one swap
 *                to the walk that read the next. The guest's PUT write is a
 *                plain store nothing traps, so the executor's first sight
 *                of it is the nearest time there is (within its ~50 us
 *                poll when it is idle; later when it was busy or holding)
 *   guest threads every blocking kernel call (kernel_wake.h's list) of
 *                50 us or more, named by ordinal, arg the guest call site;
 *                spin-wait sleep (xbox_SpinWait's sleep, arg the loop's VA)
 *   vulkan       vk submit (queue lock + vkQueueSubmit), vk present
 *                (vkQueuePresentKHR), on the thread that calls them
 *   mcpx-apu     apu frame (one frame's processing), apu throttle (the wait
 *                for the next frame's time)
 *   ke-tick      tick: an instant at each wake, arg its lateness in us
 *
 * Memory is bounded: a ring of RECOMP_TRACE=timeline_events (262144 by
 * default, ~40 bytes each) keeps the newest events; at exit (atexit and
 * the window's ExitProcess hook) the ring is written out, and with
 * RECOMP_TRACE=timeline_secs=<s> also every s seconds from a thread of its
 * own (the file is replaced whole, so a killed run keeps the last one).
 *
 * Off, every call site costs one load and a branch: xbox_TlOn reads a
 * cached flag, and a span's end is behind its start's time being non-zero.
 * The pattern:
 *
 *     uint64_t t0 = xbox_TlNow();          // 0 when off
 *     ... the work ...
 *     if (t0)
 *         xbox_TlSpan("walk", t0, xbox_HostNowNs(), words);
 *
 * Names are string literals (the ring keeps the pointer), JSON-safe.
 * Spans on one thread must nest (a span inside another ends before it), as
 * Perfetto needs; spans that would overlap go on a track of their own
 * (xbox_TlTrack). tools/perf/timeline.py --check verifies a file.
 */
#ifndef XBOX_TIMELINE_TRACE_H
#define XBOX_TIMELINE_TRACE_H

#include <stdint.h>
#include "host_time.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -1 until the environment is read, then 0 (off) or 1. */
extern volatile int xbox_tl_on_;
int xbox_TlInit(void);

static inline int xbox_TlOn(void)
{
    int v = xbox_tl_on_;
    return v >= 0 ? v : xbox_TlInit();
}

/* The span clock (xbox_HostNowNs) when the trace is on, else 0. */
static inline uint64_t xbox_TlNow(void)
{
    return xbox_TlOn() ? xbox_HostNowNs() : 0;
}

/* A span [t0, t1] (xbox_HostNowNs) on the calling thread; arg is shown
 * with it. Nothing when off. */
void xbox_TlSpan(const char *name, uint64_t t0, uint64_t t1, uint32_t arg);
/* A mark at t on the calling thread. */
void xbox_TlInstant(const char *name, uint64_t t, uint32_t arg);

/* A row that is not a thread, for spans that would not nest on the thread
 * that records them. Returns its id (the same for the same name), or -1. */
int  xbox_TlTrack(const char *name);
void xbox_TlTrackSpan(int track, const char *name, uint64_t t0, uint64_t t1, uint32_t arg);

/* The calling thread's row name (copied; the OS name otherwise). */
void xbox_TlThreadName(const char *name);

/* Write the ring to the file now. Returns the events written, -1 on
 * failure or when off. Any thread; one write at a time. */
long xbox_TlFlush(void);

/* Tests: start recording to path with a ring of `events` (0: the default),
 * whatever the environment says; xbox_TlStop flushes and turns it off. */
void xbox_TlStart(const char *path, unsigned events);
void xbox_TlStop(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_TIMELINE_TRACE_H */

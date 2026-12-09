/*
 * host_time.h - a monotonic nanosecond clock and a sleep that honours it.
 *
 * The kernel's vblank schedule, the frame-pacing trace and a title's own
 * pacers (BLiNX 2's BlockUntilVerticalBlank) all need sub-millisecond time.
 * Sleep() is whole milliseconds and, on native Windows without
 * timeBeginPeriod, rounds to the 15.6 ms system tick; a schedule run on it
 * fires vblanks milliseconds off their edges.
 *
 * xbox_HostNowNs reads the same performance counter on Windows that the
 * kernel's millisecond clock reads, so ms and ns deadlines compare on one
 * clock. xbox_HostSleepNs may return early or late (signals, Wine's timer
 * server): callers re-read the clock against their absolute deadline rather
 * than trusting it.
 */
#ifndef XBOX_HOST_TIME_H
#define XBOX_HOST_TIME_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Nanoseconds on a monotonic clock with an arbitrary epoch. */
uint64_t xbox_HostNowNs(void);

/* Sleep about `ns` nanoseconds; 0 returns at once. */
void xbox_HostSleepNs(uint64_t ns);

/* xbox_HostSleepNs for the one thread that sleeps here (the kernel's timer
 * thread), ended early by xbox_HostSleepWake from any thread. A wake that
 * comes while it is not asleep ends its next sleep at once. */
void xbox_HostSleepWakeableNs(uint64_t ns);
void xbox_HostSleepWake(void);
/* 1 when a xbox_HostSleepWake came that no wakeable sleep has taken yet:
 * for the sleeper's busy-waits (take it with xbox_HostSleepWakeableNs(0)).
 * One load; may be a moment behind the wake. */
int  xbox_HostSleepWakePending(void);

/* For a thread that keeps a clock with xbox_HostSleepNs (the kernel's timer
 * thread): ask the host to wake it on time. macOS wakes an ordinary thread's
 * nanosleep 3.7 ms late on average (8 ms at worst) even on an idle machine,
 * at any QoS class, which put the 600-vblank windows at 13.4-20.0 ms; a
 * time-constraint (real-time) thread wakes within ~20 us. Nothing elsewhere.
 * Call on the thread itself. */
void xbox_HostTimerThreadInit(void);

/* ── A gap in the run: the machine slept, or the process was stopped ──
 *
 * xbox_HostWakeTick is called by a thread that wakes every few milliseconds
 * (the kernel's timer thread, each pass). When a second or more went by
 * between two calls -- on the host clock (a stopped process; a sleep on
 * macOS and Windows, whose clocks count it) or on the clock that counts the
 * machine's sleep where the host clock does not (Linux: CLOCK_BOOTTIME) --
 * it says so in the log once and tells the listeners, on that thread: they
 * set a flag and return (the audio sink closes its device and opens the
 * default output anew, the Vulkan presenter makes a new swapchain).
 *
 * The guest's clocks are not held back over the gap, as they are not over
 * the overlay's pause (kernel_pause.h): the vblank schedule restarts from
 * now when it finds itself more than 100 ms behind, periodic timers are due
 * one period from now, the APU's frame clock restarts, and a title that
 * steps by elapsed time is bounded by its own catch-up limit. On Linux the
 * host clock does not count a sleep at all. */
void xbox_HostWakeTick(void);
/* fn(gap_ns) at each gap; `what` is the listener's part of the log line
 * ("the audio queue"). At most 4. Any thread, before the gap. */
void xbox_HostWakeListener(const char *what, void (*fn)(uint64_t gap_ns));

/* ── The guest's clock, and a run that does not wait for it ──
 *
 * Everything the title can read time from (the vblank schedule, rdtsc and
 * the performance counter, KeTickCount, the system and interrupt time, the
 * kernel's timers and delays, the APU's frame clock, a scripted pad's
 * presses) is the host's monotonic clock plus one process-wide skew. The
 * skew is 0 and stays 0 unless the host program calls xbox_TimeWarpEnable:
 * then a flip that would sit out the time to its vblank moves the clock to
 * that vblank instead (xbox_TimeWarpTo, from xbox_VblankWaitUntil), and the
 * title goes on at once. Time the title spends working passes as it does
 * anyway; only the waiting is skipped, on every clock at the same moment,
 * so to the title each frame still took its 16.7 or 33.3 ms.
 *
 * It is for a title that plays by itself with nobody watching (a shader
 * pre-build's scenes, xbox_autoplay.h). No setting or environment variable
 * turns it on.
 *
 * What it does not move: work the host does for the title on its own
 * threads (file reads, decoding), which takes the wall time it takes and so
 * looks slower to a title whose clock runs ahead. max_speed bounds that: a
 * vblank is never given sooner than 1/max_speed of its period after the
 * last one, so the guest clock runs at most max_speed times the host's
 * (0: no bound). */
void     xbox_TimeWarpEnable(unsigned max_speed);
int      xbox_TimeWarpOn(void);
/* What has been skipped so far, in ns (0 without a warp). */
uint64_t xbox_GuestSkewNs(void);
/* xbox_HostNowNs() + xbox_GuestSkewNs(). */
uint64_t xbox_GuestNowNs(void);
/* Move the guest clock to guest_ns if it is not there yet, first sleeping
 * out what max_speed asks for, and wake the threads asleep in xbox_GuestSleepUntilNs. Does
 * nothing without a warp. */
void     xbox_TimeWarpTo(uint64_t guest_ns);
/* Sleep until the guest clock reads guest_ns, however it gets there. For a
 * thread that keeps a schedule on the guest clock (the kernel's timer
 * thread, the APU's frame thread). Without a warp it is one xbox_HostSleepNs
 * of the difference, which may return early. */
void     xbox_GuestSleepUntilNs(uint64_t guest_ns);
/* Sleep until `ns` have passed on the guest clock: a title's own delay. */
void     xbox_GuestSleepNs(uint64_t ns);
/* Since the warp was enabled: guest time skipped and the times it was, for
 * a log line. */
void     xbox_TimeWarpStats(uint64_t *skipped_ns, uint64_t *jumps);

/* ── Lockstep: the guest's clock kept by the vblanks a run releases ──
 *
 * RECOMP_DEBUG=lockstep=1|2, a test mode for the determinism gate
 * (docs/pipeline/lockstep.md). The game's core must reach the same state
 * tick for tick whatever the renderer costs, so the guest's time is made a
 * function of the frames shown, not of the host's clock:
 *
 *   - it is a time warp (xbox_TimeWarpOn is 1), so a flip held for its
 *     vblank moves the clock to that vblank at once: a fast renderer does
 *     not wait;
 *   - and the clock does not pass the next vblank's edge until a held flip
 *     asks for it (xbox_TimeWarpTo, from xbox_VblankWaitUntil): a slow
 *     renderer does not let the title's time run on without it. Each such
 *     release is one tick; it comes with one vblank.
 *
 * Between releases, lockstep=1 holds the clock still (every read in a tick
 * gives the same value: the most deterministic, for a title that sleeps or
 * waits on the vblank between frames); lockstep=2 lets it run at the host's
 * rate up to 1 ns before the next edge (for a title that spins on the clock
 * inside a frame; reads within a tick then vary). Either way, when no
 * release comes for lockstep_hold ms (default 500: a load that flips
 * nothing, a title that waits for a vblank without a flip), the clock runs
 * at the host's rate until the next release, and that tick is flagged in
 * the trace as not lockstepped.
 *
 * The guest's clock starts a day ahead of the host's (so a clock that falls
 * behind is still the host's plus a skew that is not negative), and implies
 * detseed (kernel_hal.c): every clock the title reads is then the same
 * function of the ticks in every run. Off unless set; while off each guest
 * clock read costs one more load and branch. */
/* 0 off, 1 held between ticks, 2 clamped to the next edge. */
int      xbox_LockstepMode(void);
/* Host ns at which the lockstep clock started (its guest time is that plus
 * the day ahead); detseed's origin under lockstep. */
uint64_t xbox_LockstepOriginNs(void);
/* Ticks released so far. */
uint64_t xbox_LockstepTicks(void);
/* The guest time of the last release, in ms since the start: constant
 * through a tick, for what is latched per tick (a pad script's steps).
 * 0 when lockstep is off. */
int      xbox_LockstepTickMs(uint64_t *ms);
/* The guest clock in ns since the start (the day ahead included): for a
 * clock whose own origin is not the start (rdtsc, the system time). 0 when
 * lockstep is off. */
int      xbox_LockstepElapsedNs(uint64_t *ns);
/* The next vblank edge on the guest clock (xbox_VblankNextDue): lockstep=2
 * runs up to it. */
void     xbox_LockstepNextEdge(uint64_t guest_ns);
/* Called at each release, before the clock moves, on the thread that
 * releases (the executor's flip hold), with the tick that ends and
 * LOCKSTEP_FLAG_FREE when the clock ran free during it. lockstep.c hashes
 * the declared state here. One hook; NULL removes it. */
#define LOCKSTEP_FLAG_UNSETTLED 1u  /* the state still changed when the settle wait ran out */
#define LOCKSTEP_FLAG_FREE      2u  /* the hold ran out in this tick: its clock was the host's */
#define LOCKSTEP_FLAG_POINT     4u  /* hashed at the title's own point (xbox_LockstepHashPoint) */
void     xbox_LockstepSetTickHook(void (*fn)(uint64_t tick, unsigned flags));

#ifdef __cplusplus
}
#endif

#endif /* XBOX_HOST_TIME_H */

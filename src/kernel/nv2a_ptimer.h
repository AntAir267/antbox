/*
 * nv2a_ptimer.h - the NV2A's PTIMER: its TIME counter and its alarm
 * interrupt, over the register aperture as plain memory.
 *
 * The XDK's D3D drives two things off the PTIMER alarm, not off the vblank:
 * D3DDevice_SetTimerCallback (a one-shot callback at a given CPU time) and,
 * in some display modes, its own vblank (CMiniport::SetVideoMode sets a
 * 16.68 or 20 ms period and the timer interrupt calls CMiniport::VBlank).
 * D3D reads TIME, adds the delay in nanoseconds, writes the low word to
 * ALARM_0 and sets PTIMER_INTR_EN_0; the alarm raises PTIMER_INTR_0, which
 * shows in PMC_INTR_0 bit 20, the NV2A's interrupt line goes up, and the
 * DPC's CMiniport::ServiceTimerInterrupt acks with PTIMER_INTR_0 = 1 and
 * calls the callback [verified: D3D 5849 library code; xemu ptimer.c for the
 * register behaviour]. Nothing here moved TIME or raised the alarm, so a title's
 * timer callback never ran at all.
 *
 * Pure apart from the register words it is given: tests/nv2a_ptimer drives
 * it against a plain buffer. kernel_bridge.c runs xbox_PtimerStep and
 * xbox_PtimerAck on the timer thread and raises the line; the ke-tick
 * thread (xbox_memory_layout.c) publishes TIME every millisecond.
 */
#ifndef XBOX_NV2A_PTIMER_H
#define XBOX_NV2A_PTIMER_H

#include <stdint.h>
#include "kernel.h"          /* LONG */

#ifdef __cplusplus
extern "C" {
#endif

/* Offsets in the NV2A register aperture (0xFD000000). */
#define NV2A_PMC_INTR_0_OFF     0x000100u
#define NV2A_PMC_INTR_PTIMER    (1u << 20)
#define NV2A_PTIMER_INTR_0      0x009100u
#define NV2A_PTIMER_INTR_ALARM  (1u << 0)
#define NV2A_PTIMER_INTR_EN_0   0x009140u
#define NV2A_PTIMER_TIME_0      0x009400u
#define NV2A_PTIMER_TIME_1      0x009410u
#define NV2A_PTIMER_ALARM_0     0x009420u
/* The register span the helpers touch, for a test's buffer. */
#define NV2A_PTIMER_SPAN        0x009424u

/* How far behind the clock an alarm may be written and still fire at once.
 * The hardware's comparator fires when TIME_0 reaches ALARM_0, so an alarm
 * written in the past waits for the next wrap, 4.3 s; D3D never writes one
 * there because it reads TIME exactly. Here TIME is a copy refreshed every
 * millisecond, up to a pass behind, so D3D's TIME + delay can land just
 * behind the real clock: that is fired now, not after a wrap. */
#define XBOX_PTIMER_PAST_NS     250000000u

/* What happened to one alarm, for RECOMP_TRACE=ptimer. */
enum {
    XBOX_PTIMER_EV_ARM,      /* a new ALARM_0 seen */
    XBOX_PTIMER_EV_RAISE,    /* it came due: the line goes up */
    XBOX_PTIMER_EV_SERVICE,  /* its ack seen: the DPC ran, and D3D's callback with it */
    XBOX_PTIMER_EV_END       /* nothing armed after it: the chain is over */
};

/* Why a chain of callbacks ended (xbox_PtimerEnded). */
enum {
    XBOX_PTIMER_END_NONE,    /* it has not, or not known yet */
    XBOX_PTIMER_END_TITLE,   /* its next time was still ahead: the title's choice */
    XBOX_PTIMER_END_SEEN,    /* refused, mostly: the alarm was seen late */
    XBOX_PTIMER_END_RAISED,  /* refused, mostly: the timer thread was late */
    XBOX_PTIMER_END_SERVICED /* refused, mostly: the DPC ran late, or was long */
};

/* How long after a service with no new alarm the chain counts as ended. */
#define XBOX_PTIMER_END_NS      50000000u

struct XboxPtimer;
typedef void (*XboxPtimerEvent)(int ev, uint64_t now_ns, const struct XboxPtimer *t);

typedef struct XboxPtimer {
    int armed;               /* an alarm is being watched */
    uint32_t alarm;          /* ALARM_0 as last seen (bits 31:5) */
    uint64_t due_ns;         /* when it fires, on the caller's clock */
    int owned;               /* PMC_INTR_0 bit 20 is this model's (fired once) */
    uint64_t fired, acks;
    /* The alarm's course, in the caller's clock. want_ns is the time it was
     * written for (before now_ns when it was seen late), good to TIME's
     * refresh. */
    uint64_t want_ns, seen_ns, raised_ns, serviced_ns;
    uint64_t period_ns;      /* from the serviced alarm's time to the next one's */
    uint64_t last_want_ns;   /* the last serviced alarm's want_ns */
    unsigned chain;          /* alarms in a row that followed a service */
    int fresh;               /* the alarm has not fired; after that ALARM_0 only wraps */
    int unserviced;          /* raised, its ack not seen */
    int waiting;             /* serviced, the next alarm not seen yet */
    XboxPtimerEvent on_event;   /* or NULL */
    volatile LONG state;     /* for xbox_PtimerNews: see publish_state */
} XboxPtimer;

/* TIME_0 / TIME_1 for now_ns: nanoseconds, bits 4:0 zero, 61 bits. Low word
 * first: D3D reads TIME_1, TIME_0, TIME_1 and keeps the second TIME_1. */
void xbox_PtimerPublish(volatile uint8_t *regs, uint64_t now_ns);

/* One look at the alarm at now_ns. Returns 1 when it fired: PMC_INTR_0's
 * PTIMER bit is set and the caller raises the NV2A line. *next_due_ns is
 * when to look again (0: no alarm armed). Disabled, nothing is watched; a
 * new ALARM_0 value, or the enable coming on, re-arms. After a fire the
 * next is the comparator's next match, 2^32 ns on, as on the hardware. */
int xbox_PtimerStep(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns,
                    uint64_t *next_due_ns);

/* The same look without firing anything: takes in an alarm written since the
 * last one and returns when to look next (0: none armed). For after the DPCs
 * have run: D3D's callback writes its next alarm from inside one, and the
 * time xbox_PtimerStep gave before them is the old alarm's. */
uint64_t xbox_PtimerPeek(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns);

/* Whether the guest has written something the timer thread has not taken in: a
 * new alarm, or an ack. For another thread (ke-tick), against t as the timer
 * thread last published it. */
int xbox_PtimerNews(XboxPtimer *t, const volatile uint8_t *regs);

/* Whether a chain of callbacks (each arming the next, once at least) has just
 * ended, and why; one answer per chain. D3D's SetTimerCallback refuses a time
 * already past, silently as far as the hardware can tell: what shows here is
 * an alarm serviced and no new one written. When the service was over a period
 * or more after the alarm's time (less up to 1 ms, TIME's age), the next time
 * was past and the call was refused [inferred]; else the title stopped by
 * itself. An alarm already in the registers (xbox_PtimerNews) is never a
 * refusal. A first call refused, with no chain before it, cannot be seen from
 * here, nor one after which the title armed another alarm before this look. */
int xbox_PtimerEnded(XboxPtimer *t, const volatile uint8_t *regs, uint64_t now_ns);

/* The DPC's ack: PTIMER_INTR_0 is write-1-to-clear, and against plain
 * memory the write sets the bit, which this model never sets itself. When
 * it is there, it and PMC_INTR_0's PTIMER bit are taken down. Returns 1 for
 * an ack. Run after the DPCs, on the thread that raises the alarm, so a
 * later alarm cannot be acked by an earlier write. */
int xbox_PtimerAck(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns);

/* The runtime's instance (kernel_bridge.c): whether PMC_INTR_0's PTIMER bit
 * belongs to the alarm model, so the nv2a-ack pass leaves it latched until
 * the DPC's ack, and the ke-tick thread's TIME publish. */
int xbox_PtimerOwned(void);
int xbox_PtimerOn(void);
/* Stores TIME for the present moment (ke-tick, and before a DPC). */
void xbox_PtimerPublishNow(void);
/* ke-tick, every millisecond: wakes the timer thread for xbox_PtimerNews. */
void xbox_PtimerWatch(void);

#ifdef __cplusplus
}
#endif

#endif /* XBOX_NV2A_PTIMER_H */

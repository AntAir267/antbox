/*
 * nv2a_ptimer.c - see nv2a_ptimer.h.
 *
 * The register model follows xemu's hw/xbox/nv2a/ptimer.c in behaviour (read
 * only, GPL: nothing copied): TIME_0 holds bits 31:5 of the count, TIME_1
 * bits 60:32; the alarm compares ALARM_0's bits 31:5 with TIME_0's, raises
 * PTIMER_INTR_0 when they meet and then waits for the next match; the bit is
 * write-1-to-clear and PMC_INTR_0 bit 20 shows it while it is enabled.
 */
#include "kernel.h"
#include "nv2a_ptimer.h"

#define PTIMER_LOW_MASK 0xFFFFFFE0u
#define REG32(regs, off) (*(volatile uint32_t *)((regs) + (off)))

void xbox_PtimerPublish(volatile uint8_t *regs, uint64_t now_ns)
{
    REG32(regs, NV2A_PTIMER_TIME_0) = (uint32_t)now_ns & PTIMER_LOW_MASK;
    REG32(regs, NV2A_PTIMER_TIME_1) = (uint32_t)(now_ns >> 32) & 0x1FFFFFFFu;
}

static void event(const XboxPtimer *t, int ev, uint64_t now_ns)
{
    if (t->on_event)
        t->on_event(ev, now_ns, t);
}

/* What xbox_PtimerNews compares with, for the other thread: the alarm (bits
 * 31:5), bit 0 armed, bit 1 owned. */
static void publish_state(XboxPtimer *t)
{
    InterlockedExchange(&t->state, (LONG)((t->armed ? t->alarm | 1u : 0u)
                                          | (t->owned ? 2u : 0u)));
}

/* Takes in the alarm registers: 0 when no alarm is enabled. */
static int take_in(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns)
{
    uint32_t alarm, ahead;

    if (!(REG32(regs, NV2A_PTIMER_INTR_EN_0) & NV2A_PTIMER_INTR_ALARM)) {
        t->armed = 0;
        publish_state(t);
        return 0;
    }
    alarm = REG32(regs, NV2A_PTIMER_ALARM_0) & PTIMER_LOW_MASK;
    if (t->armed && alarm == t->alarm)
        return 1;
    /* The callback writes its alarm after D3D's ack, so an ack that belongs
     * with this alarm is there by now. With none, the title replaced an alarm
     * whose DPC has not run: not a step of a chain. */
    if (t->unserviced && !xbox_PtimerAck(t, regs, now_ns)) {
        t->unserviced = 0;
        t->chain = 0;
    }
    ahead = alarm - ((uint32_t)now_ns & PTIMER_LOW_MASK);
    t->alarm = alarm;
    t->armed = 1;
    /* Just behind the clock: TIME was a stale copy, or this look is late
     * (nv2a_ptimer.h). */
    if (0u - ahead < XBOX_PTIMER_PAST_NS && ahead && 0u - ahead <= now_ns) {
        t->want_ns = now_ns - (0u - ahead);
        t->due_ns = now_ns;
    } else {
        t->want_ns = t->due_ns = now_ns + ahead;
    }
    t->seen_ns = now_ns;
    if (t->waiting) {
        t->waiting = 0;
        t->chain++;
        t->period_ns = t->want_ns > t->last_want_ns ? t->want_ns - t->last_want_ns : 0;
    } else {
        t->chain = 0;                /* re-armed before it fired, or a first one */
    }
    t->fresh = 1;
    publish_state(t);
    event(t, XBOX_PTIMER_EV_ARM, now_ns);
    return 1;
}

int xbox_PtimerStep(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns,
                    uint64_t *next_due_ns)
{
    int fire;

    *next_due_ns = 0;
    if (!take_in(t, regs, now_ns))
        return 0;
    fire = now_ns >= t->due_ns;
    if (fire) {
        /* An ack already there (D3D clears the status when it sets up, or
         * the DPC of the alarm before) is not this one's: left there, it
         * would take the bit down again before the DPC saw it. */
        if (!t->owned || !xbox_PtimerAck(t, regs, now_ns))
            InterlockedAnd((volatile LONG *)&REG32(regs, NV2A_PTIMER_INTR_0),
                           (LONG)~NV2A_PTIMER_INTR_ALARM);
        InterlockedOr((volatile LONG *)&REG32(regs, NV2A_PMC_INTR_0_OFF),
                      (LONG)NV2A_PMC_INTR_PTIMER);
        t->owned = 1;
        publish_state(t);
        t->fired++;
        t->due_ns += 1ull << 32;     /* the comparator's next match */
        if (t->fresh) {
            t->fresh = 0;
            t->raised_ns = now_ns;
            t->unserviced = 1;
            event(t, XBOX_PTIMER_EV_RAISE, now_ns);
        }
    }
    *next_due_ns = t->due_ns;
    return fire;
}

uint64_t xbox_PtimerPeek(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns)
{
    return take_in(t, regs, now_ns) ? t->due_ns : 0;
}

int xbox_PtimerNews(XboxPtimer *t, const volatile uint8_t *regs)
{
    uint32_t s = (uint32_t)InterlockedCompareExchange(&t->state, 0, 0);

    if ((s & 2u) && (REG32(regs, NV2A_PTIMER_INTR_0) & NV2A_PTIMER_INTR_ALARM))
        return 1;
    return (REG32(regs, NV2A_PTIMER_INTR_EN_0) & NV2A_PTIMER_INTR_ALARM)
        && (!(s & 1u) || (REG32(regs, NV2A_PTIMER_ALARM_0) & PTIMER_LOW_MASK)
                          != (s & PTIMER_LOW_MASK));
}

int xbox_PtimerEnded(XboxPtimer *t, const volatile uint8_t *regs, uint64_t now_ns)
{
    uint64_t seen, raised, serviced, slack;

    /* now_ns can be a little before an ack just taken in. */
    if (!t->waiting || now_ns < t->serviced_ns + XBOX_PTIMER_END_NS)
        return XBOX_PTIMER_END_NONE;
    /* The next alarm is there, only not taken in yet: nothing was refused. */
    if (xbox_PtimerNews(t, regs))
        return XBOX_PTIMER_END_NONE;
    t->waiting = 0;
    if (!t->chain || !t->period_ns)
        return XBOX_PTIMER_END_NONE;
    event(t, XBOX_PTIMER_EV_END, now_ns);
    t->chain = 0;
    /* Both times came through TIME, up to 1 ms behind when it was read. */
    slack = t->period_ns / 2 < 1000000u ? t->period_ns / 2 : 1000000u;
    if (t->serviced_ns + slack < t->last_want_ns + t->period_ns)
        return XBOX_PTIMER_END_TITLE;
    /* The part of the lateness that was the largest. */
    seen = t->seen_ns > t->want_ns ? t->seen_ns - t->want_ns : 0;
    raised = t->raised_ns - (t->seen_ns > t->want_ns ? t->seen_ns : t->want_ns);
    serviced = t->serviced_ns - t->raised_ns;
    if (serviced >= seen && serviced >= raised)
        return XBOX_PTIMER_END_SERVICED;
    return raised >= seen ? XBOX_PTIMER_END_RAISED : XBOX_PTIMER_END_SEEN;
}

int xbox_PtimerAck(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns)
{
    if (!(REG32(regs, NV2A_PTIMER_INTR_0) & NV2A_PTIMER_INTR_ALARM))
        return 0;
    InterlockedAnd((volatile LONG *)&REG32(regs, NV2A_PTIMER_INTR_0),
                   (LONG)~NV2A_PTIMER_INTR_ALARM);
    InterlockedAnd((volatile LONG *)&REG32(regs, NV2A_PMC_INTR_0_OFF),
                   (LONG)~NV2A_PMC_INTR_PTIMER);
    t->acks++;
    if (t->unserviced) {
        t->unserviced = 0;
        t->serviced_ns = now_ns;
        /* want_ns is the raised alarm's only while no newer one was taken in. */
        t->waiting = !t->fresh;
        if (t->waiting)
            t->last_want_ns = t->want_ns;
        event(t, XBOX_PTIMER_EV_SERVICE, now_ns);
    }
    return 1;
}

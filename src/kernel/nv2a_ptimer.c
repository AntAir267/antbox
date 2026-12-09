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

int xbox_PtimerStep(XboxPtimer *t, volatile uint8_t *regs, uint64_t now_ns,
                    uint64_t *next_due_ns)
{
    uint32_t alarm, ahead;

    *next_due_ns = 0;
    if (!(REG32(regs, NV2A_PTIMER_INTR_EN_0) & NV2A_PTIMER_INTR_ALARM)) {
        t->armed = 0;
        return 0;
    }
    alarm = REG32(regs, NV2A_PTIMER_ALARM_0) & PTIMER_LOW_MASK;
    if (!t->armed || alarm != t->alarm) {
        ahead = alarm - ((uint32_t)now_ns & PTIMER_LOW_MASK);
        t->alarm = alarm;
        t->armed = 1;
        /* Just behind the clock: TIME was a stale copy (nv2a_ptimer.h). */
        t->due_ns = ahead > 0u - XBOX_PTIMER_PAST_NS ? now_ns : now_ns + ahead;
    }
    if (now_ns >= t->due_ns) {
        InterlockedOr((volatile LONG *)&REG32(regs, NV2A_PMC_INTR_0_OFF),
                      (LONG)NV2A_PMC_INTR_PTIMER);
        t->owned = 1;
        t->fired++;
        t->due_ns += 1ull << 32;     /* the comparator's next match */
        *next_due_ns = t->due_ns;
        return 1;
    }
    *next_due_ns = t->due_ns;
    return 0;
}

int xbox_PtimerAck(XboxPtimer *t, volatile uint8_t *regs)
{
    if (!(REG32(regs, NV2A_PTIMER_INTR_0) & NV2A_PTIMER_INTR_ALARM))
        return 0;
    InterlockedAnd((volatile LONG *)&REG32(regs, NV2A_PTIMER_INTR_0),
                   (LONG)~NV2A_PTIMER_INTR_ALARM);
    InterlockedAnd((volatile LONG *)&REG32(regs, NV2A_PMC_INTR_0_OFF),
                   (LONG)~NV2A_PMC_INTR_PTIMER);
    t->acks++;
    return 1;
}

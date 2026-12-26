/*
 * The NV2A PTIMER alarm, as D3D's timer callback uses it (nv2a_ptimer.h).
 *
 * D3DDevice_SetTimerCallback reads PTIMER TIME, adds the delay, writes the
 * low word to ALARM_0 and enables the alarm; the alarm latches PMC_INTR_0
 * bit 20, the DPC's CMiniport::ServiceTimerInterrupt acks it with
 * PTIMER_INTR_0 = 1 and calls the callback, and a title whose tick is that
 * callback schedules the next one from inside it. Before this model nothing
 * ever raised the alarm: the first check below (an alarm comes due and
 * fires) is the one the runtime failed.
 *
 * Driven against a plain buffer standing in for the register aperture, on a
 * simulated clock: one fire per alarm, a fire latched until the ack (two
 * alarms before a late DPC merge into one bit, as on hardware), the ack
 * taking both words down, an alarm placed from a stale TIME copy firing at
 * once rather than after the comparator's 4.3 s wrap, an alarm seconds
 * ahead waiting, the wrap of TIME_0, and a 60 Hz callback chain run for ten
 * seconds with a millisecond-stepped timer thread and late DPCs: no tick
 * lost and no reschedule refused.
 */
#include "kernel.h"
#include "nv2a_ptimer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static uint8_t regs_buf[NV2A_PTIMER_SPAN + 64];
static volatile uint8_t *const regs = regs_buf;
static int failures;

#define R(off) (*(volatile uint32_t *)(regs + (off)))

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

/* D3D's CMiniport::GetTimerTime: TIME_1, TIME_0, TIME_1 (keeps the second). */
static uint64_t d3d_time(void)
{
    uint32_t lo, hi;
    (void)R(NV2A_PTIMER_TIME_1);
    lo = R(NV2A_PTIMER_TIME_0);
    hi = R(NV2A_PTIMER_TIME_1);
    return ((uint64_t)hi << 32) | lo;
}

/* D3D's CMiniport::SetTimerAlarm for a callback: TIME + delay to ALARM_0,
 * then the enable. */
static void d3d_set_alarm(uint64_t delay_ns)
{
    R(NV2A_PTIMER_ALARM_0) = (uint32_t)(d3d_time() + delay_ns);
    R(NV2A_PTIMER_INTR_EN_0) = 1;
}

/* The DPC's ack: write-1-to-clear, which sets the bit in plain memory. */
static void d3d_ack(void)
{
    R(NV2A_PTIMER_INTR_0) = 1;
}

static int pmc_ptimer(void)
{
    return (R(NV2A_PMC_INTR_0_OFF) & NV2A_PMC_INTR_PTIMER) != 0;
}

static void reset(XboxPtimer *t)
{
    memset(regs_buf, 0, sizeof regs_buf);
    memset(t, 0, sizeof *t);
}

int main(void)
{
    const uint64_t ms = 1000000u, base = 5000000000ull;
    XboxPtimer t;
    uint64_t next;
    int r;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("nv2a_ptimer: running\n");

    {
        reset(&t);
        xbox_PtimerPublish(regs, base);
        R(NV2A_PTIMER_ALARM_0) = (uint32_t)(base + ms);
        r = xbox_PtimerStep(&t, regs, base + 2 * ms, &next);
        check(!r && !pmc_ptimer() && !next, "disabled: the alarm is not watched");
    }
    {
        reset(&t);
        xbox_PtimerPublish(regs, base);
        check(d3d_time() == (base & ~31ull), "TIME reads the published clock (bits 4:0 zero)");
        d3d_set_alarm(16 * ms);
        r = xbox_PtimerStep(&t, regs, base + 10 * ms, &next);
        check(!r && !pmc_ptimer(), "not yet due: nothing raised");
        check(next >= base + 16 * ms - 32 && next <= base + 16 * ms,
              "next look is the alarm's time");
        r = xbox_PtimerStep(&t, regs, base + 16 * ms, &next);
        check(r == 1 && pmc_ptimer(), "due: fires, PMC_INTR_0 bit 20 latched");
        r = xbox_PtimerStep(&t, regs, base + 30 * ms, &next);
        check(r == 0 && t.fired == 1, "one interrupt per alarm, not one per look");
        check(next > base + 4000 * ms, "next match is the comparator's wrap");
        check(pmc_ptimer(), "latched until the DPC acks");
        check(xbox_PtimerAck(&t, regs, base + 30 * ms) == 0 && pmc_ptimer(),
              "no ack written: the bit stays");
        d3d_ack();
        check(xbox_PtimerAck(&t, regs, base + 30 * ms) == 1 && !pmc_ptimer()
              && !(R(NV2A_PTIMER_INTR_0) & 1), "the DPC's ack takes both words down");
    }
    {
        /* Two alarms before a late DPC: one latched bit, as on hardware
         * (xemu: pending_interrupts |= ALARM); the DPC services it once and
         * D3D's ServiceTimerInterrupt walks its overdue slots itself. */
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_set_alarm(1 * ms);
        r = xbox_PtimerStep(&t, regs, base + 1 * ms, &next);
        xbox_PtimerPublish(regs, base + 2 * ms);
        d3d_set_alarm(1 * ms);
        r += xbox_PtimerStep(&t, regs, base + 3 * ms, &next);
        check(r == 2 && pmc_ptimer(), "two alarms, DPC late: both fire into one latched bit");
        d3d_ack();
        check(xbox_PtimerAck(&t, regs, base + 3 * ms) == 1 && !pmc_ptimer(), "one ack clears it");
    }
    {
        /* D3D placed the alarm from a TIME copy 3 ms old with a 1 ms delay:
         * 2 ms behind the real clock. The hardware comparator would wait for
         * the wrap; the copy's staleness is ours, so it fires now. */
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_set_alarm(1 * ms);
        r = xbox_PtimerStep(&t, regs, base + 3 * ms, &next);
        check(r == 1, "alarm just behind a stale TIME copy fires at once");
    }
    {
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_set_alarm(3000 * ms);
        r = xbox_PtimerStep(&t, regs, base + 1 * ms, &next);
        check(!r && next >= base + 2999 * ms, "alarm 3 s ahead waits for its time");
        r = xbox_PtimerStep(&t, regs, base + 3000 * ms, &next);
        check(r == 1, "and fires then");
    }
    {
        /* 4.2 s ahead with the clock at 10 ms: not 85 ms behind it. */
        reset(&t);
        xbox_PtimerPublish(regs, 10 * ms);
        d3d_set_alarm(4200 * ms);
        r = xbox_PtimerStep(&t, regs, 10 * ms, &next);
        check(!r && next > 4200 * ms && t.want_ns == next, "a long alarm right after start waits");
    }
    {
        /* Across TIME_0's wrap (every 2^32 ns). */
        const uint64_t w = (1ull << 32) * 3 - 4 * ms;
        reset(&t);
        xbox_PtimerPublish(regs, w);
        d3d_set_alarm(8 * ms);
        r = xbox_PtimerStep(&t, regs, w + 7 * ms, &next);
        check(!r, "alarm past TIME_0's wrap: not early");
        r = xbox_PtimerStep(&t, regs, w + 8 * ms, &next);
        check(r == 1, "alarm past TIME_0's wrap: on time");
    }
    {
        /* A re-written alarm (D3D's other slot came due first) re-arms. */
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_set_alarm(10 * ms);
        r = xbox_PtimerStep(&t, regs, base + 1 * ms, &next);
        d3d_set_alarm(2 * ms);
        r += xbox_PtimerStep(&t, regs, base + 2 * ms, &next);
        check(r == 1, "a new ALARM_0 value replaces the old one");
        R(NV2A_PTIMER_INTR_EN_0) = 0;
        r = xbox_PtimerStep(&t, regs, base + 20 * ms, &next);
        check(!r && !next, "disabled again: nothing watched");
    }
    {
        /* A title's 60 Hz tick from a self-rescheduling timer callback, as
         * D3DDevice_SetTimerCallback runs it: the callback asks for
         * previous target + one period (absolute), and the call is refused
         * when that is already past -- the chain then ends and the game
         * loop with it. The timer thread looks every millisecond; TIME is
         * republished every millisecond; every seventh DPC runs 9 ms late
         * behind the one-CPU gate. */
        const uint64_t period = 16666667u;
        uint64_t now = base, target = base + period, dpc_at = 0;
        int ticks = 0, refused = 0, pending = 0, n = 0;

        reset(&t);
        xbox_PtimerPublish(regs, now);
        d3d_set_alarm(target - now);
        for (; now < base + 10000 * ms; now += ms) {
            xbox_PtimerPublish(regs, now);
            xbox_PtimerAck(&t, regs, now);
            if (xbox_PtimerStep(&t, regs, now, &next) && !pending) {
                pending = 1;
                dpc_at = now + (++n % 7 == 0 ? 9 * ms : 0);
            }
            if (pending && now >= dpc_at && pmc_ptimer()) {
                pending = 0;
                d3d_ack();                  /* ServiceTimerInterrupt */
                ticks++;                    /* the callback */
                target += period;
                if (target <= now)
                    refused++;              /* D3DERR: the chain is over */
                else
                    d3d_set_alarm(target - now);
                xbox_PtimerAck(&t, regs, now);   /* after the drain */
            }
        }
        printf("    %d ticks in 10 s, %d refused\n", ticks, refused);
        check(ticks >= 598 && ticks <= 600, "60 Hz callback chain: a tick every period");
        check(refused == 0, "60 Hz callback chain: never refused, never stops");
    }

    {
        /* The alarm a callback writes is known as soon as the DPCs are done,
         * and to another thread before the timer thread looks. */
        reset(&t);
        xbox_PtimerPublish(regs, base);
        check(!xbox_PtimerNews(&t, regs), "no alarm: no news");
        d3d_set_alarm(3 * ms);
        check(xbox_PtimerNews(&t, regs), "a first alarm is news");
        xbox_PtimerStep(&t, regs, base + 1 * ms, &next);
        check(!xbox_PtimerNews(&t, regs), "taken in: no longer");
        xbox_PtimerStep(&t, regs, base + 3 * ms, &next);
        d3d_ack();
        check(xbox_PtimerNews(&t, regs), "an ack is news");
        xbox_PtimerPublish(regs, base + 3 * ms);
        d3d_set_alarm(3 * ms);
        xbox_PtimerAck(&t, regs, base + 3 * ms);
        check(next > base + 4000 * ms, "the time given before the DPC is the old alarm's");
        next = xbox_PtimerPeek(&t, regs, base + 3 * ms);
        check(next <= base + 6 * ms && next >= base + 6 * ms - 32, "a peek after it gives the new one's");
        check(t.fired == 1, "a peek raises nothing");
    }
    {
        /* Why a chain ended: each part of the lateness in turn, then none.
         * late[]: ms the alarm is seen, raised and serviced after it could be. */
        static const struct { int seen, raised, serviced, why; const char *what; } c[] = {
            { 9, 0, 0, XBOX_PTIMER_END_SEEN, "refused: the alarm was seen late" },
            { 0, 9, 1, XBOX_PTIMER_END_RAISED, "refused: the timer thread was late" },
            { 0, 1, 9, XBOX_PTIMER_END_SERVICED, "refused: serviced late" },
            { 0, 0, 1, XBOX_PTIMER_END_TITLE, "on time and no new alarm: the title's choice" },
        };
        unsigned i, k;
        for (i = 0; i < sizeof c / sizeof *c; i++) {
            uint64_t now = base;
            int why;
            reset(&t);
            for (k = 0; k < 4; k++) {
                const int last = k == 3;
                xbox_PtimerPublish(regs, now);
                d3d_set_alarm(5 * ms);
                if (!last || !c[i].seen)
                    xbox_PtimerStep(&t, regs, now, &next);
                now += 5 * ms;
                if (last) now += (uint64_t)(c[i].seen + c[i].raised) * ms;
                xbox_PtimerStep(&t, regs, now, &next);
                if (last) now += (uint64_t)c[i].serviced * ms;
                d3d_ack();
                xbox_PtimerAck(&t, regs, now);
            }
            why = xbox_PtimerEnded(&t, regs, now - 1000);   /* a clock read before the ack */
            if (!why)
                why = xbox_PtimerEnded(&t, regs, now + 10 * ms);
            check(why == XBOX_PTIMER_END_NONE, "not judged at once");
            why = xbox_PtimerEnded(&t, regs, now + 60 * ms);
            check(why == c[i].why, c[i].what);
            check(!xbox_PtimerEnded(&t, regs, now + 200 * ms), "said once");
        }
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_set_alarm(5 * ms);
        xbox_PtimerStep(&t, regs, base + 20 * ms, &next);
        d3d_ack();
        xbox_PtimerAck(&t, regs, base + 20 * ms);
        check(!xbox_PtimerEnded(&t, regs, base + 200 * ms), "a one-shot, however late, is no chain");
    }
    {
        /* D3D clears the status bit when it sets up, before any alarm. */
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_ack();
        d3d_set_alarm(3 * ms);
        check(xbox_PtimerNews(&t, regs), "a first alarm after a stray ack is news");
        r = xbox_PtimerStep(&t, regs, base + 3 * ms, &next);
        check(r == 1 && !xbox_PtimerAck(&t, regs, base + 3 * ms) && pmc_ptimer(),
              "and the stray ack does not take its interrupt down");
        /* The same with an alarm behind it: the ack lands after the timer
         * thread's own look for one, with the next alarm already due. */
        d3d_ack();
        xbox_PtimerAck(&t, regs, base + 4 * ms);
        d3d_ack();
        xbox_PtimerPublish(regs, base + 4 * ms);
        d3d_set_alarm(0);
        r = xbox_PtimerStep(&t, regs, base + 5 * ms, &next);
        check(r == 1 && !xbox_PtimerAck(&t, regs, base + 5 * ms) && pmc_ptimer(),
              "nor one written between two alarms");
    }
    {
        /* The second callback refused: one step is a chain. */
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_set_alarm(3 * ms);
        xbox_PtimerStep(&t, regs, base, &next);
        xbox_PtimerStep(&t, regs, base + 3 * ms, &next);
        xbox_PtimerPublish(regs, base + 3 * ms);
        d3d_ack();
        d3d_set_alarm(3 * ms);
        xbox_PtimerStep(&t, regs, base + 3 * ms, &next);
        xbox_PtimerStep(&t, regs, base + 6 * ms, &next);
        d3d_ack();
        xbox_PtimerAck(&t, regs, base + 10 * ms);
        check(xbox_PtimerEnded(&t, regs, base + 70 * ms) == XBOX_PTIMER_END_SERVICED,
              "refused at the second callback: seen");
    }
    {
        /* TIME up to 1 ms old when an alarm is placed: 3, 5.2, 9 ms for 3, 6, 9,
         * and the last callback at 12.4 refuses 12. */
        static const uint64_t us[] = { 3000, 5200, 9000 };
        uint64_t now = base;
        unsigned k;
        reset(&t);
        for (k = 0; k < 3; k++) {
            xbox_PtimerPublish(regs, now);
            d3d_set_alarm(base + us[k] * 1000 - now);
            xbox_PtimerStep(&t, regs, now, &next);
            now = base + us[k] * 1000;
            xbox_PtimerStep(&t, regs, now, &next);
            d3d_ack();
            if (k == 2) now = base + 12400 * 1000;
            xbox_PtimerAck(&t, regs, now);
        }
        check(xbox_PtimerEnded(&t, regs, now + 60 * ms) == XBOX_PTIMER_END_SERVICED,
              "TIME's age does not hide a refusal");
        /* A 2 ms chain, alarms at 1.04 and 4 ms, refused at 6.01. */
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_set_alarm(1040 * 1000);
        xbox_PtimerStep(&t, regs, base, &next);
        xbox_PtimerStep(&t, regs, base + 1040 * 1000, &next);
        d3d_ack();
        d3d_set_alarm(4 * ms);
        xbox_PtimerStep(&t, regs, base + 1100 * 1000, &next);
        xbox_PtimerStep(&t, regs, base + 4 * ms, &next);
        d3d_ack();
        xbox_PtimerAck(&t, regs, base + 6010 * 1000);
        check(xbox_PtimerEnded(&t, regs, base + 70 * ms) == XBOX_PTIMER_END_SERVICED,
              "nor in a 2 ms chain");
    }
    {
        /* Alarms at 100 and 104 ms, serviced at 107.5; another thread arms
         * 108 and the timer thread only looks at 165: not refused. */
        reset(&t);
        xbox_PtimerPublish(regs, base);
        d3d_set_alarm(100 * ms);
        xbox_PtimerStep(&t, regs, base, &next);
        xbox_PtimerStep(&t, regs, base + 100 * ms, &next);
        xbox_PtimerPublish(regs, base + 100 * ms);
        d3d_ack();
        d3d_set_alarm(4 * ms);
        xbox_PtimerStep(&t, regs, base + 100 * ms, &next);
        xbox_PtimerStep(&t, regs, base + 104 * ms, &next);
        d3d_ack();
        xbox_PtimerAck(&t, regs, base + 107500 * 1000);
        d3d_set_alarm(8 * ms);
        check(!xbox_PtimerEnded(&t, regs, base + 165 * ms), "an alarm already written is no refusal");
        r = xbox_PtimerStep(&t, regs, base + 165 * ms, &next);
        check(r == 1 && t.chain == 2, "and it carries the chain on");
    }
    {
        /* An alarm that replaces one whose DPC has not run starts afresh. */
        uint64_t now = base;
        unsigned k;
        reset(&t);
        for (k = 0; k < 3; k++) {
            xbox_PtimerPublish(regs, now);
            d3d_set_alarm(5 * ms);
            xbox_PtimerStep(&t, regs, now, &next);
            now += 5 * ms;
            xbox_PtimerStep(&t, regs, now, &next);
            if (k < 2) { d3d_ack(); xbox_PtimerAck(&t, regs, now); }
        }
        xbox_PtimerPublish(regs, now);
        d3d_set_alarm(85 * ms);
        xbox_PtimerStep(&t, regs, now + 1 * ms, &next);
        d3d_ack();
        xbox_PtimerAck(&t, regs, now + 2 * ms);
        xbox_PtimerStep(&t, regs, now + 85 * ms, &next);
        d3d_ack();
        xbox_PtimerAck(&t, regs, now + 91 * ms);
        check(!xbox_PtimerEnded(&t, regs, now + 200 * ms), "a replaced alarm does not take over the old chain");
    }

    printf("nv2a_ptimer: %s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}

/*
 * The guest CPU's scheduler, fed event lists (kernel_sched.c).
 *
 * No threads and no clock: each case builds a scheduler, reports events and
 * checks who owns the CPU and what the next safe point decides.
 * From rtaranu/xboxrecomp 49f88d03 (MIT; NOTICE).
 */
#include "kernel_sched.h"

#include <stdio.h>

static int failures;

static void check(int ok, const char *what)
{
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok)
        failures++;
}

/* The safe point, when it should decide nothing. */
static int quiet(XSched *s)
{
    int arg = -2;

    return !xsched_attention(s) && xsched_next(s, &arg) == XSCHED_ACT_NONE;
}

/* The safe point, when it should hand the CPU to `to`. */
static int switches_to(XSched *s, int to)
{
    int arg = -2;

    return xsched_attention(s) && xsched_next(s, &arg) == XSCHED_ACT_SWITCH
        && arg == to && s->owner == to;
}

static void ticks(XSched *s, int n)
{
    while (n-- > 0)
        xsched_tick(s);
}

static void priority_order(void)
{
    XSched s;
    int low, mid, high;

    xsched_init(&s);
    low = xsched_thread_create(&s, -2, 0);
    check(s.owner == low, "the first thread owns an idle CPU");
    high = xsched_thread_create(&s, 2, 0);
    mid = xsched_thread_create(&s, 0, 0);
    check(s.owner == low, "a new thread does not run before a safe point");
    check(switches_to(&s, high), "the highest ready priority takes the CPU");
    check(s.th[low].state == XSCHED_READY, "the thread it replaced is ready");
    check(quiet(&s), "nothing more to decide");
    check(xsched_block(&s, high) && s.owner == mid,
          "the owner blocks: the next highest runs");
    check(xsched_block(&s, mid) && s.owner == low, "then the lowest");
    check(xsched_block(&s, low) && s.owner == XSCHED_NONE,
          "everyone waiting: the CPU is idle");
    xsched_wake(&s, mid);
    check(s.owner == mid, "a wake on an idle CPU owns it at once");
}

static void wakes(void)
{
    XSched s;
    int a, b, hi;

    xsched_init(&s);
    hi = xsched_thread_create(&s, 2, 0);
    a = xsched_thread_create(&s, 0, 0);
    b = xsched_thread_create(&s, 0, 0);
    xsched_block(&s, hi);
    check(s.owner == a, "two equals: the one ready first runs");
    xsched_block(&s, a);
    check(s.owner == b, "then the other");

    xsched_wake(&s, a);
    check(s.owner == b && quiet(&s), "a wake at the owner's priority waits");
    check(s.th[a].state == XSCHED_READY, "and is ready");
    check(s.th[a].quantum == XSCHED_QUANTUM - XSCHED_WAKE_CHARGE,
          "a wake costs ten quantum units");

    xsched_wake(&s, hi);
    check(s.owner == b, "a wake above the owner does not run inside the call");
    check(switches_to(&s, hi), "it takes the CPU at the next safe point");
    xsched_block(&s, hi);
    check(s.owner == b, "the preempted thread goes ahead of its equals");

    /* Six wakes empty a quantum of 60; it is refilled, the priority kept. */
    {
        int i, before = s.th[hi].priority;

        for (i = 0; i < 5; i++) {
            xsched_wake(&s, hi);
            switches_to(&s, hi);
            xsched_block(&s, hi);
        }
        check(s.th[hi].quantum == XSCHED_QUANTUM
              && s.th[hi].priority == before,
              "an emptied quantum is refilled, the priority unchanged");
    }
}

static void round_robin(void)
{
    XSched s;
    int a, b, low;

    xsched_init(&s);
    a = xsched_thread_create(&s, 0, 0);
    b = xsched_thread_create(&s, 0, 0);
    low = xsched_thread_create(&s, -1, 0);
    ticks(&s, 19);
    check(s.owner == a && quiet(&s), "19 ms: the quantum is not over");
    ticks(&s, 1);
    check(switches_to(&s, b), "20 ms: an equal ready thread gets its turn");
    ticks(&s, 20);
    check(switches_to(&s, a), "and gives it back 20 ms later");
    xsched_suspend(&s, b);
    ticks(&s, 60);
    check(s.owner == a && quiet(&s),
          "a quantum's end with only lower threads ready switches nobody");
    xsched_resume(&s, b);
    xsched_yield(&s, a);
    check(switches_to(&s, b), "a yield hands over to an equal");
    xsched_yield(&s, b);
    check(switches_to(&s, a), "and back");
    check(!xsched_block(&s, b), "only the owner can block");
    xsched_suspend(&s, b);
    xsched_yield(&s, a);
    check(quiet(&s) && s.owner == a,
          "a sleep of zero never goes to a lower thread");
    xsched_yield_any(&s, a);
    check(switches_to(&s, low), "NtYieldExecution goes to a lower one");
    check(quiet(&s), "which runs on with the yielder ready above it");
    ticks(&s, 20);
    check(switches_to(&s, a), "until its quantum ends");
}

static void dispatch_level(void)
{
    XSched s;
    int lo, hi, arg = -2;

    xsched_init(&s);
    lo = xsched_thread_create(&s, 0, 0);
    hi = xsched_thread_create(&s, 2, 0);
    switches_to(&s, hi);
    xsched_block(&s, hi);
    check(s.owner == lo, "set up: the lower thread owns the CPU");

    xsched_raise(&s, XSCHED_DISPATCH_LEVEL);
    xsched_wake(&s, hi);
    check(s.next == hi, "woken at DISPATCH_LEVEL: it is the next thread");
    check(!xsched_attention(&s) && xsched_next(&s, &arg) == XSCHED_ACT_NONE
          && s.owner == lo, "no switch at DISPATCH_LEVEL");
    check(!xsched_block(&s, lo) && s.owner == lo,
          "nor a blocking call: refused");
    xsched_lower(&s, XSCHED_PASSIVE_LEVEL);
    check(switches_to(&s, hi), "the lower lets it in");

    /* DPCs drain before the thread switch a lower allows. */
    xsched_block(&s, hi);
    xsched_raise(&s, XSCHED_DISPATCH_LEVEL);
    xsched_wake(&s, hi);
    check(xsched_dpc_queue(&s) == 0, "a DPC queued under an owner is the owner's");
    check(!xsched_attention(&s), "it does not run at DISPATCH_LEVEL");
    xsched_lower(&s, XSCHED_PASSIVE_LEVEL);
    check(xsched_next(&s, &arg) == XSCHED_ACT_DPCS
          && s.irql == XSCHED_DISPATCH_LEVEL && s.owner == lo,
          "after the lower the DPCs drain first, at DISPATCH_LEVEL");
    xsched_dpc_queue(&s);               /* one queued by the drain itself */
    xsched_dpcs_done(&s);
    check(s.irql == XSCHED_PASSIVE_LEVEL
          && xsched_next(&s, &arg) == XSCHED_ACT_DPCS,
          "a DPC queued during the drain gets a drain of its own");
    xsched_dpcs_done(&s);
    check(switches_to(&s, hi), "then the thread switch");
}

static void lines(void)
{
    XSched s;
    int t, arg = -2;

    xsched_init(&s);
    t = xsched_thread_create(&s, 0, 0);
    check(xsched_post(&s, 3, 5) == 0, "a line posted under an owner waits for it");
    check(xsched_attention(&s) && xsched_next(&s, &arg) == XSCHED_ACT_ISR
          && arg == 3 && s.irql == 5, "the owner runs it at the routine's level");

    /* Nested: a higher line interrupts the routine, an equal one does not. */
    xsched_post(&s, 4, 5);
    check(!xsched_attention(&s), "a line at the current level is masked");
    xsched_post(&s, 9, 12);
    check(xsched_next(&s, &arg) == XSCHED_ACT_ISR && arg == 9 && s.irql == 12,
          "a higher line nests");
    xsched_isr_done(&s);
    check(s.irql == 5, "back to the first routine's level");
    xsched_isr_done(&s);
    check(s.irql == XSCHED_PASSIVE_LEVEL
          && xsched_next(&s, &arg) == XSCHED_ACT_ISR && arg == 4,
          "the masked line runs once the level drops");
    xsched_isr_done(&s);
    check(quiet(&s), "all delivered");

    /* A raise to a device level masks the lines at or below it. */
    xsched_raise(&s, 12);
    xsched_post(&s, 3, 5);
    xsched_post(&s, 9, 12);
    check(!xsched_attention(&s), "raised to 12: lines at 5 and 12 are masked");
    xsched_lower(&s, XSCHED_DISPATCH_LEVEL);
    check(xsched_next(&s, &arg) == XSCHED_ACT_ISR && arg == 9,
          "lowered to DISPATCH_LEVEL: the higher line first");
    xsched_isr_done(&s);
    check(xsched_next(&s, &arg) == XSCHED_ACT_ISR && arg == 3, "then the lower");
    xsched_isr_done(&s);
    xsched_lower(&s, XSCHED_PASSIVE_LEVEL);

    /* cli holds lines, DPCs and switches off until the sti. */
    xsched_ints_off(&s);
    xsched_post(&s, 3, 5);
    xsched_dpc_queue(&s);
    xsched_thread_create(&s, 4, 0);
    check(quiet(&s), "interrupts off: nothing is delivered and nobody switches");
    xsched_ints_on(&s);
    check(xsched_next(&s, &arg) == XSCHED_ACT_ISR && arg == 3,
          "interrupts on: the line is delivered");
    xsched_isr_done(&s);
    (void)t;
}

static void idle_delivery(void)
{
    XSched s;
    int t, arg = -2;

    xsched_init(&s);
    t = xsched_thread_create(&s, 0, 0);
    xsched_block(&s, t);
    check(xsched_post(&s, 3, 5) == 1, "idle CPU: the poster holds it");
    check(xsched_post(&s, 4, 5) == 0, "a second poster does not");
    check(xsched_next(&s, &arg) == XSCHED_ACT_ISR && arg == 3,
          "the poster runs the routine");
    xsched_wake(&s, t);                 /* the routine sets an event */
    xsched_dpc_queue(&s);               /* and queues a DPC */
    check(s.owner == XSCHED_NONE, "a thread woken by the routine waits for it");
    xsched_isr_done(&s);
    check(xsched_next(&s, &arg) == XSCHED_ACT_ISR && arg == 4,
          "the second line runs on the same holder");
    xsched_isr_done(&s);
    check(xsched_next(&s, &arg) == XSCHED_ACT_DPCS, "then the DPCs");
    xsched_dpcs_done(&s);
    check(switches_to(&s, t), "then the poster hands the CPU to the woken thread");

    xsched_block(&s, t);
    check(xsched_dpc_queue(&s) == 1 && xsched_next(&s, &arg) == XSCHED_ACT_DPCS,
          "a DPC queued on an idle CPU is drained by whoever queued it");
    xsched_dpcs_done(&s);
    check(xsched_next(&s, &arg) == XSCHED_ACT_NONE
          && xsched_post(&s, 3, 5) == 1,
          "with nothing left the poster lets go: the CPU can be taken again");
}

/* xsched_peek says what xsched_next would do and changes nothing;
 * xsched_take_idle holds an idle CPU for work already noted. */
static void peek_and_take(void)
{
    XSched s;
    int t, arg = -2;

    xsched_init(&s);
    t = xsched_thread_create(&s, 0, 0);
    xsched_block(&s, t);
    check(xsched_take_idle(&s) == 1, "an idle CPU can be taken");
    check(xsched_take_idle(&s) == 0, "but only once");
    xsched_dpc_queue(&s);
    xsched_post(&s, 3, 5);
    check(xsched_peek(&s) == XSCHED_ACT_ISR && xsched_peek(&s) == XSCHED_ACT_ISR
          && s.lines == 1u << 3 && s.dpcs == 1, "peek: the line first, nothing taken");
    check(xsched_next(&s, &arg) == XSCHED_ACT_ISR && arg == 3, "next agrees");
    check(xsched_peek(&s) == XSCHED_ACT_NONE, "inside the routine the DPCs wait");
    xsched_isr_done(&s);
    check(xsched_peek(&s) == XSCHED_ACT_DPCS && s.dpcs == 1, "then the DPCs");
    xsched_next(&s, &arg);
    xsched_dpcs_done(&s);
    xsched_wake(&s, t);
    check(xsched_peek(&s) == XSCHED_ACT_SWITCH && s.owner == XSCHED_NONE,
          "then the woken thread");
    check(switches_to(&s, t) && xsched_take_idle(&s) == 0,
          "an owned CPU cannot be taken");
}

static void suspends(void)
{
    XSched s;
    int main_t, spin, arg = -2;

    xsched_init(&s);
    main_t = xsched_thread_create(&s, 0, 0);
    spin = xsched_thread_create(&s, 2, 1);
    check(quiet(&s) && s.owner == main_t,
          "created suspended: never given the CPU, whatever its priority");
    check(xsched_resume(&s, spin) == 1, "its first resume reports a count of one");
    check(switches_to(&s, spin), "and lets it run");
    check(xsched_resume(&s, spin) == 0 && s.th[spin].suspend == 0,
          "a resume at a count of zero does nothing");

    /* The owner suspends itself: the CPU moves on at once. */
    check(xsched_suspend(&s, spin) == 0 && s.owner == main_t,
          "a self-suspend gives the CPU up");
    check(xsched_suspend(&s, spin) == 1 && xsched_resume(&s, spin) == 2
          && quiet(&s), "counts nest: one resume of two is not enough");
    xsched_resume(&s, spin);
    check(switches_to(&s, spin), "the last one is");

    /* A resume that lands before the suspend it was meant to undo: the
     * suspend still holds, as on the console. The title's own order is its
     * own; the count is exact. */
    xsched_block(&s, spin);
    check(xsched_resume(&s, spin) == 0, "resume first: nothing to undo");
    xsched_wake(&s, spin);
    switches_to(&s, spin);
    xsched_suspend(&s, spin);
    check(s.owner == main_t && s.th[spin].suspend == 1,
          "then the suspend: the thread stays suspended");

    /* Suspended while waiting: the wake does not make it runnable. */
    xsched_resume(&s, spin);
    switches_to(&s, spin);
    xsched_block(&s, spin);
    xsched_suspend(&s, spin);
    xsched_wake(&s, spin);
    check(quiet(&s) && s.owner == main_t,
          "woken while suspended: still not given the CPU");
    xsched_resume(&s, spin);
    check(switches_to(&s, spin), "until its resume");

    /* A routine suspends the thread it interrupted. */
    xsched_post(&s, 3, 5);
    xsched_next(&s, &arg);
    xsched_suspend(&s, spin);
    check(s.owner == XSCHED_NONE && s.next == main_t,
          "suspended from a routine: the CPU is promised to the next thread");
    xsched_isr_done(&s);
    check(switches_to(&s, main_t), "which gets it when the routine returns");
}

static void priorities(void)
{
    XSched s;
    int a, b;

    xsched_init(&s);
    a = xsched_thread_create(&s, 0, 0);
    b = xsched_thread_create(&s, 0, 0);
    xsched_set_priority(&s, a, 7);
    check(s.th[a].priority == 15 && quiet(&s),
          "the owner raised to the highest: 15, and it keeps the CPU");
    ticks(&s, 40);
    check(quiet(&s), "an equal of its old priority no longer gets a turn");
    xsched_set_priority(&s, a, -1);
    check(switches_to(&s, b), "lowered below a ready thread: that one runs");
    xsched_set_priority(&s, b, 100);
    check(s.th[b].priority == XSCHED_MAX_PRIORITY, "priorities stop at 31");
    xsched_thread_exit(&s, b);
    check(s.owner == a, "the owner ends: the next ready thread runs");
    xsched_thread_exit(&s, a);
    check(s.owner == XSCHED_NONE && quiet(&s), "no threads: idle");
}

/* Boosts, as the console's run of conformance/stress_title showed them. */
static void boosts(void)
{
    XSched s;
    int a, b, i;

    xsched_init(&s);
    a = xsched_thread_create(&s, 0, 0);
    b = xsched_thread_create(&s, 0, 0);
    xsched_block(&s, b);
    check(s.owner == a, "a runs, b waits");

    xsched_wake(&s, b);
    xsched_boost(&s, b, 1);
    check(s.th[b].priority == 9 && s.th[b].base == 8,
          "a wake with increment 1: base plus 1");
    check(switches_to(&s, b), "the boosted equal takes the CPU at the safe point");
    xsched_block(&s, b);

    check(xsched_set_current(&s, b, 8) == 9, "back to its base by hand");
    check(xsched_set_no_boost(&s, b, 1) == 0, "boosts were allowed");
    xsched_wake(&s, b);
    xsched_boost(&s, b, 1);
    check(s.th[b].priority == 8 && quiet(&s),
          "boosts disabled: the wake leaves it at its base, behind the owner");
    check(xsched_set_no_boost(&s, b, 0) == 1, "and were disabled");

    xsched_boost(&s, a, 4);
    check(s.th[a].priority == 12, "an increment of 4: 12");
    xsched_boost(&s, a, 2);
    check(s.th[a].priority == 12, "a smaller increment does not lower it");
    xsched_boost(&s, a, 0);
    check(s.th[a].priority == 12, "nor does an increment of 0");

    /* A boost of 4 wears off one step a quantum: 12, 11, 10, 9, 8. */
    for (i = 11; i >= 8; i--) {
        ticks(&s, XSCHED_QUANTUM / XSCHED_TICK_CHARGE);
        if (s.th[a].priority != i)
            break;
    }
    check(i == 7 && s.owner == a, "one step at each quantum's end, down to the base");
    ticks(&s, 3 * XSCHED_QUANTUM / XSCHED_TICK_CHARGE);
    check(s.th[a].base == 8 && s.th[a].priority == 8, "and no lower");
}

static void boost_handover(void)
{
    XSched s;
    int a, b;

    xsched_init(&s);
    a = xsched_thread_create(&s, 0, 0);
    b = xsched_thread_create(&s, 0, 0);
    xsched_boost(&s, a, 1);
    ticks(&s, XSCHED_QUANTUM / XSCHED_TICK_CHARGE - 1);
    check(quiet(&s), "a boosted owner keeps the CPU from a ready equal");
    xsched_tick(&s);
    check(s.th[a].priority == 8 && switches_to(&s, b),
          "its boost worn off at the quantum's end, the equal gets a turn");
}

static void boost_limits(void)
{
    XSched s;
    int a, b, c, i;

    xsched_init(&s);
    a = xsched_thread_create(&s, 5, 0);
    xsched_boost(&s, a, 4);
    check(s.th[a].priority == 15, "boosts stop at 15");
    b = xsched_thread_create(&s, 0, 0);
    xsched_set_priority(&s, b, 9);
    xsched_boost(&s, b, 2);
    check(s.th[b].base == 17 && s.th[b].priority == 17,
          "a base above 15 is never boosted");

    /* The readback the console gave: base 10, priority 12, base to 6. */
    c = xsched_thread_create(&s, 0, 1);
    xsched_set_priority(&s, c, 2);
    check(s.th[c].base == 10 && s.th[c].priority == 10, "a new base of 10: 10");
    check(xsched_set_current(&s, c, 12) == 10 && s.th[c].priority == 12
          && s.th[c].base == 10, "KeSetPriorityThread: 12 on base 10, old 10");
    xsched_boost(&s, c, 2);
    check(s.th[c].priority == 12, "a boost of 2 adds nothing to 12 on 10");
    xsched_set_priority(&s, c, -2);
    check(s.th[c].base == 6 && s.th[c].priority == 8,
          "base to 6: the 2 on top stays, 8");
    xsched_set_priority(&s, c, 6);
    check(s.th[c].base == 14 && s.th[c].priority == 15,
          "base to 14: 16 stops at 15");

    /* Six wakes of 10 empty a quantum of 60: refilled, a boost loses a step. */
    xsched_thread_exit(&s, a);
    xsched_thread_exit(&s, b);
    xsched_set_priority(&s, c, 0);
    xsched_set_current(&s, c, 8);
    xsched_resume(&s, c);
    check(s.owner == c, "c alone");
    xsched_boost(&s, c, 3);
    s.th[c].quantum = XSCHED_QUANTUM;
    for (i = 0; i < 6; i++) {
        xsched_block(&s, c);
        xsched_wake(&s, c);
    }
    check(s.th[c].quantum == XSCHED_QUANTUM && s.th[c].priority == 10,
          "a wake that empties the quantum refills it and takes a step off");
}

static void table_full(void)
{
    XSched s;
    int i, last = 0;

    xsched_init(&s);
    for (i = 0; i < XSCHED_MAX_THREADS; i++)
        last = xsched_thread_create(&s, 0, 0);
    check(last == XSCHED_MAX_THREADS - 1
          && xsched_thread_create(&s, 0, 0) == XSCHED_NONE,
          "a full table refuses another thread");
    xsched_thread_exit(&s, 5);
    check(xsched_thread_create(&s, 0, 0) == 5, "a freed slot is used again");
}

int main(void)
{
    printf("kernel_sched:\n");
    priority_order();
    wakes();
    round_robin();
    dispatch_level();
    lines();
    idle_delivery();
    peek_and_take();
    suspends();
    priorities();
    boosts();
    boost_handover();
    boost_limits();
    table_full();
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}

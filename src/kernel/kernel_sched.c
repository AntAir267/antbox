/*
 * kernel_sched.c - the guest CPU's scheduler, as plain logic.
 *
 * From rtaranu/xboxrecomp 49f88d03 (MIT; NOTICE). See kernel_sched.h. The rules, and where each comes from:
 *  - the highest-priority ready thread runs;
 *  - a wake with an increment raises a thread that allows boosts to its base
 *    plus the increment, never lower than it stands, never above 15; a boost
 *    loses a step at each quantum's end; a new base keeps the boost on top
 *    (all read from a console run of conformance/stress_title, its boost cases);
 *  - a boost also loses a step when a wake's charge empties the quantum
 *    (assumed: read only with boosts disabled, where nothing changed);
 *  - a thread woken below or at the owner's priority waits its turn (read);
 *  - a thread woken above the owner takes the CPU at the owner's next safe
 *    point below DISPATCH_LEVEL (read at DISPATCH_LEVEL, where it becomes
 *    the processor's next thread; assumed the same from PASSIVE_LEVEL);
 *  - a wake costs 10 quantum units, an empty quantum is refilled (read);
 *  - a millisecond costs the owner 3, and when its quantum ends a ready
 *    thread of its own priority gets a turn (inferred, and NT's rule);
 *  - a resume is charged as a wake (assumed);
 *  - NtYieldExecution gives the CPU to the best ready thread whatever its
 *    priority, a sleep of zero only to the owner's priority or above (both
 *    read from a console run of conformance/stress_title).
 */
#include "kernel_sched.h"

#include <string.h>

static int valid(const XSched *s, int id)
{
    return id >= 0 && id < XSCHED_MAX_THREADS && s->th[id].state != XSCHED_FREE;
}

static int can_run(const XSched *s, int id)
{
    return s->th[id].state == XSCHED_READY && s->th[id].suspend == 0;
}

/* The CPU is running a routine or a drain: no thread is handed the CPU from
 * under it. */
static int busy(const XSched *s)
{
    return s->isr_depth || s->in_dpc;
}

/* The best thread that could take the CPU: highest priority, and among
 * those the one ready longest. `only` limits it to one priority (-1: any). */
static int pick(const XSched *s, int only)
{
    int i, best = XSCHED_NONE;

    for (i = 0; i < XSCHED_MAX_THREADS; i++) {
        const XSchedThread *t = &s->th[i];
        if (!can_run(s, i) || (only >= 0 && t->priority != only))
            continue;
        if (best == XSCHED_NONE || t->priority > s->th[best].priority
                || (t->priority == s->th[best].priority
                    && t->order < s->th[best].order))
            best = i;
    }
    return best;
}

static void make_ready(XSched *s, int id, int front)
{
    s->th[id].state = XSCHED_READY;
    s->th[id].order = front ? --s->head : ++s->tail;
}

static void run(XSched *s, int id)
{
    s->th[id].state = XSCHED_RUNNING;
    s->owner = id;
    s->next = XSCHED_NONE;
    s->next_turn = 0;
}

/* A boost wears off one step; a fixed (real-time) priority has none. */
static void decay(XSchedThread *t)
{
    if (t->base <= XSCHED_TOP_DYNAMIC && t->priority > t->base)
        t->priority--;
}

static void charge_wake(XSchedThread *t)
{
    t->quantum -= XSCHED_WAKE_CHARGE;
    if (t->quantum <= 0) {
        t->quantum = XSCHED_QUANTUM;
        decay(t);
    }
}

/* After any change to who is ready: an idle CPU goes to the best thread at
 * once; a busy one notes who is next. */
static void resched(XSched *s)
{
    int best = pick(s, -1);

    if (s->owner == XSCHED_NONE) {
        if (best != XSCHED_NONE && !busy(s) && !s->idle_held)
            run(s, best);
        else
            s->next = best, s->next_turn = 0;
        return;
    }
    if (best != XSCHED_NONE
            && s->th[best].priority > s->th[s->owner].priority) {
        s->next = best;
        s->next_turn = 0;
    } else if (!(s->next_turn && s->next != XSCHED_NONE
                 && can_run(s, s->next)
                 && s->th[s->next].priority == s->th[s->owner].priority)) {
        s->next = XSCHED_NONE;
        s->next_turn = 0;
    }
}

void xsched_init(XSched *s)
{
    memset(s, 0, sizeof *s);
    s->owner = s->next = XSCHED_NONE;
}

/* ── Threads ───────────────────────────────────────────────────────── */

static int8_t priority_of(int relative)
{
    int p = XSCHED_BASE_PRIORITY + relative;

    return (int8_t)(p < 0 ? 0 : p > XSCHED_MAX_PRIORITY ? XSCHED_MAX_PRIORITY : p);
}

int xsched_thread_create(XSched *s, int relative, int suspended)
{
    int id;

    for (id = 0; id < XSCHED_MAX_THREADS; id++)
        if (s->th[id].state == XSCHED_FREE)
            break;
    if (id == XSCHED_MAX_THREADS)
        return XSCHED_NONE;
    s->th[id].priority = s->th[id].base = priority_of(relative);
    s->th[id].no_boost = 0;
    s->th[id].suspend = suspended ? 1 : 0;
    s->th[id].quantum = XSCHED_QUANTUM;
    make_ready(s, id, 0);
    resched(s);
    return id;
}

void xsched_thread_exit(XSched *s, int id)
{
    if (!valid(s, id))
        return;
    s->th[id].state = XSCHED_FREE;
    if (s->owner == id)
        s->owner = XSCHED_NONE;
    resched(s);
}

void xsched_set_priority(XSched *s, int id, int relative)
{
    XSchedThread *t;
    int base, p;

    if (!valid(s, id))
        return;
    t = &s->th[id];
    base = priority_of(relative);
    p = t->priority + (base - t->base);
    if (base > XSCHED_TOP_DYNAMIC || p < base)
        p = base;
    else if (p > XSCHED_TOP_DYNAMIC)
        p = XSCHED_TOP_DYNAMIC;
    t->base = (int8_t)base;
    t->priority = (int8_t)p;
    resched(s);
}

int xsched_set_current(XSched *s, int id, int priority)
{
    int old;

    if (!valid(s, id))
        return 0;
    old = s->th[id].priority;
    if (priority < 0)
        priority = 0;
    if (priority > XSCHED_MAX_PRIORITY)
        priority = XSCHED_MAX_PRIORITY;
    s->th[id].priority = (int8_t)priority;
    resched(s);
    return old;
}

int xsched_set_no_boost(XSched *s, int id, int disable)
{
    int old;

    if (!valid(s, id))
        return 0;
    old = s->th[id].no_boost;
    s->th[id].no_boost = disable ? 1 : 0;
    return old;
}

void xsched_boost(XSched *s, int id, int increment)
{
    XSchedThread *t;
    int p;

    if (!valid(s, id) || increment <= 0)
        return;
    t = &s->th[id];
    if (t->no_boost || t->base > XSCHED_TOP_DYNAMIC)
        return;
    p = t->base + increment;
    if (p > XSCHED_TOP_DYNAMIC)
        p = XSCHED_TOP_DYNAMIC;
    if (p <= t->priority)
        return;
    t->priority = (int8_t)p;
    resched(s);
}

int xsched_block(XSched *s, int id)
{
    if (id != s->owner || id == XSCHED_NONE
            || s->irql >= XSCHED_DISPATCH_LEVEL)
        return 0;
    s->th[id].state = XSCHED_WAITING;
    s->owner = XSCHED_NONE;
    resched(s);
    return 1;
}

void xsched_wake(XSched *s, int id)
{
    if (!valid(s, id) || s->th[id].state != XSCHED_WAITING)
        return;
    charge_wake(&s->th[id]);
    make_ready(s, id, 0);
    resched(s);
}

static void yield_to(XSched *s, int id, int any)
{
    int to;

    if (id != s->owner || id == XSCHED_NONE)
        return;
    to = pick(s, -1);
    if (to == XSCHED_NONE
            || (!any && s->th[to].priority < s->th[id].priority))
        return;
    s->th[id].quantum = XSCHED_QUANTUM;
    s->next = to;
    s->next_turn = 1;   /* the owner goes behind its equals */
}

void xsched_yield(XSched *s, int id)     { yield_to(s, id, 0); }
void xsched_yield_any(XSched *s, int id) { yield_to(s, id, 1); }

int xsched_suspend(XSched *s, int id)
{
    int before;

    if (!valid(s, id))
        return 0;
    before = s->th[id].suspend++;
    if (id == s->owner) {
        make_ready(s, id, 0);
        s->owner = XSCHED_NONE;
    }
    resched(s);
    return before;
}

int xsched_resume(XSched *s, int id)
{
    int before;

    if (!valid(s, id) || s->th[id].suspend == 0)
        return 0;
    before = s->th[id].suspend--;
    if (s->th[id].suspend == 0 && s->th[id].state == XSCHED_READY) {
        charge_wake(&s->th[id]);
        make_ready(s, id, 0);
    }
    resched(s);
    return before;
}

void xsched_tick(XSched *s)
{
    XSchedThread *t;
    int to;

    if (s->owner == XSCHED_NONE)
        return;
    t = &s->th[s->owner];
    t->quantum -= XSCHED_TICK_CHARGE;
    if (t->quantum > 0)
        return;
    t->quantum = XSCHED_QUANTUM;
    decay(t);
    /* Its equals, or a higher thread it was running in front of (after
     * xsched_yield_any or as its boost wore off). */
    to = pick(s, -1);
    if (to != XSCHED_NONE && s->th[to].priority >= t->priority
            && s->next == XSCHED_NONE) {
        s->next = to;
        s->next_turn = 1;
    }
}

/* ── Interrupt level, lines and DPCs ───────────────────────────────── */

int xsched_raise(XSched *s, int irql)
{
    int before = s->irql;

    s->irql = irql;
    return before;
}

int xsched_lower(XSched *s, int irql)
{
    return xsched_raise(s, irql);
}

void xsched_ints_off(XSched *s) { s->ints_off = 1; }
void xsched_ints_on(XSched *s)  { s->ints_off = 0; }

/* An idle CPU with nobody on it: whoever brings work holds it. */
static int take_idle(XSched *s)
{
    if (s->owner != XSCHED_NONE || busy(s) || s->idle_held)
        return 0;
    s->idle_held = 1;
    return 1;
}

int xsched_post(XSched *s, int line, int irql)
{
    if (line < 0 || line >= XSCHED_LINES)
        return 0;
    s->lines |= 1u << line;
    s->line_irql[line] = (uint8_t)irql;
    return take_idle(s);
}

int xsched_dpc_queue(XSched *s)
{
    s->dpcs++;
    return take_idle(s);
}

/* ── Decisions ─────────────────────────────────────────────────────── */

/* The pending line with the highest level above the current one. */
static int line_due(const XSched *s)
{
    int i, best = XSCHED_NONE;

    if (s->ints_off)
        return XSCHED_NONE;
    for (i = 0; i < XSCHED_LINES; i++)
        if ((s->lines >> i & 1u) && s->line_irql[i] > s->irql
                && (best == XSCHED_NONE
                    || s->line_irql[i] > s->line_irql[best]))
            best = i;
    return best;
}

static int dpcs_due(const XSched *s)
{
    return s->dpcs && !s->in_dpc && !s->ints_off
        && s->irql < XSCHED_DISPATCH_LEVEL;
}

static int switch_due(const XSched *s)
{
    if (s->irql >= XSCHED_DISPATCH_LEVEL || busy(s) || s->ints_off)
        return 0;
    return s->next != XSCHED_NONE;
}

int xsched_attention(const XSched *s)
{
    return line_due(s) != XSCHED_NONE || dpcs_due(s) || switch_due(s);
}

XSchedAction xsched_peek(const XSched *s)
{
    if (line_due(s) != XSCHED_NONE)
        return XSCHED_ACT_ISR;
    if (dpcs_due(s))
        return XSCHED_ACT_DPCS;
    if (switch_due(s))
        return XSCHED_ACT_SWITCH;
    return XSCHED_ACT_NONE;
}

int xsched_take_idle(XSched *s)
{
    return take_idle(s);
}

XSchedAction xsched_next(XSched *s, int *arg)
{
    int line = line_due(s);

    if (line != XSCHED_NONE) {
        s->lines &= ~(1u << line);
        s->isr_saved[s->isr_depth++] = (uint8_t)s->irql;
        s->irql = s->line_irql[line];
        *arg = line;
        return XSCHED_ACT_ISR;
    }
    if (dpcs_due(s)) {
        s->dpcs = 0;
        s->in_dpc = 1;
        s->dpc_saved = s->irql;
        s->irql = XSCHED_DISPATCH_LEVEL;
        return XSCHED_ACT_DPCS;
    }
    if (switch_due(s)) {
        int to = s->next;

        if (s->owner != XSCHED_NONE)    /* a turn's end goes to the back */
            make_ready(s, s->owner, !s->next_turn);
        s->idle_held = 0;
        run(s, to);
        *arg = to;
        return XSCHED_ACT_SWITCH;
    }
    if (!busy(s))
        s->idle_held = 0;   /* a poster lets the idle CPU go */
    return XSCHED_ACT_NONE;
}

void xsched_isr_done(XSched *s)
{
    if (s->isr_depth)
        s->irql = s->isr_saved[--s->isr_depth];
}

void xsched_dpcs_done(XSched *s)
{
    if (s->in_dpc) {
        s->in_dpc = 0;
        s->irql = s->dpc_saved;
    }
}

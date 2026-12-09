/*
 * kernel_sched.h - the guest CPU's scheduler, as plain logic.
 *
 * The console has one processor. This is its bookkeeping and nothing else:
 * no host threads, no locks, no clocks. The caller reports events (a thread
 * became ready, the owner blocks, a millisecond passed, a device raised a
 * line) and reads the decisions: who owns the CPU, and what the owner does
 * at its next safe point. docs/runtime/guest-cpus.md (RECOMP_CPU=one) has
 * how it is used.
 *
 * From rtaranu/xboxrecomp 49f88d03 (MIT, (c) 2026 sp00nz and the
 * contributors; NOTICE), unchanged but for this note. The console readings
 * it cites are rtaranu's.
 *
 * Every function is called with whatever lock guards the XSched held; the
 * logic itself is single-threaded and deterministic.
 */
#ifndef XBOXRECOMP_KERNEL_SCHED_H
#define XBOXRECOMP_KERNEL_SCHED_H

#include <stdint.h>

#define XSCHED_MAX_THREADS   64
#define XSCHED_LINES         32
#define XSCHED_NONE          (-1)

/* Read from a retail kernel: a title's process has base priority 8 and a
 * quantum of 60 units, a wake costs the woken thread 10. Three units a
 * millisecond is inferred (every running thread's quantum was a multiple
 * of three), which makes the quantum 20 ms. */
#define XSCHED_BASE_PRIORITY 8
#define XSCHED_MAX_PRIORITY  31
#define XSCHED_QUANTUM       60
#define XSCHED_TICK_CHARGE   3
#define XSCHED_WAKE_CHARGE   10

#define XSCHED_PASSIVE_LEVEL  0
#define XSCHED_DISPATCH_LEVEL 2

typedef enum {
    XSCHED_FREE = 0,    /* no thread in this slot */
    XSCHED_READY,       /* wants the CPU (runs only with a suspend count of 0) */
    XSCHED_RUNNING,     /* the owner */
    XSCHED_WAITING      /* inside a blocking call */
} XSchedState;

/* The top of the range boosts reach; a base above it is a fixed priority. */
#define XSCHED_TOP_DYNAMIC   15

typedef struct {
    uint8_t  state;         /* XSchedState */
    int8_t   priority;      /* 0..31: the base plus a boost */
    int8_t   base;          /* base 8 plus what the title asked for */
    uint8_t  no_boost;      /* KeSetDisableBoostThread */
    int16_t  suspend;       /* suspend count */
    int16_t  quantum;       /* units left */
    int64_t  order;         /* place among ready threads of one priority */
} XSchedThread;

/* What the CPU's holder does next (xsched_next). */
typedef enum {
    XSCHED_ACT_NONE = 0,    /* carry on */
    XSCHED_ACT_ISR,         /* run this line's routine, then xsched_isr_done */
    XSCHED_ACT_DPCS,        /* drain the DPC queue, then xsched_dpcs_done */
    XSCHED_ACT_SWITCH       /* the CPU now belongs to another thread */
} XSchedAction;

typedef struct {
    XSchedThread th[XSCHED_MAX_THREADS];
    int      owner;         /* the thread running guest code, or NONE: idle */
    int      next;          /* takes the CPU at the next safe point below
                             * DISPATCH_LEVEL (the console's NextThread) */
    int      next_turn;     /* next was chosen by a quantum's end */
    int      irql;
    int      ints_off;      /* between a cli and its sti */
    uint32_t lines;         /* pending interrupt lines */
    uint8_t  line_irql[XSCHED_LINES];
    int      dpcs;          /* queued DPCs */
    int      in_dpc;        /* a drain is running */
    int      dpc_saved;     /* the IRQL it started from */
    int      idle_held;     /* a poster holds the idle CPU */
    int      isr_depth;     /* routines running, nested */
    uint8_t  isr_saved[XSCHED_LINES];   /* the IRQL each one interrupted */
    int64_t  tail, head;    /* order counters */
} XSched;

void xsched_init(XSched *s);

/* ── Threads ───────────────────────────────────────────────────────── */

/* A new thread at base priority plus `relative`; with `suspended` it has a
 * suspend count of one. Returns its id, or XSCHED_NONE when the table is
 * full. On an idle CPU a thread that can run owns it at once. */
int  xsched_thread_create(XSched *s, int relative, int suspended);
void xsched_thread_exit(XSched *s, int id);
/* The base priority (KeSetBasePriorityThread): a boost the thread has stays
 * on top of the new base. */
void xsched_set_priority(XSched *s, int id, int relative);
/* The priority itself, the base kept (KeSetPriorityThread). Returns the old
 * priority. */
int  xsched_set_current(XSched *s, int id, int priority);
/* KeSetDisableBoostThread. Returns whether boosts were disabled before. */
int  xsched_set_no_boost(XSched *s, int id, int disable);
/* A boost of `increment` over the base, for a thread that allows one, when
 * that is above where it stands (a wake's increment, KeBoostPriorityThread).
 * Boosts stop at XSCHED_TOP_DYNAMIC and wear off one step at each quantum's
 * end. */
void xsched_boost(XSched *s, int id, int increment);

/* The owner enters a call that may block. The CPU goes to the best ready
 * thread, or idle. Returns 0 and changes nothing when the caller is not the
 * owner or the IRQL is DISPATCH_LEVEL or above, where the console cannot
 * wait either. */
int  xsched_block(XSched *s, int id);
/* A waiting thread's call is over. It is ready, charged for the wake (an
 * emptied quantum is refilled and a boost loses a step); it owns the CPU
 * when xsched_owner says so, which may be much later. The wake's increment
 * is a separate xsched_boost. */
void xsched_wake(XSched *s, int id);
/* The owner offers the CPU to a ready thread of its own priority or above
 * (a sleep of zero), or to the best ready thread of any priority
 * (NtYieldExecution). */
void xsched_yield(XSched *s, int id);
void xsched_yield_any(XSched *s, int id);

/* Both return the count before the call. A suspended thread is never given
 * the CPU; the owner suspending itself gives it up at once. A resume at a
 * count of zero does nothing. */
int  xsched_suspend(XSched *s, int id);
int  xsched_resume(XSched *s, int id);

/* One millisecond of guest time on the owner. At its quantum's end a boost
 * loses a step. */
void xsched_tick(XSched *s);

/* ── Interrupt level, lines and DPCs ───────────────────────────────── */

/* Both return the level before the call. Neither decides anything: after a
 * lower the caller asks xsched_next. */
int  xsched_raise(XSched *s, int irql);
int  xsched_lower(XSched *s, int irql);
void xsched_ints_off(XSched *s);
void xsched_ints_on(XSched *s);

/* A device raised a line whose routine runs at `irql`. Returns 1 when the
 * CPU is idle: the poster holds it now and must call xsched_next until
 * XSCHED_ACT_NONE or XSCHED_ACT_SWITCH. Returns 0 when the owner will see it
 * at its next safe point. */
int  xsched_post(XSched *s, int line, int irql);
/* Returns as xsched_post does: 1 when the caller now holds an idle CPU. */
int  xsched_dpc_queue(XSched *s);

/* ── Decisions ─────────────────────────────────────────────────────── */

/* Whether xsched_next has anything for the CPU's holder: the word a loop
 * back edge tests. */
int  xsched_attention(const XSched *s);

/* The safe point. Called by the CPU's holder (the owner, or a poster on an
 * idle CPU) until it returns XSCHED_ACT_NONE or XSCHED_ACT_SWITCH.
 *   ISR:    *arg is the line; the IRQL is the routine's.
 *   DPCS:   the IRQL is DISPATCH_LEVEL.
 *   SWITCH: *arg is the new owner; the caller stops running guest code. */
XSchedAction xsched_next(XSched *s, int *arg);
/* What xsched_next would do, changing nothing. */
XSchedAction xsched_peek(const XSched *s);
/* An idle CPU with nobody holding it: the caller holds it now (1), and
 * calls xsched_next as a poster does. */
int  xsched_take_idle(XSched *s);
void xsched_isr_done(XSched *s);
void xsched_dpcs_done(XSched *s);

#endif

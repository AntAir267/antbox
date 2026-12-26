/*
 * win32_compat.c - POSIX implementation of generic Win32 host primitives.
 *
 * See win32_compat.h. This is deliberately a *generic* OS-primitive layer
 * (threads/events/mutexes/atomics/heap/timers) -- it carries no Xbox
 * semantics. The Xbox kernel HLE in src/kernel builds on top of it.
 *
 * POSIX (Linux/MacOS) only.
 */

#if !defined(_WIN32)

/* Enable memfd_create, MAP_FIXED_NOREPLACE, timegm. Must precede all #includes. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/* Darwin: exposes memset_s, its explicit_bzero equivalent. */
#define __STDC_WANT_LIB_EXT1__ 1

#include "win32_compat.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <time.h>
#include <signal.h>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sched.h>
#include <fenv.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <limits.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/stat.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#else
#include <sys/sysinfo.h>
#endif
#if defined(__linux__)
#include <sys/syscall.h>          /* SYS_gettid: w32_thread_host_class */
#endif

#if defined(__ANDROID__)
/* bionic has pthread_[gs]etaffinity_np from API 36 only, and no
 * pthread_cancel at all. The affinity calls go through the scheduler's own
 * (sched_[gs]etaffinity on the thread's kernel id, which is what bionic's
 * newer wrappers do); same return convention, 0 or an errno. */
static int xr_android_setaffinity(pthread_t th, size_t n, const cpu_set_t *set)
{
    return sched_setaffinity(pthread_gettid_np(th), n, set) == 0 ? 0 : errno;
}
static int xr_android_getaffinity(pthread_t th, size_t n, cpu_set_t *set)
{
    return sched_getaffinity(pthread_gettid_np(th), n, set) == 0 ? 0 : errno;
}
#define pthread_setaffinity_np xr_android_setaffinity
#define pthread_getaffinity_np xr_android_getaffinity
#endif

/* ===================================================================== */
/* Last-error (thread-local)                                             */
/* ===================================================================== */

static __thread DWORD t_last_error = 0;

DWORD GetLastError(void)            { return t_last_error; }
VOID  SetLastError(DWORD code)      { t_last_error = code; }

/* ===================================================================== */
/* One guest CPU without thread affinity                                 */
/* ===================================================================== */

/*
 * Ported from vyanhursky/xboxrecomp dc00f70 ("one guest CPU on hosts that
 * cannot pin threads", the Def Jam: Fight for NY macOS port), with the
 * guest_turn_* names of its e5e59f6. Opt-in here: the kernel layer joins a
 * thread only under RECOMP_DEBUG=guest_cpus=token (kernel_thread.c,
 * xbox_GuestThreadPin).
 *
 * A console title was written for one core, and some rely on it without
 * saying so: two of its threads never run at the same instant. Where the
 * host can pin threads, the kernel layer puts every thread that runs guest
 * code on one CPU. Darwin on Apple Silicon cannot (SetThreadAffinityMask
 * below returns 0 there), so the same rule is kept here with a token: a
 * thread that has joined runs only while it holds it.
 *
 *   - Every blocking primitive in this file gives the token up for as long
 *     as it blocks, and takes it back before returning.
 *   - A thread that has waited a millisecond for it interrupts the holder
 *     with a signal. A holder that was in guest code hands it over from the
 *     handler: that is the preemption a single core gives the title, and a
 *     thread spinning on a flag another thread sets still lets that thread
 *     run. A holder that was in host code may hold a lock the next thread
 *     needs (the C library's, a device model's), so it only notes the
 *     request and hands over at guest_turn_checkpoint(), which the kernel
 *     layer calls on the way back to the title. What counts as guest code is
 *     the range given to guest_turn_set_code(); with none, every hand-over
 *     waits for a checkpoint or a blocking call, and a thread that spins in
 *     guest code without a kernel call keeps the CPU (upstream #160's
 *     RECOMP_GUEST_LOCK deadlock). A thread coming out of a wait, and one at
 *     time-critical priority, does not wait the millisecond.
 *   - Waiters are served in arrival order, so a thread that hands over is
 *     behind every thread that was already waiting.
 *
 * A thread that has not joined is never held up and never signalled.
 * Preempting anywhere, host code included, was tried in dc00f70 first and
 * deadlocked: a thread stopped inside getenv() held the environment lock the
 * next holder then blocked on, inside a fault handler with the signal masked.
 */
#define GC_SIGNAL    SIGUSR2
#define GC_SLICE_NS  1000000L

/* The clock every timed wait here counts on: CLOCK_MONOTONIC, so a wait's
 * length does not change when the wall clock is set (NTP, a suspend, the
 * user): a 200 ms wait taken while the date went back an hour lasted an
 * hour, and one taken while it went forward ended at once (Xrecomp 26579eef,
 * MIT). Each condition variable is made on it (w32_cond_init). macOS has no
 * pthread_condattr_setclock: there it stays the wall clock, as before. */
#if defined(__APPLE__)
#define W32_CLOCK CLOCK_REALTIME
#else
#define W32_CLOCK CLOCK_MONOTONIC
#endif

static void w32_cond_init(pthread_cond_t *c)
{
#if defined(__APPLE__)
    pthread_cond_init(c, NULL);
#else
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, W32_CLOCK);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
#endif
}

typedef struct {
    int holding;                    /* has the token */
    int urgent;                     /* interrupts the holder at once */
    volatile sig_atomic_t pending;  /* asked to hand over while in host code */
    volatile uintptr_t asked_pc;    /* where it was when first asked ... */
    struct timespec asked_at;       /* ... and when */
    volatile sig_atomic_t busy;     /* inside the token's own code */
} gc_thread;

static pthread_mutex_t gc_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  gc_cond;         /* on W32_CLOCK: gc_cond_once */
static pthread_once_t  gc_cond_once = PTHREAD_ONCE_INIT;
static void gc_cond_make(void) { w32_cond_init(&gc_cond); }
static uint64_t  gc_next, gc_serving;   /* tickets: issued, allowed to run */
static pthread_t gc_holder;
static int       gc_held;
static volatile uint64_t gc_handoffs, gc_kicks;
static uintptr_t gc_code_lo, gc_code_hi;
static volatile long gc_longest_wait_ms;    /* by a thread due to run at once */
static pthread_key_t  gc_key;
static pthread_once_t gc_once = PTHREAD_ONCE_INIT;
static __thread gc_thread *t_gc;

/* The interrupted program counter (dc00f70 used mmio_trap_pc, which this
 * runtime does not have). */
static uintptr_t gc_context_pc(void *uctx)
{
    ucontext_t *uc = (ucontext_t *)uctx;
#if defined(__APPLE__) && defined(__aarch64__)
    return (uintptr_t)uc->uc_mcontext->__ss.__pc;
#elif defined(__APPLE__) && defined(__x86_64__)
    return (uintptr_t)uc->uc_mcontext->__ss.__rip;
#elif defined(__linux__) && defined(__aarch64__)
    return (uintptr_t)uc->uc_mcontext.pc;
#elif defined(__linux__) && defined(__x86_64__)
    return (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
#else
    (void)uc;
    return 0;   /* never guest code: hand-overs wait for a checkpoint */
#endif
}

static void gc_release(gc_thread *t)
{
    t->busy = 1;
    pthread_once(&gc_cond_once, gc_cond_make);
    pthread_mutex_lock(&gc_lock);
    t->holding = 0;
    gc_held = 0;
    gc_serving++;
    pthread_cond_broadcast(&gc_cond);
    pthread_mutex_unlock(&gc_lock);
    t->busy = 0;
}

static void gc_acquire(gc_thread *t, int waited)
{
    uint64_t me;
    struct timespec t0, t1;
    int timed = waited;     /* a thread that should have run at once */

    t->busy = 1;
    pthread_once(&gc_cond_once, gc_cond_make);
    if (timed)
        clock_gettime(CLOCK_MONOTONIC, &t0);
    pthread_mutex_lock(&gc_lock);
    me = gc_next++;
    while (gc_serving != me) {
        struct timespec ts;
        /* The holder cannot exit without this lock, so it is there to be
         * signalled. A signal that finds it between two holds is lost, which
         * the next pass makes good. */
        if (waited && gc_held) {
            pthread_kill(gc_holder, GC_SIGNAL);
            gc_kicks++;
        }
        clock_gettime(W32_CLOCK, &ts);
        ts.tv_nsec += GC_SLICE_NS;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        if (pthread_cond_timedwait(&gc_cond, &gc_lock, &ts) == ETIMEDOUT)
            waited = 1;
    }
    gc_holder = pthread_self();
    gc_held = 1;
    t->holding = 1;
    pthread_mutex_unlock(&gc_lock);
    if (timed) {
        long ms;
        clock_gettime(CLOCK_MONOTONIC, &t1);
        ms = (long)(t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
        if (ms > gc_longest_wait_ms)
            gc_longest_wait_ms = ms;
    }
    t->busy = 0;
}

/* The holder was interrupted because another thread has waited its slice. */
static void gc_preempt(int sig, siginfo_t *si, void *uctx)
{
    gc_thread *t = t_gc;
    int e = errno;

    (void)sig; (void)si;
    if (t && t->holding && !t->busy) {
        uintptr_t pc = gc_context_pc(uctx);
        if (pc >= gc_code_lo && pc < gc_code_hi) {
            gc_handoffs++;
            t->pending = 0;
            gc_release(t);
            gc_acquire(t, t->urgent);
        } else if (!t->pending) {
            t->asked_pc = pc;
            clock_gettime(CLOCK_MONOTONIC, &t->asked_at);
            t->pending = 1;
        }
    }
    errno = e;
}

static void gc_thread_gone(void *p)
{
    gc_thread *t = p;

    if (t->holding)
        gc_release(t);
    free(t);
}

static void gc_setup(void)
{
    struct sigaction sa;

    pthread_key_create(&gc_key, gc_thread_gone);
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = gc_preempt;
    sa.sa_flags = SA_RESTART | SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(GC_SIGNAL, &sa, NULL);
}

void guest_turn_join(void)
{
    gc_thread *t = t_gc;

    if (t)
        return;
    pthread_once(&gc_once, gc_setup);
    t = calloc(1, sizeof *t);
    if (!t)
        return;
    pthread_setspecific(gc_key, t);
    t_gc = t;
    gc_acquire(t, 0);
}

int guest_turn_joined(void)
{
    return t_gc != NULL;
}

void guest_turn_set_code(const void *start, size_t size)
{
    gc_code_lo = (uintptr_t)start;
    gc_code_hi = (uintptr_t)start + size;
}

int guest_turn_has_code(void)
{
    return gc_code_hi > gc_code_lo;
}

static void gc_note_late(gc_thread *t);

void guest_turn_checkpoint(void)
{
    gc_thread *t = t_gc;

    if (t && t->pending) {
        t->pending = 0;
        gc_note_late(t);
        if (t->holding) {
            gc_handoffs++;
            gc_release(t);
            gc_acquire(t, t->urgent);
        }
    }
}

long guest_turn_longest_wait_ms(void)
{
    long ms = gc_longest_wait_ms;

    gc_longest_wait_ms = 0;
    return ms;
}

void guest_turn_counts(uint64_t *handoffs, uint64_t *kicks)
{
    if (handoffs) *handoffs = gc_handoffs;
    if (kicks)    *kicks = gc_kicks;
}

/* A thread kept the guest CPU in host code long after it was asked for it.
 * Nothing is wrong with a few milliseconds; tens are a hitch the title was
 * never given on its console, and the address says which host function to
 * teach to give the CPU up. */
static void gc_note_late(gc_thread *t)
{
    struct timespec now;
    long ms;
    static volatile LONG lines;

    clock_gettime(CLOCK_MONOTONIC, &now);
    ms = (long)(now.tv_sec - t->asked_at.tv_sec) * 1000 +
         (now.tv_nsec - t->asked_at.tv_nsec) / 1000000;
    if (ms >= 10 && __atomic_add_fetch(&lines, 1, __ATOMIC_SEQ_CST) <= 40)
        fprintf(stderr, "  [KERNEL] guest CPU kept %ld ms in host code after it was"
                        " asked for (at host pc %p)\n", ms, (void *)t->asked_pc);
}

/* Around anything that blocks: gc_block() before, gc_unblock(its result)
 * after. Nothing happens on a thread that has not joined. */
static int gc_block(void)
{
    gc_thread *t = t_gc;

    if (!t || !t->holding)
        return 0;
    if (t->pending) {
        t->pending = 0;
        gc_note_late(t);
    }
    gc_release(t);
    return 1;
}

static void gc_unblock(int blocked)
{
    /* A thread that wakes runs at once, as the priority boost a wait ends
     * with gives it on the console's kernel; only threads that were
     * themselves preempted, or yielded, wait out a slice. */
    if (blocked)
        gc_acquire(t_gc, 1);
}

/* Let a waiting thread run, as a yield on one core does. */
void guest_turn_yield(void)
{
    gc_thread *t = t_gc;
    int waiting;

    if (!t || !t->holding)
        return;
    t->busy = 1;
    pthread_mutex_lock(&gc_lock);
    waiting = gc_next != gc_serving + 1;
    pthread_mutex_unlock(&gc_lock);
    t->busy = 0;
    if (waiting) {
        t->pending = 0;
        gc_release(t);
        gc_acquire(t, t->urgent);
    } else {
        t->pending = 0;     /* whoever asked has been and gone */
    }
}

/* ===================================================================== */
/* Interlocked atomics                                                   */
/* ===================================================================== */

LONG InterlockedIncrement(volatile LONG *p)        { return __atomic_add_fetch(p, 1, __ATOMIC_SEQ_CST); }
LONG InterlockedDecrement(volatile LONG *p)        { return __atomic_sub_fetch(p, 1, __ATOMIC_SEQ_CST); }
LONG InterlockedExchange(volatile LONG *p, LONG v) { return __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST); }
LONG InterlockedExchangeAdd(volatile LONG *p, LONG v) { return __atomic_fetch_add(p, v, __ATOMIC_SEQ_CST); }
LONG InterlockedAnd(volatile LONG *p, LONG v)      { return __atomic_fetch_and(p, v, __ATOMIC_SEQ_CST); }
LONG InterlockedOr(volatile LONG *p, LONG v)       { return __atomic_fetch_or(p, v, __ATOMIC_SEQ_CST); }

LONG InterlockedCompareExchange(volatile LONG *p, LONG xchg, LONG cmp)
{
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}

LONGLONG InterlockedCompareExchange64(volatile LONGLONG *p, LONGLONG xchg, LONGLONG cmp)
{
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}

PVOID InterlockedCompareExchangePointer(PVOID volatile *p, PVOID xchg, PVOID cmp)
{
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return cmp;
}

/* ===================================================================== */
/* Critical sections (recursive pthread mutex)                           */
/* ===================================================================== */

VOID InitializeCriticalSection(LPCRITICAL_SECTION cs)
{
    memset(cs, 0, sizeof(*cs));
    pthread_mutex_t *m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
    cs->LockSemaphore = m;
}

/* A CRITICAL_SECTION used before InitializeCriticalSection (a zeroed
 * static one) gets its mutex on first use. Two threads arriving at once
 * each made one and the second store won: the first thread then held a
 * mutex nobody else would ever take, and both ran inside the section
 * (Xrecomp cb1887b8, MIT). Published once, under a lock, as for SRWLOCK. */
static pthread_mutex_t *cs_lazy(LPCRITICAL_SECTION cs)
{
    pthread_mutex_t *m = __atomic_load_n((pthread_mutex_t **)&cs->LockSemaphore,
                                         __ATOMIC_ACQUIRE);
    if (!m) {
        static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutexattr_t attr;
        pthread_mutex_lock(&init_lock);
        m = (pthread_mutex_t *)cs->LockSemaphore;
        if (!m) {
            m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
            pthread_mutexattr_init(&attr);
            pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
            pthread_mutex_init(m, &attr);
            pthread_mutexattr_destroy(&attr);
            __atomic_store_n((pthread_mutex_t **)&cs->LockSemaphore, m, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&init_lock);
    }
    return m;
}

VOID InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD spin)
{
    InitializeCriticalSection(cs);
    cs->SpinCount = spin;
}

VOID EnterCriticalSection(LPCRITICAL_SECTION cs)
{
    pthread_mutex_t *m = cs_lazy(cs);
    if (pthread_mutex_trylock(m) != 0) {
        /* Its owner may need the guest CPU to get as far as leaving. */
        int blocked = gc_block();
        pthread_mutex_lock(m);
        gc_unblock(blocked);
    }
    cs->RecursionCount++;
}

VOID LeaveCriticalSection(LPCRITICAL_SECTION cs)
{
    if (!cs->LockSemaphore) return;
    cs->RecursionCount--;
    pthread_mutex_unlock((pthread_mutex_t *)cs->LockSemaphore);
}

BOOL TryEnterCriticalSection(LPCRITICAL_SECTION cs)
{
    if (pthread_mutex_trylock(cs_lazy(cs)) == 0) {
        cs->RecursionCount++;
        return TRUE;
    }
    return FALSE;
}

VOID DeleteCriticalSection(LPCRITICAL_SECTION cs)
{
    if (cs->LockSemaphore) {
        pthread_mutex_destroy((pthread_mutex_t *)cs->LockSemaphore);
        free(cs->LockSemaphore);
        cs->LockSemaphore = NULL;
    }
}

/* ===================================================================== */
/* Slim reader/writer locks                                              */
/* ===================================================================== */

/* An SRWLOCK is usable straight from SRWLOCK_INIT, so the pthread_rwlock_t
 * behind it has to appear on first use. Unlike the condition variables below
 * -- whose lazy init is covered by the caller holding the paired CRITICAL
 * SECTION -- an SRWLOCK is by definition taken from several threads at once
 * with nothing else held, so first use genuinely races. Serialise just that:
 * once Ptr is published, every acquire is a plain atomic load. */
static pthread_rwlock_t *srw_lazy_init(PSRWLOCK lock)
{
    pthread_rwlock_t *rw = __atomic_load_n((pthread_rwlock_t **)&lock->Ptr,
                                           __ATOMIC_ACQUIRE);
    if (!rw) {
        static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&init_lock);
        rw = (pthread_rwlock_t *)lock->Ptr;
        if (!rw) {
            rw = (pthread_rwlock_t *)malloc(sizeof(*rw));
            pthread_rwlock_init(rw, NULL);
            __atomic_store_n((pthread_rwlock_t **)&lock->Ptr, rw, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&init_lock);
    }
    return rw;
}

VOID InitializeSRWLock(PSRWLOCK lock)
{
    lock->Ptr = NULL;
    srw_lazy_init(lock);
}

/* A contended acquire gives the guest CPU up, as EnterCriticalSection does:
 * the holder may be a guest thread waiting for it (the heap lock, taken from
 * kernel calls on every guest thread). Not in dc00f70, whose runtime took
 * no SRW lock from a guest thread. */
VOID AcquireSRWLockShared(PSRWLOCK lock)
{
    pthread_rwlock_t *rw = srw_lazy_init(lock);
    if (pthread_rwlock_tryrdlock(rw) != 0) {
        int blocked = gc_block();
        pthread_rwlock_rdlock(rw);
        gc_unblock(blocked);
    }
}
VOID ReleaseSRWLockShared(PSRWLOCK lock)     { pthread_rwlock_unlock(srw_lazy_init(lock)); }
VOID AcquireSRWLockExclusive(PSRWLOCK lock)
{
    pthread_rwlock_t *rw = srw_lazy_init(lock);
    if (pthread_rwlock_trywrlock(rw) != 0) {
        int blocked = gc_block();
        pthread_rwlock_wrlock(rw);
        gc_unblock(blocked);
    }
}
VOID ReleaseSRWLockExclusive(PSRWLOCK lock)  { pthread_rwlock_unlock(srw_lazy_init(lock)); }

/* ===================================================================== */
/* One-time initialisation                                               */
/* ===================================================================== */

/* Win32 semantics: the callback runs at most once for a given INIT_ONCE, and
 * a callback returning FALSE leaves it un-run so a later call retries. Ptr
 * doubles as the "done" flag. One global mutex covers every INIT_ONCE --
 * initialisation is rare, and the fast path never touches it. */
BOOL InitOnceExecuteOnce(PINIT_ONCE once, PINIT_ONCE_FN fn, PVOID param, PVOID *context)
{
    static pthread_mutex_t once_lock = PTHREAD_MUTEX_INITIALIZER;

    if (__atomic_load_n(&once->Ptr, __ATOMIC_ACQUIRE))
        return TRUE;

    if (pthread_mutex_trylock(&once_lock) != 0) {
        /* The callback running may need the guest CPU to finish. */
        int blocked = gc_block();
        pthread_mutex_lock(&once_lock);
        gc_unblock(blocked);
    }
    BOOL ok = TRUE;
    if (!once->Ptr) {
        ok = fn(once, param, context);
        if (ok)
            __atomic_store_n(&once->Ptr, (PVOID)1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&once_lock);
    return ok;
}

/* ===================================================================== */
/* Condition variables (paired with a CRITICAL_SECTION)                  */
/* ===================================================================== */

/* Forward decl; the definition lives further down with the wait helpers. */
static void deadline_from_ms(DWORD ms, struct timespec *ts);

/* A CONDITION_VARIABLE_INIT one is made on first use, published once:
 * a waker does not hold the paired lock, so a wake and a sleep arriving
 * together each made their own and the wake was lost (cb1887b8). */
static void cv_lazy_init(PCONDITION_VARIABLE cv)
{
    if (!__atomic_load_n((pthread_cond_t **)&cv->Ptr, __ATOMIC_ACQUIRE)) {
        static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&init_lock);
        if (!cv->Ptr) {
            pthread_cond_t *c = (pthread_cond_t *)malloc(sizeof(pthread_cond_t));
            w32_cond_init(c);
            __atomic_store_n((pthread_cond_t **)&cv->Ptr, c, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&init_lock);
    }
}

VOID InitializeConditionVariable(PCONDITION_VARIABLE cv)
{
    cv->Ptr = NULL;
    cv_lazy_init(cv);
}

BOOL SleepConditionVariableCS(PCONDITION_VARIABLE cv, PCRITICAL_SECTION cs, DWORD ms)
{
    cv_lazy_init(cv);
    pthread_cond_t  *c = (pthread_cond_t  *)cv->Ptr;
    pthread_mutex_t *m = cs_lazy(cs);
    int blocked = gc_block();
    if (ms == INFINITE) {
        pthread_cond_wait(c, m);
        gc_unblock(blocked);
        return TRUE;
    }
    struct timespec ts;
    deadline_from_ms(ms, &ts);
    int rc = pthread_cond_timedwait(c, m, &ts);
    gc_unblock(blocked);
    if (rc == ETIMEDOUT) { SetLastError(WAIT_TIMEOUT); return FALSE; }
    return TRUE;
}

VOID WakeConditionVariable(PCONDITION_VARIABLE cv)
{
    cv_lazy_init(cv);
    pthread_cond_signal((pthread_cond_t *)cv->Ptr);
}

VOID WakeAllConditionVariable(PCONDITION_VARIABLE cv)
{
    cv_lazy_init(cv);
    pthread_cond_broadcast((pthread_cond_t *)cv->Ptr);
}

/* ===================================================================== */
/* Waitable kernel objects                                               */
/* ===================================================================== */

typedef enum { K_EVENT, K_SEM, K_MUTEX, K_THREAD, K_TIMER, K_HEAP,
               K_FILEMAP, K_FILE, K_WAITABLE_TIMER } w32_kind;

#define W32_MAX_APC 16

typedef struct w32_object {
    w32_kind        kind;
    LONG            refcount;
    pthread_mutex_t lock;
    pthread_cond_t  cond;

    /* event */
    int             signaled;
    int             manual_reset;
    DWORD           taker;          /* the thread whose wait took it last */
    unsigned        set_gen;        /* SetEvent/PulseEvent count (see PulseEvent) */
    int             waiters;        /* threads blocked in wait_single on it */

    /* semaphore */
    long            sem_count;
    long            sem_max;

    /* mutex */
    DWORD           mtx_owner;
    int             mtx_recursion;

    /* thread */
    /* CreateThread starts it detached: the host thread's stack goes when the
     * thread ends, as on the console, while this object and its exit code
     * last as long as a handle is open. So once ->exited is set, ->thread may
     * name no thread, or a newer one given the same stack: another thread uses
     * it only under ->lock, with ->exited clear. */
    pthread_t       thread;
    DWORD           tid;
    int             exited;
    DWORD           exit_code;
    int             suspend_count;
    pthread_cond_t  gate;
    LPTHREAD_START_ROUTINE start;
    LPVOID          start_param;
    int             priority;
    /* The host scheduling class asked for by w32_thread_host_class (zero:
     * none asked; else class + 1) and the one the host thread has (class
     * + 1, zero: as created), and its kernel id once it runs (0 before:
     * the trampoline applies what was asked). Under ->lock. */
    int             host_want;
    int             host_have;
    long            ktid;
    int             host_told;     /* a refused raise was logged */
    PAPCFUNC        apc_func[W32_MAX_APC];
    ULONG_PTR       apc_data[W32_MAX_APC];
    int             apc_count;

    /* timer-queue timer */
    int             timer_cancel;
    DWORD           timer_due;
    DWORD           timer_period;
    WAITORTIMERCALLBACK timer_cb;
    PVOID           timer_param;

    /* waitable timer */
    int             waitable_manual_reset;
    struct timespec waitable_due_time;
    int             waitable_triggered;
    int             waitable_armed;
    LONG            waitable_period_ms;   /* 0: one-shot */

    /* file mapping / fd-backed file handle */
    int             fd;
    SIZE_T          map_size;
    char           *file_path;
    dev_t           fd_dev;           /* what fd was opened on (BO-221) */
    ino_t           fd_ino;
    int             fd_told;
    /* NT delete on close (FileDispositionInformation): the file goes when
     * its last handle closes, and until then the mark can be taken back.
     * Kept on every open handle of the file (same fd_dev/fd_ino), so the
     * mark is the file's, as on NT. See w32_handle_set_delete. */
    int             delete_pending;
} w32_object;

/* pseudo handles for "current thread"/"current process" */
#define PSEUDO_CURRENT_PROCESS ((HANDLE)(LONG_PTR)-1)
#define PSEUDO_CURRENT_THREAD  ((HANDLE)(LONG_PTR)-2)
#define STILL_ACTIVE 259u

static __thread w32_object *t_self_obj = NULL;
static __thread DWORD       t_tid      = 0;
static volatile LONG        s_next_tid = 1000;

DWORD GetCurrentThreadId(void)
{
    if (t_tid == 0)
        t_tid = (DWORD)InterlockedIncrement(&s_next_tid);
    return t_tid;
}

DWORD GetCurrentProcessId(void) { return (DWORD)getpid(); }
HANDLE GetCurrentThread(void)   { return t_self_obj ? (HANDLE)t_self_obj : PSEUDO_CURRENT_THREAD; }
HANDLE GetCurrentProcess(void)  { return PSEUDO_CURRENT_PROCESS; }

static w32_object *obj_alloc(w32_kind kind)
{
    w32_object *o = (w32_object *)calloc(1, sizeof(w32_object));
    o->kind     = kind;
    o->refcount = 1;
    pthread_mutex_init(&o->lock, NULL);
    w32_cond_init(&o->cond);
    w32_cond_init(&o->gate);
    return o;
}

/* ---- host descriptor ownership (BO-221) ---------------------------------
 *
 * A file handle's descriptor must stay the file it was opened on until the
 * handle closes it. Something else closing that number (a double close,
 * a close of a stale number) lets the next open take it, and the handle
 * then reads another file: the bank loader that read the end of a file it
 * had just opened. Checked here, cheaply: each handle notes its file's
 * device and inode, a table names the handle that owns each descriptor
 * number, and a read, a seek and the close compare. A mismatch is logged
 * once per handle with a backtrace; an open that is handed a number a live
 * handle still owns is logged as REUSED. RECOMP_FD_TRACE=1 also logs every
 * open and close of a handle's descriptor. */
#if defined(__APPLE__) || defined(__GLIBC__)
#include <execinfo.h>
#define FD_HAVE_BT 1
#endif
#define FD_OWN_MAX 4096
static w32_object *s_fd_owner[FD_OWN_MAX];
static pthread_mutex_t s_fd_mu = PTHREAD_MUTEX_INITIALIZER;
static int s_fd_trace = -1;

int w32_fd_trace_on(void)
{
    if (s_fd_trace < 0) {
        const char *v = getenv("RECOMP_FD_TRACE");
        s_fd_trace = v && *v && *v != '0';
    }
    return s_fd_trace;
}

static void fd_now_names(int fd, char *out, size_t n)
{
    out[0] = 0;
#if defined(__APPLE__)
    char buf[PATH_MAX];
    if (fcntl(fd, F_GETPATH, buf) == 0) snprintf(out, n, "%s", buf);
    else snprintf(out, n, "(fcntl: %s)", strerror(errno));
#else
    char link[64];
    ssize_t k;
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    k = readlink(link, out, n - 1);
    if (k >= 0) out[k] = 0; else snprintf(out, n, "(readlink: %s)", strerror(errno));
#endif
}

static void fd_backtrace(void)
{
#ifdef FD_HAVE_BT
    void *f[24];
    int n = backtrace(f, 24);
    backtrace_symbols_fd(f, n, 2);
#endif
}

/* fd still names the file it was opened on? 1 yes, 0 no (and said so). */
static int fd_matches(w32_object *o, const char *where)
{
    struct stat st;
    char now[1024];
    if (o->fd < 0 || (!o->fd_dev && !o->fd_ino))
        return 1;
    if (fstat(o->fd, &st) == 0 && st.st_dev == o->fd_dev && st.st_ino == o->fd_ino)
        return 1;
    if (!o->fd_told) {
        o->fd_told = 1;
        fd_now_names(o->fd, now, sizeof now);
        fprintf(stderr, "  [FD] MISMATCH at %s: obj %p fd %d was %s, now %s\n",
                where, (void *)o, o->fd, o->file_path ? o->file_path : "?", now);
        fd_backtrace();
    }
    return 0;
}

/* A descriptor some other code just got: no live handle may still own it. */
void w32_fd_note_foreign(int fd, const char *who)
{
    w32_object *o;
    if (fd < 0 || fd >= FD_OWN_MAX)
        return;
    pthread_mutex_lock(&s_fd_mu);
    o = s_fd_owner[fd];
    pthread_mutex_unlock(&s_fd_mu);
    if (o) {
        fprintf(stderr, "  [FD] STOLEN: %s got fd %d, still owned by obj %p (%s)\n",
                who, fd, (void *)o, o->file_path ? o->file_path : "?");
        fd_backtrace();
    } else if (w32_fd_trace_on()) {
        fprintf(stderr, "  [FD] foreign %s fd %d\n", who, fd);
    }
}

int w32_handle_check(HANDLE h, const char *where)
{
    w32_object *o = (w32_object *)h;
    if (!h || (uintptr_t)h < 0x10000u || o->kind != K_FILE)
        return 1;
    return fd_matches(o, where);
}

static void fd_own(w32_object *o)
{
    struct stat st;
    w32_object *prev = NULL;
    if (fstat(o->fd, &st) == 0) { o->fd_dev = st.st_dev; o->fd_ino = st.st_ino; }
    if (o->fd >= 0 && o->fd < FD_OWN_MAX) {
        pthread_mutex_lock(&s_fd_mu);
        prev = s_fd_owner[o->fd];
        s_fd_owner[o->fd] = o;
        pthread_mutex_unlock(&s_fd_mu);
    }
    if (prev && prev != o) {
        fprintf(stderr, "  [FD] REUSED: fd %d opened for %s (obj %p) is still owned by obj %p (%s): "
                "closed behind its owner's back\n", o->fd, o->file_path ? o->file_path : "?",
                (void *)o, (void *)prev, prev->file_path ? prev->file_path : "?");
        fd_backtrace();
    }
    if (w32_fd_trace_on())
        fprintf(stderr, "  [FD] open fd %d obj %p %s\n", o->fd, (void *)o, o->file_path ? o->file_path : "?");
}

static void fd_disown(w32_object *o)
{
    fd_matches(o, "close");
    if (o->fd >= 0 && o->fd < FD_OWN_MAX) {
        pthread_mutex_lock(&s_fd_mu);
        if (s_fd_owner[o->fd] == o) s_fd_owner[o->fd] = NULL;
        pthread_mutex_unlock(&s_fd_mu);
    }
    if (w32_fd_trace_on())
        fprintf(stderr, "  [FD] close fd %d obj %p %s\n", o->fd, (void *)o, o->file_path ? o->file_path : "?");
}

static void obj_release(w32_object *o)
{
    LONG left = InterlockedDecrement(&o->refcount);
    if (left < 0) {
        fprintf(stderr, "  [FD] RELEASE of a dead object %p (refcount %ld, kind %d)\n",
                (void *)o, (long)left, (int)o->kind);
        fd_backtrace();
    }
    if (left > 0)
        return;
    if (o->kind == K_FILE) {
        int del = 0;
        fd_disown(o);
        if (o->delete_pending) {
            /* Another handle on the same file still open: the file stays,
             * delete-pending, until that one closes. A handle opened after
             * the mark takes it over too (NT would have refused the open). */
            int i, other = 0;
            del = 1;
            if (o->fd_dev || o->fd_ino) {
                pthread_mutex_lock(&s_fd_mu);
                for (i = 0; i < FD_OWN_MAX; i++) {
                    w32_object *p = s_fd_owner[i];
                    if (p && p != o && p->kind == K_FILE
                        && p->fd_dev == o->fd_dev && p->fd_ino == o->fd_ino) {
                        p->delete_pending = 1;
                        other = 1;
                    }
                }
                pthread_mutex_unlock(&s_fd_mu);
            }
            if (other)
                del = 0;
        }
        if (o->fd >= 0) close(o->fd);
        if (del && o->file_path) {
            /* Only the file this handle was opened on: if the name has since
             * been given to another file, that one stays. */
            struct stat st;
            if (stat(o->file_path, &st) == 0
                && (!(o->fd_dev || o->fd_ino)
                    || (st.st_dev == o->fd_dev && st.st_ino == o->fd_ino))) {
                /* A directory's mark removes the directory: unlink()
                 * refuses one (MisterAlex95/Xrecomp f6775f90, MIT). */
                if (S_ISDIR(st.st_mode))
                    rmdir(o->file_path);
                else
                    unlink(o->file_path);
            }
        }
        free(o->file_path);
    } else if (o->kind == K_FILEMAP) {
        if (o->fd >= 0) close(o->fd);
    } else if (o->kind == K_WAITABLE_TIMER) {
        /* Waitable timers: no special cleanup needed */
    }
    pthread_mutex_destroy(&o->lock);
    pthread_cond_destroy(&o->cond);
    pthread_cond_destroy(&o->gate);
    o->refcount = -1000;               /* BO-221 trace: a release after this says so */
    free(o);
}

/* ---- fd-backed file handle (for the file-I/O HLE) -------------------- */
HANDLE w32_open_handle(int fd, const char *host_path)
{
    w32_object *o = obj_alloc(K_FILE);
    o->fd        = fd;
    o->file_path = host_path ? strdup(host_path) : NULL;
    fd_own(o);
    return (HANDLE)o;
}

/* Whether h can be an object of this shim at all. The file calls below read
 * h as a w32_object, and a title can hand them a value that is none: the
 * pseudo-handles (-1, -2), which the bridge sign-extends from the guest's
 * 32-bit ones, or a small synthetic value. Burnout 3's stream thread reads
 * through a stream whose handle its close method has just set to -1
 * (INVALID_HANDLE_VALUE): on the console NtReadFile fails and the title
 * takes its error path; here the read dereferenced address -1 (BO-218). */
static int w32_maybe_object(HANDLE h)
{
    return h && h != PSEUDO_CURRENT_PROCESS && h != PSEUDO_CURRENT_THREAD
        && (uintptr_t)h >= 0x10000u;
}

int w32_handle_fd(HANDLE h)
{
    w32_object *o = (w32_object *)h;
    return (w32_maybe_object(h) && o->kind == K_FILE) ? o->fd : -1;
}

const char *w32_handle_path(HANDLE h)
{
    w32_object *o = (w32_object *)h;
    return (w32_maybe_object(h) && o->kind == K_FILE) ? o->file_path : NULL;
}

int w32_handle_set_delete(HANDLE h, int on)
{
    w32_object *o = (w32_object *)h;
    int i;

    if (!w32_maybe_object(h) || o->kind != K_FILE)
        return -1;
    pthread_mutex_lock(&s_fd_mu);
    o->delete_pending = on ? 1 : 0;
    if (o->fd_dev || o->fd_ino)
        for (i = 0; i < FD_OWN_MAX; i++) {
            w32_object *p = s_fd_owner[i];
            if (p && p != o && p->kind == K_FILE
                && p->fd_dev == o->fd_dev && p->fd_ino == o->fd_ino)
                p->delete_pending = o->delete_pending;
        }
    pthread_mutex_unlock(&s_fd_mu);
    return 0;
}

void w32_handle_set_path(HANDLE h, const char *host_path)
{
    w32_object *o = (w32_object *)h;
    char *old;

    if (!w32_maybe_object(h) || o->kind != K_FILE)
        return;
    old = o->file_path;
    o->file_path = host_path ? strdup(host_path) : NULL;
    free(old);
}

#define W32_FD_LIMIT_CAP 65536

/* Raise the soft open-file limit to the hard one, at most W32_FD_LIMIT_CAP.
 *
 * A title may keep a file open for every entry of its Z: cache, as the
 * console's kernel has no per-process limit: one title keeps 363 open for
 * a full cache. macOS gives an app launched from Finder a soft limit of
 * 256, so that title's first boot failed its 247th open (EMFILE). There the
 * hard limit is usually RLIM_INFINITY, which setrlimit may refuse for
 * RLIMIT_NOFILE and which the kernel caps at kern.maxfilesperproc anyway, so
 * the target is that, then OPEN_MAX if even that is refused. Linux hard
 * limits from systemd run from 524288 to about 2^30 in containers, and the
 * raised limit reaches every child too, where select() (FD_SETSIZE) and fd
 * sweeps up to the limit break or crawl. A title needs a few hundred, so the
 * target is capped. Returns 1 when the limit changed, 0 when it was already
 * there, -1 on failure; *after is the limit in force, read back. */
int w32_raise_fd_limit(unsigned long long *before, unsigned long long *after)
{
    struct rlimit rl;
    rlim_t was, want;

    /* 0 until read, so a failed getrlimit is told apart from a limit. */
    if (before) *before = 0;
    if (after)  *after  = 0;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        return -1;
    was = rl.rlim_cur;
    if (before) *before = (unsigned long long)was;
    if (after)  *after  = (unsigned long long)was;
    want = rl.rlim_max;
    if (want == RLIM_INFINITY || want > W32_FD_LIMIT_CAP)
        want = W32_FD_LIMIT_CAP;
#if defined(__APPLE__)
    {
        int per_proc = 0;
        size_t len = sizeof per_proc;
        if (sysctlbyname("kern.maxfilesperproc", &per_proc, &len, NULL, 0) == 0
                && per_proc > 0 && (rlim_t)per_proc < want)
            want = (rlim_t)per_proc;
    }
#endif
    if (want <= was)
        return 0;
    rl.rlim_cur = want;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
#if defined(__APPLE__)
        rl.rlim_cur = OPEN_MAX < rl.rlim_max ? OPEN_MAX : rl.rlim_max;
        if (rl.rlim_cur <= was || setrlimit(RLIMIT_NOFILE, &rl) != 0)
            return -1;
#else
        return -1;
#endif
    }
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        return -1;
    if (after) *after = (unsigned long long)rl.rlim_cur;
    return rl.rlim_cur > was ? 1 : -1;
}

BOOL CloseHandle(HANDLE h)
{
    if (!h || h == PSEUDO_CURRENT_THREAD || h == PSEUDO_CURRENT_PROCESS ||
        h == INVALID_HANDLE_VALUE)
        return TRUE;
    obj_release((w32_object *)h);
    return TRUE;
}

/* The calling thread's object, made on first need for a thread this shim
 * did not create (the process's main thread, a library's thread). Without
 * one, duplicating the current-thread pseudo handle copied the pseudo
 * handle itself, which names whoever uses it: the main thread's
 * "own handle", passed to another thread, named that other thread -- an APC
 * queued to it, a priority or an affinity set through it, went to the
 * wrong thread (Xrecomp 0e95bd99, MIT). Kept for the thread's life: such a
 * thread does not end through this shim. */
static w32_object *self_thread_object(void)
{
    w32_object *o = t_self_obj;
    if (o)
        return o;
    o = obj_alloc(K_THREAD);
    o->tid    = GetCurrentThreadId();
    o->thread = pthread_self();
#if defined(__linux__)
    o->ktid   = (long)syscall(SYS_gettid);
#endif
    t_self_obj = o;
    return o;
}

BOOL DuplicateHandle(HANDLE srcProc, HANDLE src, HANDLE dstProc, PHANDLE dst,
                     DWORD access, BOOL inherit, DWORD options)
{
    (void)srcProc; (void)dstProc; (void)access; (void)inherit;
    if (!dst) return FALSE;
    if (src == PSEUDO_CURRENT_THREAD)  src = self_thread_object();
    if (src == PSEUDO_CURRENT_PROCESS) { *dst = src; return TRUE; }
    if (src == PSEUDO_CURRENT_THREAD || !src) { *dst = src; return TRUE; }
    w32_object *o = (w32_object *)src;
    InterlockedIncrement(&o->refcount);
    *dst = src;
    if (options & DUPLICATE_CLOSE_SOURCE)
        obj_release(o);
    return TRUE;
}

/* ---- deadline helper -------------------------------------------------- */
static void deadline_from_ms(DWORD ms, struct timespec *ts)
{
    clock_gettime(W32_CLOCK, ts);
    ts->tv_sec  += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

/* Run any pending user-APCs for the calling thread. Returns count run. */
static int drain_apcs(void)
{
    w32_object *o = t_self_obj;
    int run = 0;
    if (!o) return 0;
    pthread_mutex_lock(&o->lock);
    while (o->apc_count > 0) {
        PAPCFUNC  f = o->apc_func[0];
        ULONG_PTR d = o->apc_data[0];
        memmove(o->apc_func, o->apc_func + 1, sizeof(PAPCFUNC) * (o->apc_count - 1));
        memmove(o->apc_data, o->apc_data + 1, sizeof(ULONG_PTR) * (o->apc_count - 1));
        o->apc_count--;
        pthread_mutex_unlock(&o->lock);
        f(d);
        run++;
        pthread_mutex_lock(&o->lock);
    }
    pthread_mutex_unlock(&o->lock);
    return run;
}

static int timespec_before(const struct timespec *a, const struct timespec *b)
{
    return a->tv_sec != b->tv_sec ? a->tv_sec < b->tv_sec : a->tv_nsec < b->tv_nsec;
}

/* Signalled once the due time passes; latched, so a manual-reset timer stays
 * signalled until it is set or cancelled again. Caller holds o->lock. */
static int waitable_due(w32_object *o)
{
    struct timespec now;
    if (o->waitable_triggered) return 1;
    if (!o->waitable_armed) return 0;
    clock_gettime(W32_CLOCK, &now);
    if (timespec_before(&now, &o->waitable_due_time)) return 0;
    o->waitable_triggered = 1;
    /* Periodic: the next due time, past now. Ticks missed while nobody
     * waited are not queued up, as on Win32 and NT: the timer is just
     * signalled. */
    if (o->waitable_period_ms > 0) {
        long long step = (long long)o->waitable_period_ms * 1000000LL;
        do {
            long long ns = o->waitable_due_time.tv_nsec + step;
            o->waitable_due_time.tv_sec  += (time_t)(ns / 1000000000LL);
            o->waitable_due_time.tv_nsec  = (long)(ns % 1000000000LL);
        } while (!timespec_before(&now, &o->waitable_due_time));
    }
    return 1;
}

/*
 * Wait on a single object. The object lock must NOT be held.
 * Returns WAIT_OBJECT_0 / WAIT_TIMEOUT.
 */
static DWORD wait_single(w32_object *o, DWORD ms)
{
    struct timespec ts;
    int timed = (ms != INFINITE);
    if (timed) deadline_from_ms(ms, &ts);

    pthread_mutex_lock(&o->lock);
    DWORD result = WAIT_OBJECT_0;
    int blocked = 0, counted = 0;
    unsigned gen0 = o->set_gen;

    for (;;) {
        int ready = 0;
        switch (o->kind) {
        case K_EVENT:
            /* A manual-reset event set (or pulsed) since this wait began
             * satisfies it even if it was reset before this thread ran. */
            ready = o->signaled || (o->manual_reset && o->set_gen != gen0);
            break;
        case K_THREAD: ready = o->exited;   break;
        case K_SEM:    ready = (o->sem_count > 0); break;
        case K_MUTEX:
            ready = (o->mtx_owner == 0 || o->mtx_owner == GetCurrentThreadId());
            break;
        case K_WAITABLE_TIMER: ready = waitable_due(o); break;
        default:       ready = 1; break;
        }
        if (ready) break;
        if (timed && ms == 0) { result = WAIT_TIMEOUT; break; }
        if (!blocked) blocked = gc_block();
        if (!counted) { counted = 1; o->waiters++; }

        /* An armed timer has its own deadline. Waiting on the caller's alone
         * would sleep straight past the due time, so take whichever comes
         * first and re-test. */
        struct timespec until = ts;
        int bounded = timed;
        if (o->kind == K_WAITABLE_TIMER && o->waitable_armed &&
            (!timed || timespec_before(&o->waitable_due_time, &ts))) {
            until = o->waitable_due_time;
            bounded = 1;
        }
        int rc = bounded ? pthread_cond_timedwait(&o->cond, &o->lock, &until)
                         : pthread_cond_wait(&o->cond, &o->lock);
        if (rc == ETIMEDOUT && timed && !timespec_before(&until, &ts)) {
            result = WAIT_TIMEOUT; break;
        }
    }

    if (counted) o->waiters--;
    if (result == WAIT_OBJECT_0) {
        switch (o->kind) {
        case K_EVENT: if (!o->manual_reset) o->signaled = 0; o->taker = GetCurrentThreadId(); break;
        case K_WAITABLE_TIMER:
            /* Auto-reset: this wait took the signal; a periodic timer stays
             * armed for its next tick. */
            if (!o->waitable_manual_reset) {
                o->waitable_triggered = 0;
                if (o->waitable_period_ms <= 0) o->waitable_armed = 0;
            }
            break;
        case K_SEM:   o->sem_count--; break;
        case K_MUTEX: o->mtx_owner = GetCurrentThreadId(); o->mtx_recursion++; break;
        default: break;
        }
    }
    pthread_mutex_unlock(&o->lock);
    /* Taken back with the object's lock dropped: the thread that holds the
     * guest CPU may be about to signal this very object. */
    gc_unblock(blocked);
    return result;
}

DWORD WaitForSingleObject(HANDLE h, DWORD ms)
{
    if (!h || h == PSEUDO_CURRENT_THREAD || h == PSEUDO_CURRENT_PROCESS)
        return WAIT_OBJECT_0;
    return wait_single((w32_object *)h, ms);
}

DWORD WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL alertable)
{
    if (alertable && drain_apcs() > 0)
        return WAIT_IO_COMPLETION;
    return WaitForSingleObject(h, ms);
}

/*
 * WaitForMultipleObjects: polling implementation. Adequate for the light
 * multi-object waits the Xbox kernel HLE issues; not a high-throughput path.
 */
DWORD WaitForMultipleObjects(DWORD count, const HANDLE *handles, BOOL waitAll, DWORD ms)
{
    return WaitForMultipleObjectsEx(count, handles, waitAll, ms, FALSE);
}

/* A manual-reset event's set count, or 0 for anything else. */
static int manual_event_gen(HANDLE h, unsigned *gen)
{
    w32_object *o = (w32_object *)h;
    int manual;
    if (!h || h == PSEUDO_CURRENT_THREAD || h == PSEUDO_CURRENT_PROCESS)
        return 0;
    if (o->kind != K_EVENT) return 0;
    pthread_mutex_lock(&o->lock);
    manual = o->manual_reset;
    *gen = o->set_gen;
    pthread_mutex_unlock(&o->lock);
    return manual;
}

/* Wait-all, one pass: every object signalled at once, or none taken.
 * Taking them one by one (a zero wait each) consumed an auto-reset event
 * or a semaphore unit whenever another object of the set was not ready
 * yet: the wait went on, and the signal was gone for everyone else
 * (Xrecomp 260e709d, MIT; sweep L201). Locks every distinct object in
 * address order, tests all, then takes all. 1 if it took them. */
static int wait_all_once(DWORD count, const HANDLE *handles)
{
    w32_object *o[64];
    DWORD n = 0, i, j;
    int all = 1;

    for (i = 0; i < count && i < 64; i++) {
        w32_object *x = (w32_object *)handles[i];
        if (!x || handles[i] == PSEUDO_CURRENT_THREAD || handles[i] == PSEUDO_CURRENT_PROCESS)
            continue;                       /* as WaitForSingleObject: ready */
        for (j = 0; j < n && o[j] != x; j++) { }
        if (j == n)
            o[n++] = x;
    }
    for (i = 1; i < n; i++)                 /* address order: no lock cycle */
        for (j = i; j > 0 && (uintptr_t)o[j - 1] > (uintptr_t)o[j]; j--) {
            w32_object *t = o[j]; o[j] = o[j - 1]; o[j - 1] = t;
        }
    for (i = 0; i < n; i++)
        pthread_mutex_lock(&o[i]->lock);
    for (i = 0; i < n && all; i++) {
        w32_object *x = o[i];
        switch (x->kind) {
        case K_EVENT:  all = x->signaled; break;
        case K_THREAD: all = x->exited; break;
        case K_SEM:    all = x->sem_count > 0; break;
        case K_MUTEX:  all = x->mtx_owner == 0 || x->mtx_owner == GetCurrentThreadId(); break;
        case K_WAITABLE_TIMER: all = waitable_due(x); break;
        default:       break;
        }
    }
    if (all) {
        for (i = 0; i < n; i++) {
            w32_object *x = o[i];
            switch (x->kind) {
            case K_EVENT:
                if (!x->manual_reset) x->signaled = 0;
                x->taker = GetCurrentThreadId();
                break;
            case K_WAITABLE_TIMER:
                if (!x->waitable_manual_reset) {
                    x->waitable_triggered = 0;
                    if (x->waitable_period_ms <= 0) x->waitable_armed = 0;
                }
                break;
            case K_SEM:   x->sem_count--; break;
            case K_MUTEX: x->mtx_owner = GetCurrentThreadId(); x->mtx_recursion++; break;
            default: break;
            }
        }
    }
    for (i = n; i > 0; i--)
        pthread_mutex_unlock(&o[i - 1]->lock);
    return all;
}

DWORD WaitForMultipleObjectsEx(DWORD count, const HANDLE *handles, BOOL waitAll,
                               DWORD ms, BOOL alertable)
{
    struct timespec ts;
    int timed = (ms != INFINITE);
    /* Wait-any polls every millisecond, so a set and reset (or a pulse) of a
     * manual-reset event between two polls would be lost: its set count is
     * snapshot here, and a change satisfies the wait, as the set released
     * every waiter on Win32 and the NT kernel. Wait-all needs every object
     * signalled at once, so it goes by state alone. MAXIMUM_WAIT_OBJECTS. */
    unsigned gen0[64];
    int manual[64];
    DWORD snap = waitAll ? 0 : (count < 64 ? count : 64);
    if (timed) deadline_from_ms(ms, &ts);
    for (DWORD i = 0; i < snap; i++)
        manual[i] = manual_event_gen(handles[i], &gen0[i]);

    for (;;) {
        if (alertable && drain_apcs() > 0)
            return WAIT_IO_COMPLETION;

        if (waitAll) {
            if (wait_all_once(count, handles))
                return WAIT_OBJECT_0;
        } else {
            for (DWORD i = 0; i < count; i++) {
                unsigned gen;
                if (WaitForSingleObject(handles[i], 0) == WAIT_OBJECT_0)
                    return WAIT_OBJECT_0 + i;
                if (i < snap && manual[i] && manual_event_gen(handles[i], &gen)
                        && gen != gen0[i])
                    return WAIT_OBJECT_0 + i;
            }
        }

        if (timed) {
            struct timespec now;
            clock_gettime(W32_CLOCK, &now);
            if (now.tv_sec > ts.tv_sec ||
                (now.tv_sec == ts.tv_sec && now.tv_nsec >= ts.tv_nsec))
                return WAIT_TIMEOUT;
        }
        {
            int blocked = gc_block();
            usleep(1000);
            gc_unblock(blocked);
        }
    }
}

/* ===================================================================== */
/* Events                                                                */
/* ===================================================================== */

HANDLE CreateEventA(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, BOOL initialState, LPCSTR name)
{
    (void)sa; (void)name;
    w32_object *o = obj_alloc(K_EVENT);
    o->manual_reset = manualReset ? 1 : 0;
    o->signaled     = initialState ? 1 : 0;
    return (HANDLE)o;
}
HANDLE CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, BOOL initialState, LPCWSTR name)
{
    (void)name;
    return CreateEventA(sa, manualReset, initialState, NULL);
}

BOOL SetEvent(HANDLE h)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_EVENT) return FALSE;
    pthread_mutex_lock(&o->lock);
    o->signaled = 1;
    o->set_gen++;
    o->taker = 0;
    pthread_cond_broadcast(&o->cond);
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* Diagnostics: an event's state without taking it (-1: no event). */
int w32_event_peek(HANDLE h, DWORD *taker)
{
    w32_object *o = (w32_object *)h;
    int v;
    if (taker) *taker = 0;
    if (!o || o->kind != K_EVENT) return -1;
    pthread_mutex_lock(&o->lock);
    v = o->signaled;
    if (taker) *taker = o->taker;
    pthread_mutex_unlock(&o->lock);
    return v;
}

BOOL ResetEvent(HANDLE h)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_EVENT) return FALSE;
    pthread_mutex_lock(&o->lock);
    o->signaled = 0;
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* Win32 and the NT kernel (KePulseEvent) release the waiters there and
 * then: every waiter of a manual-reset event, one of an auto-reset event,
 * and leave it unsignalled. Setting, broadcasting and clearing under the
 * lock released no one: a waiter wakes from the condition variable only
 * later, read 0 and slept again. A manual-reset waiter now goes by the set
 * count it saw when it began (wait_single); an auto-reset event with a
 * thread blocked on it stays signalled for the first of them to take, which
 * clears it. (Set count from apexJCL/xboxrecomp fcee031, MIT.) */
BOOL PulseEvent(HANDLE h)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_EVENT) return FALSE;
    pthread_mutex_lock(&o->lock);
    o->set_gen++;
    o->taker = 0;
    if (o->manual_reset) {
        o->signaled = 0;
        pthread_cond_broadcast(&o->cond);
    } else if (o->waiters > 0) {
        /* Already signalled with a waiter blocked is a set its waiter has
         * yet to take: that stays theirs as well. */
        o->signaled = 1;
        pthread_cond_broadcast(&o->cond);
    } else {
        o->signaled = 0;
    }
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* ===================================================================== */
/* Semaphores                                                            */
/* ===================================================================== */

HANDLE CreateSemaphoreA(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCSTR name)
{
    (void)sa; (void)name;
    w32_object *o = obj_alloc(K_SEM);
    o->sem_count = initial;
    o->sem_max   = maximum;
    return (HANDLE)o;
}
HANDLE CreateSemaphoreW(LPSECURITY_ATTRIBUTES sa, LONG initial, LONG maximum, LPCWSTR name)
{
    (void)name;
    return CreateSemaphoreA(sa, initial, maximum, NULL);
}

BOOL ReleaseSemaphore(HANDLE h, LONG releaseCount, PLONG previousCount)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_SEM) return FALSE;
    pthread_mutex_lock(&o->lock);
    if (previousCount) *previousCount = (LONG)o->sem_count;
    o->sem_count += releaseCount;
    if (o->sem_max && o->sem_count > o->sem_max) o->sem_count = o->sem_max;
    pthread_cond_broadcast(&o->cond);
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* ===================================================================== */
/* Mutexes                                                               */
/* ===================================================================== */

HANDLE CreateMutexA(LPSECURITY_ATTRIBUTES sa, BOOL initialOwner, LPCSTR name)
{
    (void)sa; (void)name;
    w32_object *o = obj_alloc(K_MUTEX);
    if (initialOwner) { o->mtx_owner = GetCurrentThreadId(); o->mtx_recursion = 1; }
    return (HANDLE)o;
}
HANDLE CreateMutexW(LPSECURITY_ATTRIBUTES sa, BOOL initialOwner, LPCWSTR name)
{
    (void)name;
    return CreateMutexA(sa, initialOwner, NULL);
}

BOOL ReleaseMutex(HANDLE h)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_MUTEX) {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    pthread_mutex_lock(&o->lock);
    if (o->mtx_owner != GetCurrentThreadId()) {
        pthread_mutex_unlock(&o->lock);
        SetLastError(ERROR_NOT_OWNER);
        return FALSE;
    }
    if (--o->mtx_recursion <= 0) {
        o->mtx_owner = 0;
        o->mtx_recursion = 0;
        pthread_cond_broadcast(&o->cond);
    }
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* ===================================================================== */
/* Threads                                                               */
/* ===================================================================== */

/* Win32 gives a new thread the process's CPU mask; pthread_create copies
 * the creator's. A guest thread pinned to one core (xbox_GuestThreadPin)
 * would otherwise hand that core to every host thread it creates, the
 * kernel timer thread from KeSetTimer among them. The mask is taken once,
 * from the first thread to ask, before any pin. */
static DWORD_PTR s_process_mask;

static DWORD_PTR process_mask_capture(void)
{
    DWORD_PTR mask = 0;
    if (s_process_mask)
        return s_process_mask;
#if defined(__linux__)
    {
        cpu_set_t set;
        int i;
        if (sched_getaffinity(0, sizeof set, &set) == 0)
            for (i = 0; i < (int)(8 * sizeof mask) && i < CPU_SETSIZE; i++)
                if (CPU_ISSET(i, &set))
                    mask |= (DWORD_PTR)1 << i;
    }
#endif
    if (!mask) {
        long n = sysconf(_SC_NPROCESSORS_ONLN);
        if (n < 1) n = 1;
        if (n >= (long)(8 * sizeof mask)) n = (long)(8 * sizeof mask) - 1;
        mask = ((DWORD_PTR)1 << n) - 1;
    }
    s_process_mask = mask;
    return mask;
}

/* Each shim thread's alternate signal stack. The games' fault handlers are
 * installed with SA_ONSTACK, but only the main thread had a stack to run them
 * on: a guest thread whose own stack overflowed died without a report.
 * 256 KiB as the games give the main thread (trapped-MMIO device work runs on
 * it too), plus a guard page; mapped NORESERVE, so untouched pages cost
 * nothing. (Idea from sloppy-seconds/xboxrecomp 03f67b20, MIT.) */
#define W32_ALTSTACK_BYTES ((size_t)256 << 10)

static void *altstack_install(void)
{
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    uint8_t *m = (uint8_t *)mmap(NULL, W32_ALTSTACK_BYTES + page,
                                 PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                                 -1, 0);
    stack_t ss;
    if (m == (uint8_t *)MAP_FAILED)
        return NULL;
    mprotect(m, page, PROT_NONE);                 /* the stack grows down to it */
    memset(&ss, 0, sizeof ss);
    ss.ss_sp   = m + page;
    ss.ss_size = W32_ALTSTACK_BYTES;
    if (sigaltstack(&ss, NULL) != 0) {
        munmap(m, W32_ALTSTACK_BYTES + page);
        return NULL;
    }
    return m;
}

static void altstack_release(void *m)
{
    stack_t ss;
    if (!m)
        return;
    memset(&ss, 0, sizeof ss);
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);
    munmap(m, W32_ALTSTACK_BYTES + (size_t)sysconf(_SC_PAGESIZE));
}

static void host_class_apply_locked(w32_object *o);

static void *thread_trampoline(void *arg)
{
    w32_object *o = (w32_object *)arg;
    void *alt;
    t_self_obj = o;
    t_tid      = o->tid;

#if defined(__linux__)
    /* Its kernel id, for w32_thread_host_class; a class asked for before
     * it ran (a suspended thread's) is applied now. */
    pthread_mutex_lock(&o->lock);
    o->ktid = (long)syscall(SYS_gettid);
    host_class_apply_locked(o);
    pthread_mutex_unlock(&o->lock);
#endif

    alt = altstack_install();
    /* Released on return and on ExitThread's pthread_exit alike. */
    pthread_cleanup_push(altstack_release, alt);

#if defined(__linux__)
    /* The process mask, not the creator's: see process_mask_capture. */
    if (s_process_mask) {
        cpu_set_t set;
        int i;
        CPU_ZERO(&set);
        for (i = 0; i < (int)(8 * sizeof s_process_mask) && i < CPU_SETSIZE; i++)
            if (s_process_mask & ((DWORD_PTR)1 << i))
                CPU_SET(i, &set);
        pthread_setaffinity_np(pthread_self(), sizeof set, &set);
    }
#endif

    /* CREATE_SUSPENDED gate */
    pthread_mutex_lock(&o->lock);
    while (o->suspend_count > 0)
        pthread_cond_wait(&o->gate, &o->lock);
    pthread_mutex_unlock(&o->lock);

    DWORD rc = o->start ? o->start(o->start_param) : 0;
    gc_block();   /* a thread that ran guest code is leaving the guest CPU */

    pthread_mutex_lock(&o->lock);
    o->exit_code = rc;
    o->exited    = 1;
    o->signaled  = 1;
    pthread_cond_broadcast(&o->cond);
    pthread_mutex_unlock(&o->lock);

    obj_release(o);   /* drop the trampoline's reference */
    pthread_cleanup_pop(1);
    return NULL;
}

HANDLE CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stackSize,
                    LPTHREAD_START_ROUTINE start, LPVOID param,
                    DWORD flags, LPDWORD threadId)
{
    (void)sa;
    w32_object *o = obj_alloc(K_THREAD);
    o->start         = start;
    o->start_param   = param;
    o->tid           = (DWORD)InterlockedIncrement(&s_next_tid);
    o->suspend_count = (flags & CREATE_SUSPENDED) ? 1 : 0;
    o->refcount      = 2;   /* one for caller, one for the trampoline */

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    /* Joinable and never joined, every ended thread kept its stack mapped
     * until the process exited (8 MiB of address space and a mapping each).
     * Nothing joins: waits go by ->exited. (spriteice/xboxrecomp 703b5e8,
     * MIT.) */
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    /* Win32 takes stackSize as the initial commit; the reservation comes
     * from the executable, so a thread can grow well past it. The guest asks
     * for the Xbox default of 64 KiB, and lifted code, which calls natively
     * and goes deep, overflowed that at the first interrupt. Reserve at
     * least 16 MiB: Linux commits stack pages only as they are touched.
     * (BeyondTomrrow/xboxrecomp 62057cf1, MIT.) */
    {
        const SIZE_T reserve = (SIZE_T)16 << 20;
        pthread_attr_setstacksize(&attr, stackSize > reserve ? stackSize : reserve);
    }

    if (pthread_create(&o->thread, &attr, thread_trampoline, o) != 0) {
        pthread_attr_destroy(&attr);
        o->refcount = 1;
        obj_release(o);
        SetLastError(8 /* ERROR_NOT_ENOUGH_MEMORY */);
        return NULL;
    }
    pthread_attr_destroy(&attr);

    if (threadId) *threadId = o->tid;
    return (HANDLE)o;
}

VOID ExitThread(DWORD exitCode)
{
    w32_object *o = t_self_obj;
    gc_block();
    if (o) {
        pthread_mutex_lock(&o->lock);
        o->exit_code = exitCode;
        o->exited    = 1;
        o->signaled  = 1;
        pthread_cond_broadcast(&o->cond);
        pthread_mutex_unlock(&o->lock);
        obj_release(o);
    }
    pthread_exit(NULL);
}

BOOL GetExitCodeThread(HANDLE h, LPDWORD exitCode)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_THREAD || !exitCode) return FALSE;
    pthread_mutex_lock(&o->lock);
    *exitCode = o->exited ? o->exit_code : STILL_ACTIVE;
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

DWORD ResumeThread(HANDLE h)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_THREAD) return (DWORD)-1;
    pthread_mutex_lock(&o->lock);
    DWORD prev = (DWORD)o->suspend_count;
    if (o->suspend_count > 0 && --o->suspend_count == 0)
        pthread_cond_broadcast(&o->gate);
    pthread_mutex_unlock(&o->lock);
    return prev;
}

DWORD SuspendThread(HANDLE h)
{
    /* POSIX cannot stop another thread at an arbitrary point, so suspending
     * one only counts, for ResumeThread. A thread suspending *itself* is a
     * different matter: it is at a known point, and it parks on the same gate
     * CREATE_SUSPENDED uses until a ResumeThread brings the count to zero.
     * Worker pools idle that way; returning at once turned one title's into a
     * suspend/check spin of millions of calls a second. */
    if (h == PSEUDO_CURRENT_THREAD) h = GetCurrentThread();
    w32_object *o = (w32_object *)h;
    if (!o || o == (w32_object *)PSEUDO_CURRENT_THREAD || o->kind != K_THREAD)
        return (DWORD)-1;
    pthread_mutex_lock(&o->lock);
    DWORD prev = (DWORD)o->suspend_count;
    o->suspend_count++;
    if (o == t_self_obj) {
        int blocked = gc_block();
        while (o->suspend_count > 0)
            pthread_cond_wait(&o->gate, &o->lock);
        pthread_mutex_unlock(&o->lock);
        gc_unblock(blocked);
        return prev;
    }
    pthread_mutex_unlock(&o->lock);
    return prev;
}

BOOL TerminateThread(HANDLE h, DWORD exitCode)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_THREAD) return FALSE;
#if defined(__ANDROID__)
    /* No pthread_cancel in bionic: the thread is marked ended for its
     * waiters and left to run out. */
    fprintf(stderr, "[win32] TerminateThread: no thread cancellation on Android;"
                    " thread %lu keeps running\n", (unsigned long)o->tid);
#endif
    pthread_mutex_lock(&o->lock);
#if !defined(__ANDROID__)
    /* An ended thread's ->thread may name a newer one (see w32_object). */
    if (!o->exited) pthread_cancel(o->thread);
#endif
    o->exit_code = exitCode;
    o->exited    = 1;
    o->signaled  = 1;
    pthread_cond_broadcast(&o->cond);
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

BOOL SetThreadPriority(HANDLE h, int priority)
{
    w32_object *o = (h == PSEUDO_CURRENT_THREAD) ? t_self_obj : (w32_object *)h;
    if (o && o->kind == K_THREAD) o->priority = priority;
    if (t_gc && (h == PSEUDO_CURRENT_THREAD || (o && o == t_self_obj)))
        t_gc->urgent = priority >= THREAD_PRIORITY_TIME_CRITICAL;
    return TRUE;   /* real RT priorities need privileges; tracked only */
}

/* ---- guest priorities on the host scheduler (RECOMP_DEBUG=thread_prio) ----
 *
 * SetThreadPriority above only records the priority: raising one needs
 * privileges this process does not have. But every guest thread shares one
 * host core (xbox_GuestThreadPin), so under the host's fair scheduler a
 * low-priority guest thread that never blocks takes an equal share of the
 * guest core from the title's other threads, where on the console it runs
 * only while they all block. Maximum Chase's counting thread (priority -2,
 * `while (!flag) count++`) took 89-99.7% of the lifted-code samples in
 * stage 1 that way (ANTBOX.md, sweep 2026-12-13). Lowering needs no
 * privilege: class 2 is SCHED_IDLE (sched(7): runs only when nothing else
 * on its core is runnable, weight 3 against a normal thread's 1024), class 1
 * nice 10 (weight 110), class 0 the thread as created.
 *
 * Lowering is one-way without CAP_SYS_NICE: leaving SCHED_IDLE, or taking a
 * nice value back down, needs RLIMIT_NICE to allow nice 0 (20; Ubuntu's
 * default is 0). A thread that is raised again after that stays lowered;
 * the first such refusal per thread is logged and counted
 * (w32_thread_host_class_counts). The kernel layer asks only for guest
 * threads and only under RECOMP_DEBUG=thread_prio (kernel_thread.c).
 * Linux only: elsewhere it does nothing and returns 0. */
static volatile long s_host_class_set, s_host_class_stuck;

static void host_class_apply_locked(w32_object *o)
{
#if defined(__linux__)
    struct sched_param sp;
    int want, have, rc = 0;

    if (!o->host_want || !o->ktid || o->exited || o->host_want == o->host_have)
        return;
    want = o->host_want - 1;
    have = o->host_have ? o->host_have - 1 : 0;
    memset(&sp, 0, sizeof sp);
    if (want == 2) {
        rc = sched_setscheduler((pid_t)o->ktid, SCHED_IDLE, &sp);
    } else {
        if (have == 2)
            rc = sched_setscheduler((pid_t)o->ktid, SCHED_OTHER, &sp);
        if (rc == 0)
            rc = setpriority(PRIO_PROCESS, (id_t)o->ktid, want == 1 ? 10 : 0);
    }
    if (rc == 0) {
        o->host_have = want + 1;
        __atomic_add_fetch(&s_host_class_set, 1, __ATOMIC_RELAXED);
    } else if (want < have) {
        /* A raise the host refused: the thread stays where it is. */
        struct rlimit rl;
        long cur = getrlimit(RLIMIT_NICE, &rl) == 0 ? (long)rl.rlim_cur : -1;
        __atomic_add_fetch(&s_host_class_stuck, 1, __ATOMIC_RELAXED);
        if (!o->host_told++)
            fprintf(stderr, "[THREAD] thread %lu: the title raised its priority,"
                    " but the host keeps it %s (%s; RLIMIT_NICE %ld: leaving"
                    " needs 20 or CAP_SYS_NICE)\n", (unsigned long)o->tid,
                    have == 2 ? "SCHED_IDLE" : "at nice 10", strerror(errno), cur);
        o->host_want = o->host_have;   /* asked once; not again per call */
    } else {
        fprintf(stderr, "[THREAD] thread %lu: host class %d not applied (%s)\n",
                (unsigned long)o->tid, want, strerror(errno));
        o->host_want = o->host_have;
    }
#else
    (void)o;
#endif
}

/* The calling thread when it has no w32 object (the process's main thread):
 * the same state, its own. */
static __thread w32_object t_self_host;

int w32_thread_host_class(HANDLE h, int cls)
{
#if defined(__linux__)
    w32_object *o = (h == PSEUDO_CURRENT_THREAD) ? t_self_obj : (w32_object *)h;
    int have;

    if (cls < 0) cls = 0;
    if (cls > 2) cls = 2;
    if (h == PSEUDO_CURRENT_THREAD && !o) {
        o = &t_self_host;
        o->ktid = (long)syscall(SYS_gettid);
        o->tid  = GetCurrentThreadId();
        o->host_want = cls + 1;
        host_class_apply_locked(o);
        return o->host_have ? o->host_have - 1 : 0;
    }
    if (!o || o->kind != K_THREAD)
        return -1;
    pthread_mutex_lock(&o->lock);
    o->host_want = cls + 1;
    host_class_apply_locked(o);
    have = o->host_have ? o->host_have - 1 : 0;
    pthread_mutex_unlock(&o->lock);
    return have;
#else
    (void)h; (void)cls;
    return 0;
#endif
}

void w32_thread_host_class_counts(long *set, long *stuck)
{
    if (set)   *set   = __atomic_load_n(&s_host_class_set, __ATOMIC_RELAXED);
    if (stuck) *stuck = __atomic_load_n(&s_host_class_stuck, __ATOMIC_RELAXED);
}

int GetThreadPriority(HANDLE h)
{
    w32_object *o = (h == PSEUDO_CURRENT_THREAD) ? t_self_obj : (w32_object *)h;
    return (o && o->kind == K_THREAD) ? o->priority : THREAD_PRIORITY_NORMAL;
}

#if defined(__linux__)
/* The thread's mask before, or 0 if the new one couldn't be set. */
static DWORD_PTR thread_affinity_set(pthread_t th, DWORD_PTR mask)
{
    DWORD_PTR prev = 0;
    cpu_set_t set;
    int i;
    if (pthread_getaffinity_np(th, sizeof set, &set) == 0)
        for (i = 0; i < (int)(8 * sizeof prev) && i < CPU_SETSIZE; i++)
            if (CPU_ISSET(i, &set))
                prev |= (DWORD_PTR)1 << i;
    CPU_ZERO(&set);
    for (i = 0; i < (int)(8 * sizeof mask) && i < CPU_SETSIZE; i++)
        if (mask & ((DWORD_PTR)1 << i))
            CPU_SET(i, &set);
    if (pthread_setaffinity_np(th, sizeof set, &set) != 0)
        return 0;
    return prev ? prev : mask;
}
#endif

DWORD_PTR SetThreadAffinityMask(HANDLE h, DWORD_PTR mask)
{
    w32_object *o = (h == PSEUDO_CURRENT_THREAD) ? t_self_obj : (w32_object *)h;
    if (!mask)
        return 0;
    process_mask_capture();   /* before this thread's mask shrinks */
#if defined(__linux__)
    if (!o || o->kind != K_THREAD || o == t_self_obj)
        return thread_affinity_set(pthread_self(), mask);
    {
        /* Another thread's ->thread names it only until it ends (see
         * w32_object); an ended thread has no mask to set. */
        DWORD_PTR prev = 0;
        pthread_mutex_lock(&o->lock);
        if (!o->exited)
            prev = thread_affinity_set(o->thread, mask);
        pthread_mutex_unlock(&o->lock);
        return prev;
    }
#else
    (void)o;
    return 0;   /* no thread affinity on this host */
#endif
}

BOOL GetProcessAffinityMask(HANDLE process, DWORD_PTR *process_mask,
                            DWORD_PTR *system_mask)
{
    /* The process's mask, captured before any thread shrank its own:
     * sched_getaffinity(0) would answer for the calling thread. */
    DWORD_PTR mask = process_mask_capture();
    (void)process;
    if (process_mask) *process_mask = mask;
    if (system_mask)  *system_mask  = mask;
    return TRUE;
}

VOID SwitchToThread(void) { guest_turn_yield(); sched_yield(); }

DWORD QueueUserAPC(PAPCFUNC func, HANDLE thread, ULONG_PTR data)
{
    w32_object *o = (thread == PSEUDO_CURRENT_THREAD) ? t_self_obj : (w32_object *)thread;
    if (!o || o->kind != K_THREAD) return 0;
    pthread_mutex_lock(&o->lock);
    DWORD ok = 0;
    if (o->apc_count < W32_MAX_APC) {
        o->apc_func[o->apc_count] = func;
        o->apc_data[o->apc_count] = data;
        o->apc_count++;
        ok = 1;
    }
    pthread_mutex_unlock(&o->lock);
    return ok;
}

/* ===================================================================== */
/* Sleep                                                                 */
/* ===================================================================== */

VOID Sleep(DWORD ms)
{
    if (ms == 0) { guest_turn_yield(); sched_yield(); return; }
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    int blocked = gc_block();
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) { }
    gc_unblock(blocked);
}

DWORD SleepEx(DWORD ms, BOOL alertable)
{
    if (alertable && drain_apcs() > 0)
        return WAIT_IO_COMPLETION;
    Sleep(ms);
    if (alertable && drain_apcs() > 0)
        return WAIT_IO_COMPLETION;
    return 0;
}

/* ===================================================================== */
/* Timer queues (one helper thread per timer)                            */
/* ===================================================================== */

static void *timer_thread(void *arg)
{
    w32_object *o = (w32_object *)arg;
    int once = (o->timer_period == 0);

    /* initial due time */
    if (o->timer_due) Sleep(o->timer_due);
    if (!o->timer_cancel && o->timer_cb)
        o->timer_cb(o->timer_param, TRUE);

    while (!once && !o->timer_cancel) {
        Sleep(o->timer_period);
        if (o->timer_cancel) break;
        if (o->timer_cb) o->timer_cb(o->timer_param, TRUE);
    }
    obj_release(o);
    return NULL;
}

HANDLE CreateTimerQueue(void)
{
    /* A timer queue is just a grouping token here. */
    return (HANDLE)obj_alloc(K_TIMER);
}

BOOL DeleteTimerQueue(HANDLE timerQueue)
{
    return CloseHandle(timerQueue);
}

BOOL CreateTimerQueueTimer(PHANDLE newTimer, HANDLE timerQueue,
                           WAITORTIMERCALLBACK callback, PVOID param,
                           DWORD dueTime, DWORD period, ULONG flags)
{
    (void)timerQueue;
    if (flags & WT_EXECUTEONLYONCE) period = 0;
    w32_object *o = obj_alloc(K_TIMER);
    o->timer_cb     = callback;
    o->timer_param  = param;
    o->timer_due    = dueTime;
    o->timer_period = period;
    o->refcount     = 2;   /* caller + timer thread */

    if (pthread_create(&o->thread, NULL, timer_thread, o) != 0) {
        o->refcount = 1;
        obj_release(o);
        return FALSE;
    }
    pthread_detach(o->thread);
    if (newTimer) *newTimer = (HANDLE)o;
    return TRUE;
}

BOOL ChangeTimerQueueTimer(HANDLE timerQueue, HANDLE timer, ULONG dueTime, ULONG period)
{
    (void)timerQueue;
    w32_object *o = (w32_object *)timer;
    if (!o || o->kind != K_TIMER) return FALSE;
    o->timer_due    = dueTime;
    o->timer_period = period;
    return TRUE;
}

BOOL DeleteTimerQueueTimer(HANDLE timerQueue, HANDLE timer, HANDLE completionEvent)
{
    (void)timerQueue;
    w32_object *o = (w32_object *)timer;
    if (!o || o->kind != K_TIMER) return FALSE;
    o->timer_cancel = 1;
    if (completionEvent) SetEvent(completionEvent);
    obj_release(o);
    return TRUE;
}

struct w32_tp_args { PTP_SIMPLE_CALLBACK cb; PVOID ctx; };

static void *w32_tp_trampoline(void *arg)
{
    struct w32_tp_args *a = (struct w32_tp_args *)arg;
    a->cb(NULL, a->ctx);
    free(a);
    return NULL;
}

BOOL TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK callback,
                                 PVOID context, PVOID env)
{
    (void)env;
    /* Run on a throwaway detached thread. */
    struct w32_tp_args *a = (struct w32_tp_args *)malloc(sizeof(*a));
    a->cb = callback; a->ctx = context;
    pthread_t th;
    if (pthread_create(&th, NULL, w32_tp_trampoline, a) != 0) { free(a); return FALSE; }
    pthread_detach(th);
    return TRUE;
}

/* ===================================================================== */
/* Waitable timers                                                       */
/* ===================================================================== */

HANDLE CreateWaitableTimerW(LPSECURITY_ATTRIBUTES sa, BOOL manualReset, LPCWSTR name)
{
    (void)sa;
    (void)name;
    w32_object *o = obj_alloc(K_WAITABLE_TIMER);
    o->waitable_manual_reset = manualReset;
    return (HANDLE)o;
}

BOOL SetWaitableTimer(HANDLE h, const LARGE_INTEGER *dueTime, LONG period,
                      PTIMERAPCROUTINE completion, PVOID arg, BOOL resume)
{
    w32_object *o = (w32_object *)h;
    (void)completion; (void)arg; (void)resume;
    if (!o || o->kind != K_WAITABLE_TIMER || !dueTime) return FALSE;
    pthread_mutex_lock(&o->lock);
    /* Win32 100ns units: negative is relative to now, positive is an absolute
     * FILETIME. period, in ms, re-signals the timer every period after the
     * first (NtSetTimerEx: a title's 50 ms stream-service tick). */
    if (dueTime->QuadPart <= 0) {
        clock_gettime(W32_CLOCK, &o->waitable_due_time);
        LONGLONG ns = -dueTime->QuadPart * 100LL;
        o->waitable_due_time.tv_sec  += (time_t)(ns / 1000000000LL);
        o->waitable_due_time.tv_nsec += (long)(ns % 1000000000LL);
        if (o->waitable_due_time.tv_nsec >= 1000000000L) {
            o->waitable_due_time.tv_sec++;
            o->waitable_due_time.tv_nsec -= 1000000000L;
        }
    } else {
        /* FILETIME epoch is 1601-01-01; Unix is 1970-01-01. The date is
         * the wall clock's: taken onto W32_CLOCK as "this far from now". */
        LONGLONG unix100ns = dueTime->QuadPart - 116444736000000000LL;
        struct timespec wall, mono;
        long long ns;
        clock_gettime(CLOCK_REALTIME, &wall);
        clock_gettime(W32_CLOCK, &mono);
        ns = unix100ns * 100LL - ((long long)wall.tv_sec * 1000000000LL + wall.tv_nsec);
        if (ns < 0) ns = 0;
        ns += (long long)mono.tv_sec * 1000000000LL + mono.tv_nsec;
        o->waitable_due_time.tv_sec  = (time_t)(ns / 1000000000LL);
        o->waitable_due_time.tv_nsec = (long)(ns % 1000000000LL);
    }
    o->waitable_period_ms = period > 0 ? period : 0;
    o->waitable_armed = 1;
    o->waitable_triggered = 0;
    pthread_mutex_unlock(&o->lock);
    pthread_cond_broadcast(&o->cond);
    return TRUE;
}

BOOL CancelWaitableTimer(HANDLE h)
{
    w32_object *o = (w32_object *)h;
    if (!o || o->kind != K_WAITABLE_TIMER) return FALSE;
    pthread_mutex_lock(&o->lock);
    o->waitable_triggered = 0;
    o->waitable_armed = 0;
    pthread_mutex_unlock(&o->lock);
    return TRUE;
}

/* ===================================================================== */
/* Heap (thin wrapper over malloc; the single process heap)              */
/* ===================================================================== */

static w32_object s_process_heap = { .kind = K_HEAP };

HANDLE GetProcessHeap(void)                       { return (HANDLE)&s_process_heap; }
HANDLE HeapCreate(DWORD o, SIZE_T i, SIZE_T m)    { (void)o;(void)i;(void)m; return (HANDLE)&s_process_heap; }
BOOL   HeapDestroy(HANDLE h)                      { (void)h; return TRUE; }

LPVOID HeapAlloc(HANDLE heap, DWORD flags, SIZE_T bytes)
{
    (void)heap;
    return (flags & HEAP_ZERO_MEMORY) ? calloc(1, bytes ? bytes : 1)
                                      : malloc(bytes ? bytes : 1);
}
LPVOID HeapReAlloc(HANDLE heap, DWORD flags, LPVOID mem, SIZE_T bytes)
{
    (void)heap; (void)flags;
    return realloc(mem, bytes ? bytes : 1);
}
BOOL HeapFree(HANDLE heap, DWORD flags, LPVOID mem)
{
    (void)heap; (void)flags;
    free(mem);
    return TRUE;
}
SIZE_T HeapSize(HANDLE heap, DWORD flags, LPCVOID mem)
{
    (void)heap; (void)flags; (void)mem;
    return 0;   /* glibc malloc_usable_size could be used; not needed yet */
}

/* ===================================================================== */
/* Virtual memory                                                        */
/* ===================================================================== */

/* The guest's PAGE_EXECUTE* requests map without PROT_EXEC. Static
 * recompilation never runs guest bytes: the title's code is host code in the
 * executable, and nothing here generates code at run time. Asking for exec
 * only costs: Apple silicon refuses a writable+executable mapping without
 * MAP_JIT (macOS and iOS alike), so a guest PAGE_EXECUTE_READWRITE used to
 * come back NULL. The read/write sense is kept; on x86 an executable page is
 * always readable, so PAGE_EXECUTE alone is read-only. Logged once. */
static void exec_dropped(DWORD protect)
{
    static int said;
    if (!__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "[win32_compat] guest asked for executable memory "
                "(protect 0x%02X); mapped without execute, since recompiled "
                "code never runs guest pages (logged once)\n",
                (unsigned)(protect & 0xFF));
}

static int prot_from_page(DWORD protect)
{
    switch (protect & 0xFF) {
    case PAGE_NOACCESS:          return PROT_NONE;
    case PAGE_READONLY:          return PROT_READ;
    case PAGE_READWRITE:         return PROT_READ | PROT_WRITE;
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:      exec_dropped(protect); return PROT_READ;
    case PAGE_EXECUTE_READWRITE: exec_dropped(protect); return PROT_READ | PROT_WRITE;
    default:                     return PROT_READ | PROT_WRITE;
    }
}

/* Length registry, defined with the view helpers below. Win32 frees by address
 * alone -- UnmapViewOfFile takes no length and VirtualFree(MEM_RELEASE) is
 * documented to take size 0 -- so the length has to be recoverable here or
 * munmap cannot be called at all. */
void view_register(void *addr, size_t len);
size_t view_take(const void *addr);

#if defined(__APPLE__)
/* Darwin has no MAP_FIXED_NOREPLACE, and the two mmap options are both wrong
 * for VirtualAlloc: MAP_FIXED silently unmaps whatever already occupies the
 * range, and a bare address hint can be relocated by the kernel for reasons
 * other than the range being taken -- so "we got a different address" is only
 * an approximation of "it was occupied", and a racy one.
 *
 * mach_vm_map with VM_FLAGS_FIXED is the exact primitive: it maps at the
 * address given, and returns KERN_NO_SPACE rather than displacing an existing
 * mapping. That is what Win32 promises, and this layer exists to keep the Xbox
 * HLE above it honest -- a VirtualAlloc that quietly replaced a live mapping
 * would corrupt whatever held it, far from the call that did it.
 *
 * Memory from mach_vm_map is released by munmap like any other, because the
 * BSD and Mach halves of Darwin share one VM map, so VirtualFree is unchanged.
 */
static void *mach_map_fixed(void *address, size_t size, int prot)
{
    mach_vm_address_t addr = (mach_vm_address_t)(uintptr_t)address;
    mach_vm_size_t len = (size + vm_page_size - 1) & ~((mach_vm_size_t)vm_page_size - 1);
    vm_prot_t vmprot = VM_PROT_NONE;

    if (prot & PROT_READ)  vmprot |= VM_PROT_READ;
    if (prot & PROT_WRITE) vmprot |= VM_PROT_WRITE;
    if (prot & PROT_EXEC)  vmprot |= VM_PROT_EXECUTE;

    kern_return_t kr = mach_vm_map(
        mach_task_self(),
        &addr,
        len,
        0,
        VM_FLAGS_FIXED,
        MEMORY_OBJECT_NULL,
        0,
        FALSE,
        vmprot,
        VM_PROT_ALL,
        VM_INHERIT_DEFAULT
    );
    if (kr != KERN_SUCCESS) {
        return MAP_FAILED;
    }
    return (void *)(uintptr_t)addr;
}
#endif

/* ---- the guest window (Linux, macOS) ---------------------------------------
 *
 * The memory layout maps the guest's views at fixed addresses spread over
 * 4 GB from its base: RAM and its mirrors, the contiguous window at +2 GB,
 * the tiled aperture, the device apertures near the top. With only the RAM
 * span reserved, anything mapped meanwhile can sit where a later view goes:
 * a native Linux build with a window makes its Vulkan device (RADV) and SDL
 * before the guest's memory, and their mappings landed at base + 2 GB, so the
 * contiguous window failed and the first contiguous allocation faulted.
 * xbox_compat_guest_window() records a whole-window PROT_NONE reservation;
 * a fixed-address VirtualAlloc or MapViewOfFileEx whose pages are all still
 * that placeholder replaces them (MAP_FIXED), and anything else keeps
 * MAP_FIXED_NOREPLACE's refusal; VirtualFree in the window puts the
 * placeholder back. One bit per 4 KB page.
 *
 * macOS the same (BO-236): the Metal presenter's window and drawables are
 * made before the guest's memory, and on a 4K fullscreen display at 60 Hz
 * a mapping sat at base + 0xFD000000, so the NV2A, MCPX, flash and tiled
 * apertures failed (errors 8 and 487) and the title's first register read
 * in D3D's init crashed (SIGBUS) four seconds into the boot. There the
 * fixed views went through mach_map_fixed, which refuses a taken range as
 * it should; inside the window the placeholder is replaced instead. */
#if defined(__linux__) || defined(__APPLE__)
static uintptr_t s_gw_lo;
static size_t    s_gw_pages;
static uint8_t  *s_gw_bits;      /* 1: page is our placeholder */

void xbox_compat_guest_window(void *lo, size_t size)
{
    size_t n = size / 4096u;
    uint8_t *b = (uint8_t *)malloc((n + 7) / 8);
    if (!b)
        return;
    memset(b, 0xFF, (n + 7) / 8);
    s_gw_bits = b;
    s_gw_lo = (uintptr_t)lo;
    s_gw_pages = n;
}

/* 1 if [a, a+n) lies in the window; *all set when every page is placeholder. */
static int gw_range(const void *a, size_t n, size_t *p0, size_t *p1)
{
    uintptr_t x = (uintptr_t)a;
    if (!s_gw_bits || x < s_gw_lo || n == 0)
        return 0;
    *p0 = (x - s_gw_lo) / 4096u;
    *p1 = (x - s_gw_lo + n + 4095u) / 4096u;
    return *p1 <= s_gw_pages;
}

static int gw_placeholder(const void *a, size_t n)
{
    size_t p0, p1, i;
    if (!gw_range(a, n, &p0, &p1))
        return 0;
    for (i = p0; i < p1; i++)
        if (!(s_gw_bits[i >> 3] & (1u << (i & 7))))
            return 0;
    return 1;
}

static void gw_mark(const void *a, size_t n, int placeholder)
{
    size_t p0, p1, i;
    if (!gw_range(a, n, &p0, &p1))
        return;
    for (i = p0; i < p1; i++) {
        if (placeholder) s_gw_bits[i >> 3] |= (uint8_t)(1u << (i & 7));
        else             s_gw_bits[i >> 3] &= (uint8_t)~(1u << (i & 7));
    }
}
#else
void xbox_compat_guest_window(void *lo, size_t size) { (void)lo; (void)size; }
#endif

LPVOID VirtualAlloc(LPVOID address, SIZE_T size, DWORD allocationType, DWORD protect)
{
    int prot  = prot_from_page(protect);
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    int gw_fixed = 0;                   /* replaces the guest window's placeholder */

    /* MEM_COMMIT on a region already reserved by a prior VirtualAlloc:
     * just adjust protection. */
    if ((allocationType & MEM_COMMIT) && !(allocationType & MEM_RESERVE) && address) {
        if (mprotect(address, size, prot) == 0)
            return address;
        /* fall through to a fresh mapping */
    }

#if defined(MAP_FIXED_NOREPLACE)
    if (address) flags |= MAP_FIXED_NOREPLACE;
#endif
#if defined(__linux__) || defined(__APPLE__)
    if (address && gw_placeholder(address, size)) {
#if defined(MAP_FIXED_NOREPLACE)
        flags &= ~MAP_FIXED_NOREPLACE;
#endif
        flags |= MAP_FIXED;
        gw_fixed = 1;
        gw_mark(address, size, 0);
    }
    /* A pure no-access reservation holds address space, not memory: the
     * 4 GB guest window must not count against overcommit. */
    if (allocationType == MEM_RESERVE && protect == PAGE_NOACCESS && !address) {
#if !defined(MAP_NORESERVE)
#define MAP_NORESERVE 0
#endif
        void *r = mmap(NULL, size, PROT_NONE, flags | MAP_NORESERVE, -1, 0);
        if (r == MAP_FAILED) {
            SetLastError(ERROR_NOT_ENOUGH_MEMORY);
            return NULL;
        }
        view_register(r, size);
        return r;
    }
#endif

    void *p;
#if defined(__APPLE__)
    if (address && !gw_fixed) {
        p = mach_map_fixed(address, size, prot ? prot : PROT_READ | PROT_WRITE);
    } else
#endif
    p = mmap(address, size, prot ? prot : PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED) {
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
    /* Remember the length: VirtualFree(MEM_RELEASE) is passed size 0 by every
     * Win32 caller, and munmap cannot be called without one. */
    view_register(p, size);
#if !defined(MAP_FIXED_NOREPLACE) && !defined(__APPLE__)
    /* Older kernels without MAP_FIXED_NOREPLACE: plain MAP_FIXED would silently
     * unmap whatever already lives there, so we pass the address as a hint and
     * treat a different result as "taken". Apple goes through mach_map_fixed
     * above, which reports that properly instead of inferring it. */
    if (address && p != address) {
        munmap(p, size);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }
#endif
    return p;
}

BOOL VirtualFree(LPVOID address, SIZE_T size, DWORD freeType)
{
    if (freeType & MEM_RELEASE) {
        /* Win32 MEM_RELEASE passes size 0 and frees the whole allocation, so
         * the length comes from the registry VirtualAlloc filled in. Returning
         * TRUE without unmapping -- as this used to -- made every release a
         * silent no-op: the caller believed the address was free, the next
         * allocation there failed, and nothing connected the two. */
        size_t len = view_take(address);
        if (size == 0) size = len;
        if (size == 0) return FALSE;
#if defined(__linux__) || defined(__APPLE__)
        {
            size_t p0, p1;
            if (gw_range(address, size, &p0, &p1)) {
                /* Back to the guest window's placeholder, not a hole. */
                void *r = mmap(address, size, PROT_NONE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
                if (r == MAP_FAILED)
                    return FALSE;
                gw_mark(address, size, 1);
                return TRUE;
            }
        }
#endif
        return munmap(address, size) == 0;
    }
    if (freeType & MEM_DECOMMIT)
        return mprotect(address, size, PROT_NONE) == 0;
    return TRUE;
}

BOOL VirtualProtect(LPVOID address, SIZE_T size, DWORD newProtect, PDWORD oldProtect)
{
    if (oldProtect) *oldProtect = PAGE_READWRITE;
    return mprotect(address, size, prot_from_page(newProtect)) == 0;
}

/* ===================================================================== */
/* Time                                                                  */
/* ===================================================================== */

/* 100-ns intervals between 1601-01-01 and 1970-01-01 */
#define FILETIME_EPOCH_DIFF 116444736000000000ULL

VOID GetSystemTimeAsFileTime(LPFILETIME ft)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ULONGLONG t = FILETIME_EPOCH_DIFF
                + (ULONGLONG)ts.tv_sec * 10000000ULL
                + (ULONGLONG)ts.tv_nsec / 100ULL;
    ft->dwLowDateTime  = (DWORD)(t & 0xFFFFFFFFULL);
    ft->dwHighDateTime = (DWORD)(t >> 32);
}

static void fill_systemtime(LPSYSTEMTIME st, const struct tm *tm, long nsec)
{
    st->wYear         = (WORD)(tm->tm_year + 1900);
    st->wMonth        = (WORD)(tm->tm_mon + 1);
    st->wDayOfWeek    = (WORD)tm->tm_wday;
    st->wDay          = (WORD)tm->tm_mday;
    st->wHour         = (WORD)tm->tm_hour;
    st->wMinute       = (WORD)tm->tm_min;
    st->wSecond       = (WORD)tm->tm_sec;
    st->wMilliseconds = (WORD)(nsec / 1000000L);
}

VOID GetSystemTime(LPSYSTEMTIME st)
{
    struct timespec ts; struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    gmtime_r(&ts.tv_sec, &tm);
    fill_systemtime(st, &tm, ts.tv_nsec);
}

VOID GetLocalTime(LPSYSTEMTIME st)
{
    struct timespec ts; struct tm tm;
    clock_gettime(CLOCK_REALTIME, &ts);
    localtime_r(&ts.tv_sec, &tm);
    fill_systemtime(st, &tm, ts.tv_nsec);
}

ULONGLONG GetTickCount64(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (ULONGLONG)ts.tv_sec * 1000ULL + (ULONGLONG)ts.tv_nsec / 1000000ULL;
}

DWORD GetTickCount(void) { return (DWORD)GetTickCount64(); }

BOOL QueryPerformanceCounter(PLARGE_INTEGER count)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    count->QuadPart = (LONGLONG)ts.tv_sec * 1000000000LL + ts.tv_nsec;
    return TRUE;
}

BOOL QueryPerformanceFrequency(PLARGE_INTEGER freq)
{
    freq->QuadPart = 1000000000LL;   /* QPC is in nanoseconds */
    return TRUE;
}

/* ===================================================================== */
/* Misc                                                                  */
/* ===================================================================== */

VOID OutputDebugStringA(LPCSTR str)
{
    if (str) fputs(str, stderr);
}

VOID ExitProcess(UINT exitCode) { exit((int)exitCode); }

BOOL IsDebuggerPresent(void)
{
#if defined(__APPLE__)
    /* Darwin: KERN_PROC_PID reports P_TRACED when a debugger is attached. */
    struct kinfo_proc info;
    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    size_t size = sizeof(info);
    memset(&info, 0, size);
    if (sysctl(mib, sizeof(mib), &info, &size, NULL, 0) != 0) return FALSE;
    return (info.kp_proc.p_flag & P_TRACED) != 0;
#else
    /* Linux: a non-zero TracerPid in /proc/self/status means ptrace is attached. */
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return FALSE;
    char line[256];
    BOOL traced = FALSE;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "TracerPid:", 10) == 0) {
            traced = strtol(line + 10, NULL, 10) != 0;
            break;
        }
    }
    fclose(f);
    return traced;
#endif
}

VOID DebugBreak(void) {
    /* Not __debugbreak(): that is an MSVC intrinsic, and this file is the
     * half that MSVC never compiles. SIGTRAP is the POSIX equivalent --
     * continuable under a debugger, fatal without one, as on Windows. */
    raise(SIGTRAP);
}

VOID SecureZeroMemory(PVOID ptr, SIZE_T cnt)
{
#if defined(__APPLE__)
    memset_s(ptr, cnt, 0, cnt);
#elif defined(__ANDROID__)
    /* bionic has no explicit_bzero (memset_explicit from API 34): a store
     * through a volatile pointer, which the compiler may not drop. */
    volatile unsigned char *p = (volatile unsigned char *)ptr;
    while (cnt--)
        *p++ = 0;
#else
    explicit_bzero(ptr, cnt);
#endif
}

unsigned int _clearfp(void)
{
    feclearexcept(FE_ALL_EXCEPT);
    return 0;
}

/* ===================================================================== */
/* Win32 file API on POSIX (open/read/write/fstat-backed)                */
/* ===================================================================== */

#include <fcntl.h>
#include <sys/stat.h>

HANDLE CreateFileA(LPCSTR name, DWORD access, DWORD share,
                   LPSECURITY_ATTRIBUTES sa, DWORD disp,
                   DWORD flags, HANDLE templ)
{
    (void)share; (void)sa; (void)flags; (void)templ;
    if (!name) { SetLastError(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }

    int rw = O_RDONLY;
    int wantW = (access & (GENERIC_WRITE | GENERIC_ALL)) != 0;
    int wantR = (access & (GENERIC_READ  | GENERIC_ALL)) != 0;
    if (wantW && wantR) rw = O_RDWR;
    else if (wantW)     rw = O_WRONLY;

    int extra = 0;
    switch (disp) {
    case CREATE_NEW:        extra = O_CREAT | O_EXCL;  break;
    case CREATE_ALWAYS:     extra = O_CREAT | O_TRUNC; break;
    case OPEN_EXISTING:     extra = 0;                 break;
    case OPEN_ALWAYS:       extra = O_CREAT;           break;
    case TRUNCATE_EXISTING: extra = O_TRUNC;           break;
    default:                extra = 0;                 break;
    }
    if ((extra & (O_CREAT | O_TRUNC)) && rw == O_RDONLY) rw = O_RDWR;

    /* Normalise embedded Windows-style backslashes before open(). */
    char norm[1024];
    snprintf(norm, sizeof(norm), "%s", name);
    xbox_path_normalize(norm);
    int fd = open(norm, rw | extra, 0644);
    if (fd < 0) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
    return w32_open_handle(fd, name);
}

HANDLE CreateFileW(LPCWSTR name, DWORD access, DWORD share,
                   LPSECURITY_ATTRIBUTES sa, DWORD disp,
                   DWORD flags, HANDLE templ)
{
    /* Basic UTF-16 -> UTF-8 (ASCII path of WideCharToMultiByte). */
    char buf[1024];
    int len = WideCharToMultiByte(CP_UTF8, 0, name, -1, buf, sizeof(buf), NULL, NULL);
    if (len <= 0) buf[0] = '\0';
    return CreateFileA(buf, access, share, sa, disp, flags, templ);
}

/* Names are Windows-style (backslashes), as CreateFileA takes them. */
static int w32_norm_path(char *out, size_t n, LPCSTR name)
{
    if (!name) return 0;
    snprintf(out, n, "%s", name);
    xbox_path_normalize(out);
    return 1;
}

static void w32_set_errno_error(void)
{
    SetLastError(errno == ENOENT ? ERROR_FILE_NOT_FOUND
               : errno == EEXIST ? ERROR_ALREADY_EXISTS
               : errno == ENOTEMPTY ? 145u /* ERROR_DIR_NOT_EMPTY */
               : errno == EACCES || errno == EPERM ? ERROR_ACCESS_DENIED
               : ERROR_GEN_FAILURE);
}

BOOL CreateDirectoryA(LPCSTR path, LPSECURITY_ATTRIBUTES sa)
{
    char norm[1024];
    (void)sa;
    if (!w32_norm_path(norm, sizeof norm, path)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (mkdir(norm, 0755) == 0) return TRUE;
    w32_set_errno_error();
    return FALSE;
}

BOOL RemoveDirectoryA(LPCSTR path)
{
    char norm[1024];
    if (!w32_norm_path(norm, sizeof norm, path)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (rmdir(norm) == 0) return TRUE;
    w32_set_errno_error();
    return FALSE;
}

BOOL DeleteFileA(LPCSTR path)
{
    char norm[1024];
    if (!w32_norm_path(norm, sizeof norm, path)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
    if (unlink(norm) == 0) return TRUE;
    w32_set_errno_error();
    return FALSE;
}

DWORD GetFileAttributesA(LPCSTR path)
{
    char norm[1024];
    struct stat st;
    if (!w32_norm_path(norm, sizeof norm, path) || stat(norm, &st) != 0) {
        w32_set_errno_error();
        return INVALID_FILE_ATTRIBUTES;
    }
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}

DWORD GetTempPathA(DWORD size, LPSTR buf)
{
    const char *t = getenv("TMPDIR");
    char tmp[512];
    int n;
    if (!t || !*t) t = "/tmp";
    n = snprintf(tmp, sizeof tmp, "%s%s", t, t[strlen(t) - 1] == '/' ? "" : "/");
    if (n < 0 || (DWORD)n + 1 > size) return (DWORD)n + 1;   /* needed, with the NUL */
    memcpy(buf, tmp, (size_t)n + 1);
    return (DWORD)n;
}

BOOL ReadFile(HANDLE h, LPVOID buf, DWORD len, LPDWORD nread, void *overlapped)
{
    (void)overlapped;
    int fd = w32_handle_fd(h);
    if (fd < 0) { if (nread) *nread = 0; SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    ssize_t n = read(fd, buf, len);
    if (n < 0)  { if (nread) *nread = 0; SetLastError(ERROR_GEN_FAILURE);    return FALSE; }
    if (nread)  *nread = (DWORD)n;
    return TRUE;
}

BOOL WriteFile(HANDLE h, LPCVOID buf, DWORD len, LPDWORD nwritten, void *overlapped)
{
    (void)overlapped;
    int fd = w32_handle_fd(h);
    if (fd < 0) { if (nwritten) *nwritten = 0; SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    ssize_t n = write(fd, buf, len);
    if (n < 0)  { if (nwritten) *nwritten = 0; SetLastError(ERROR_GEN_FAILURE);    return FALSE; }
    if (nwritten) *nwritten = (DWORD)n;
    return TRUE;
}

DWORD GetFileSize(HANDLE h, LPDWORD high)
{
    int fd = w32_handle_fd(h);
    if (fd < 0) return INVALID_FILE_SIZE;
    struct stat st;
    if (fstat(fd, &st) != 0) return INVALID_FILE_SIZE;
    if (high) *high = (DWORD)(((uint64_t)st.st_size >> 32) & 0xFFFFFFFFu);
    return (DWORD)(st.st_size & 0xFFFFFFFFu);
}

BOOL GetFileSizeEx(HANDLE h, PLARGE_INTEGER size)
{
    int fd = w32_handle_fd(h);
    if (fd < 0 || !size) { SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
    struct stat st;
    if (fstat(fd, &st) != 0) { SetLastError(ERROR_GEN_FAILURE); return FALSE; }
    size->QuadPart = (LONGLONG)st.st_size;
    return TRUE;
}

BOOL FlushFileBuffers(HANDLE h)
{
    int fd = w32_handle_fd(h);
    if (fd < 0) return FALSE;
    return fsync(fd) == 0;
}

/* ===================================================================== */
/* Keyboard + window helpers -- stubs. Real keyboard polling will come   */
/* via SDL_GetKeyboardState when main.c gets its SDL2 port.              */
/* ===================================================================== */

SHORT GetAsyncKeyState(int vKey)          { (void)vKey; return 0; }
HWND  FindWindowA(LPCSTR c, LPCSTR w)     { (void)c; (void)w; return NULL; }
HWND  GetActiveWindow(void)               { return NULL; }
BOOL  SetWindowTextA(HWND h, LPCSTR t)    { (void)h; (void)t; return TRUE; }
int   GetWindowTextA(HWND h, LPSTR t, int n) { (void)h; (void)t; (void)n; return 0; }
BOOL  EnumWindows(WNDENUMPROC p, LPARAM l) { (void)p; (void)l; return FALSE; }

int MessageBoxA(HWND h, LPCSTR text, LPCSTR caption, UINT type)
{
    (void)h; (void)type;
    fprintf(stderr, "[%s] %s\n", caption ? caption : "MessageBox",
                                   text    ? text    : "");
    return 1;   /* IDOK */
}

/* Message-loop stubs: no Win32 messages on POSIX (SDL events drive the
 * d3d8_gl backend; this layer is just for the game's Win32 message pump). */
BOOL    PeekMessageA(LPMSG m, HWND w, UINT a, UINT b, UINT f)
{ (void)m; (void)w; (void)a; (void)b; (void)f; return FALSE; }
BOOL    TranslateMessage(const MSG *m) { (void)m; return TRUE; }
LRESULT DispatchMessageA(const MSG *m) { (void)m; return 0; }

/* XInput stub: real gamepad is wired through input_compat (SDL2). */
DWORD XInputGetState(DWORD idx, XINPUT_STATE *state)
{ (void)idx; if (state) memset(state, 0, sizeof(*state)); return ERROR_DEVICE_NOT_CONNECTED; }

BOOL TerminateProcess(HANDLE process, UINT exitCode)
{
    (void)process;
    exit((int)exitCode);
}

VOID OutputDebugStringW(LPCWSTR str)
{
    if (!str) return;
    for (const WCHAR *p = str; *p; p++)
        fputc((*p < 128) ? (int)*p : '?', stderr);
}

/*
 * Minimal MultiByteToWideChar / WideCharToMultiByte. Handles UTF-8 and a
 * latin-1 interpretation of CP_ACP -- enough for path/name strings.
 */
int MultiByteToWideChar(UINT cp, DWORD flags, LPCSTR mb, int mbCount,
                        LPWSTR wide, int wideCount)
{
    (void)flags;
    if (!mb) return 0;
    int srcLen = (mbCount < 0) ? (int)strlen(mb) + 1 : mbCount;
    int out = 0;

    for (int i = 0; i < srcLen; ) {
        unsigned int cpval;
        unsigned char c = (unsigned char)mb[i];

        if (cp == CP_UTF8 && c >= 0x80) {
            if ((c & 0xE0) == 0xC0 && i + 1 < srcLen) {
                cpval = ((c & 0x1F) << 6) | (mb[i+1] & 0x3F); i += 2;
            } else if ((c & 0xF0) == 0xE0 && i + 2 < srcLen) {
                cpval = ((c & 0x0F) << 12) | ((mb[i+1] & 0x3F) << 6) |
                        (mb[i+2] & 0x3F); i += 3;
            } else if ((c & 0xF8) == 0xF0 && i + 3 < srcLen) {
                cpval = ((c & 0x07) << 18) | ((mb[i+1] & 0x3F) << 12) |
                        ((mb[i+2] & 0x3F) << 6) | (mb[i+3] & 0x3F); i += 4;
            } else { cpval = c; i += 1; }
        } else {
            cpval = c; i += 1;   /* ASCII / latin-1 */
        }

        if (cpval > 0xFFFF) cpval = '?';   /* no surrogate pairs */
        if (wideCount > 0) {
            if (out >= wideCount) return 0;
            wide[out] = (WCHAR)cpval;
        }
        out++;
    }
    return out;
}

int WideCharToMultiByte(UINT cp, DWORD flags, LPCWSTR wide, int wideCount,
                        LPSTR mb, int mbCount, LPCSTR defChar, PBOOL usedDef)
{
    (void)flags; (void)defChar; (void)usedDef;
    if (!wide) return 0;
    int srcLen = wideCount;
    if (srcLen < 0) { srcLen = 0; while (wide[srcLen]) srcLen++; srcLen++; }
    int out = 0;

    for (int i = 0; i < srcLen; i++) {
        unsigned int cpval = wide[i];
        char buf[4]; int n;
        if (cp == CP_UTF8 && cpval >= 0x80) {
            if (cpval < 0x800) {
                buf[0] = (char)(0xC0 | (cpval >> 6));
                buf[1] = (char)(0x80 | (cpval & 0x3F)); n = 2;
            } else {
                buf[0] = (char)(0xE0 | (cpval >> 12));
                buf[1] = (char)(0x80 | ((cpval >> 6) & 0x3F));
                buf[2] = (char)(0x80 | (cpval & 0x3F)); n = 3;
            }
        } else {
            buf[0] = (char)(cpval > 0xFF ? '?' : cpval); n = 1;
        }
        if (mbCount > 0) {
            if (out + n > mbCount) return 0;
            for (int k = 0; k < n; k++) mb[out + k] = buf[k];
        }
        out += n;
    }
    return out;
}

/* ===================================================================== */
/* File mapping (memfd-backed) -- true aliased mirror views              */
/* ===================================================================== */

/* Registry of active views: UnmapViewOfFile takes no length, so we must
 * recover the mapping length here for munmap. */
typedef struct { void *addr; size_t len; } w32_view;
static w32_view        s_views[512];
static pthread_mutex_t s_views_lock = PTHREAD_MUTEX_INITIALIZER;

void view_register(void *addr, size_t len)
{
    pthread_mutex_lock(&s_views_lock);
    for (int i = 0; i < 512; i++)
        if (!s_views[i].addr) { s_views[i].addr = addr; s_views[i].len = len; break; }
    pthread_mutex_unlock(&s_views_lock);
}

/* Non-destructive counterpart to view_take, and interior-aware: VirtualQuery
 * is asked about addresses *within* a region at least as often as about its
 * base -- a translated guest VA lands in the middle of the 64 MB window.
 * Picks the containing region and reports where it starts. */
int view_lookup(const void *addr, void **base_out, size_t *len_out)
{
    int found = 0;
    pthread_mutex_lock(&s_views_lock);
    for (int i = 0; i < 512; i++) {
        if (!s_views[i].addr)
            continue;
        uintptr_t lo = (uintptr_t)s_views[i].addr;
        uintptr_t hi = lo + s_views[i].len;
        if ((uintptr_t)addr >= lo && (uintptr_t)addr < hi) {
            if (base_out) *base_out = s_views[i].addr;
            if (len_out)  *len_out  = s_views[i].len;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&s_views_lock);
    return found;
}

size_t view_take(const void *addr)
{
    size_t len = 0;
    pthread_mutex_lock(&s_views_lock);
    for (int i = 0; i < 512; i++)
        if (s_views[i].addr == addr) { len = s_views[i].len; s_views[i].addr = NULL; break; }
    pthread_mutex_unlock(&s_views_lock);
    return len;
}

/* An unnamed file descriptor that ftruncate and mmap both accept. Linux has
 * memfd_create for this; elsewhere an immediately-unlinked temp file does. */
static int anon_map_fd(const char *name)
{
#if defined(__APPLE__)
    static volatile LONG map_counter = 0;
    /* The pid keeps two instances apart: with a bare counter, both open
     * "/xbox_map_1" and the second O_EXCL loses. macOS caps the name at 31. */
    char shm_name[32];
    LONG seq = InterlockedIncrement(&map_counter);
    const char *base = name ? name : "xbox_map";
    snprintf(shm_name, sizeof(shm_name), "/%.12s_%d_%ld", base, (int)getpid(), seq);
    int fd = shm_open(shm_name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd >= 0) shm_unlink(shm_name);
    return fd;
#else
    return memfd_create(name ? name : "xbox_map", 0);
#endif
}

HANDLE CreateFileMappingA(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect,
                          DWORD maxSizeHigh, DWORD maxSizeLow, LPCSTR name)
{
    (void)file; (void)sa; (void)protect;
    SIZE_T size = ((SIZE_T)maxSizeHigh << 32) | maxSizeLow;
    if (size == 0) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }

    int fd = anon_map_fd(name);
    if (fd < 0) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    if (ftruncate(fd, (off_t)size) != 0) {
        close(fd);
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return NULL;
    }

    w32_object *o = obj_alloc(K_FILEMAP);
    o->fd       = fd;
    o->map_size = size;
    return (HANDLE)o;
}

HANDLE CreateFileMappingW(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD protect,
                          DWORD maxSizeHigh, DWORD maxSizeLow, LPCWSTR name)
{
    (void)name;
    return CreateFileMappingA(file, sa, protect, maxSizeHigh, maxSizeLow, NULL);
}

LPVOID MapViewOfFileEx(HANDLE mapping, DWORD access, DWORD offHigh, DWORD offLow,
                       SIZE_T count, LPVOID baseAddr)
{
    w32_object *o = (w32_object *)mapping;
    if (!o || o->kind != K_FILEMAP) { SetLastError(ERROR_INVALID_HANDLE); return NULL; }

    off_t  off = ((off_t)offHigh << 32) | offLow;
    SIZE_T len = count ? count : (o->map_size - (SIZE_T)off);
    int prot   = PROT_READ | ((access != FILE_MAP_READ) ? PROT_WRITE : 0);
    int flags  = MAP_SHARED;

    /* Win32 MapViewOfFileEx *fails* when the requested address is unavailable.
     * Plain MAP_FIXED does the opposite: it silently unmaps whatever is there
     * and succeeds. The Xbox memory model asks for 28 mirror views at computed
     * addresses, so with a base the OS chose rather than one we picked, that
     * difference is the process quietly destroying its own libraries and heap
     * and dying somewhere unrelated a moment later. */
    if (baseAddr) {
#if defined(__linux__) || defined(__APPLE__)
        if (gw_placeholder(baseAddr, len)) {
            flags |= MAP_FIXED;          /* replaces our placeholder only */
            gw_mark(baseAddr, len, 0);
        } else
#endif
#if defined(MAP_FIXED_NOREPLACE)
        flags |= MAP_FIXED_NOREPLACE;
#elif defined(__APPLE__)
        /* Darwin has no MAP_FIXED_NOREPLACE. Claim the range first with
         * mach_vm_map(VM_FLAGS_FIXED), which refuses rather than displaces;
         * MAP_FIXED below can then only replace the placeholder we now own. */
        if (mach_map_fixed(baseAddr, len, PROT_READ | PROT_WRITE) == MAP_FAILED) {
            SetLastError(ERROR_INVALID_ADDRESS);
            return NULL;
        }
        flags |= MAP_FIXED;
#else
        flags |= MAP_FIXED;
#endif
    }

    void *p = mmap(baseAddr, len, prot, flags, o->fd, off);
    if (p == MAP_FAILED) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
    if (baseAddr && p != baseAddr) {
        /* MAP_FIXED_NOREPLACE hands back a different address instead of
         * failing on some kernels; treat that as the refusal it means. */
        munmap(p, len);
        SetLastError(ERROR_INVALID_ADDRESS);
        return NULL;
    }
    view_register(p, len);
    return p;
}

LPVOID MapViewOfFile(HANDLE mapping, DWORD access, DWORD offHigh, DWORD offLow, SIZE_T count)
{
    return MapViewOfFileEx(mapping, access, offHigh, offLow, count, NULL);
}

BOOL UnmapViewOfFile(LPCVOID baseAddr)
{
    size_t len = view_take(baseAddr);
    if (len == 0) return FALSE;
    return munmap((void *)baseAddr, len) == 0;
}

/* ===================================================================== */
/* VirtualQuery                                                           */
/* ===================================================================== */

/*
 * Answers from the view registry rather than from a constant.
 *
 * This used to report RegionSize 0x1000, MEM_COMMIT, PAGE_READWRITE and
 * AllocationBase NULL for every address it was handed, mapped or not. Four
 * kernel entry points are built on it, and one of them chooses a deallocator
 * with it: MmFreeContiguousMemory frees via VirtualFree only when
 * AllocationBase equals the pointer, so a hardcoded NULL sent every
 * contiguous buffer -- all of which come from VirtualAlloc, i.e. mmap -- to
 * _aligned_free, which is free(). The allocator aborts on the foreign
 * pointer. MmQueryAllocationSize answered 0x1000 for everything and
 * NtQueryVirtualMemory called unmapped addresses committed and readable.
 *
 * Everything the shim maps -- VirtualAlloc and MapViewOfFileEx alike -- is in
 * the registry, so it can answer for exactly the memory it owns and say
 * MEM_FREE for the rest. Saying MEM_FREE for an address it did not map is the
 * honest answer: a host heap pointer is not a Win32 reservation, and the
 * callers that branch on this want to know which allocator owns the pointer.
 */
SIZE_T VirtualQuery(LPCVOID address, PMEMORY_BASIC_INFORMATION buffer, SIZE_T length)
{
    if (!buffer || length < sizeof(*buffer)) return 0;
    memset(buffer, 0, sizeof(*buffer));

    void  *base = NULL;
    size_t len  = 0;

    if (!view_lookup(address, &base, &len)) {
        /* Not ours. Report it free rather than inventing a committed page. */
        buffer->BaseAddress    = (PVOID)address;
        buffer->AllocationBase = NULL;
        buffer->RegionSize     = 0;
        buffer->State          = MEM_FREE;
        buffer->Protect        = PAGE_NOACCESS;
        buffer->Type           = 0;
        return sizeof(*buffer);
    }

    buffer->BaseAddress      = (PVOID)address;
    buffer->AllocationBase   = base;
    buffer->AllocationProtect = PAGE_READWRITE;
    /* From the queried address to the end of the region, which is what Win32
     * reports and what callers sizing a copy out of it depend on. */
    buffer->RegionSize       = len - (size_t)((uintptr_t)address - (uintptr_t)base);
    buffer->State            = MEM_COMMIT;
    buffer->Protect          = PAGE_READWRITE;
    buffer->Type             = MEM_PRIVATE;
    return sizeof(*buffer);
}

BOOL GlobalMemoryStatusEx(LPMEMORYSTATUSEX b)
{
    if (!b) return FALSE;
#if defined(__APPLE__)
    /* Darwin has no sysinfo(2): physical memory comes from sysctl hw.memsize,
     * swap from vm.swapusage, the free page count from the Mach VM statistics. */
    uint64_t memsize = 0;
    size_t   len     = sizeof(memsize);
    int oid_memsize[] = { CTL_HW, HW_MEMSIZE };
    if (sysctl(oid_memsize, 2, &memsize, &len, NULL, 0) != 0) return FALSE;

    vm_size_t page = 0;
    if (host_page_size(mach_host_self(), &page) != KERN_SUCCESS) page = 4096;

    vm_statistics64_data_t vm;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    ULONGLONG avail = 0;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          (host_info64_t)&vm, &count) == KERN_SUCCESS)
        avail = ((ULONGLONG)vm.free_count + vm.inactive_count) * (ULONGLONG)page;

    struct xsw_usage swap;
    len = sizeof(swap);
    int oid_swapusage[] = { CTL_VM, VM_SWAPUSAGE };
    if (sysctl(oid_swapusage, 2, &swap, &len, NULL, 0) != 0)
        memset(&swap, 0, sizeof(swap));

    b->ullTotalPhys     = (ULONGLONG)memsize;
    b->ullAvailPhys     = avail;
    b->ullTotalPageFile = b->ullTotalPhys + (ULONGLONG)swap.xsu_total;
    b->ullAvailPageFile = b->ullAvailPhys + (ULONGLONG)swap.xsu_avail;
#else
    struct sysinfo si;
    if (sysinfo(&si) != 0) return FALSE;

    ULONGLONG unit = si.mem_unit ? si.mem_unit : 1;
    b->ullTotalPhys     = (ULONGLONG)si.totalram  * unit;
    b->ullAvailPhys     = (ULONGLONG)si.freeram   * unit;
    b->ullTotalPageFile = b->ullTotalPhys + (ULONGLONG)si.totalswap * unit;
    b->ullAvailPageFile = b->ullAvailPhys + (ULONGLONG)si.freeswap  * unit;
#endif
    b->ullTotalVirtual  = b->ullTotalPhys;
    b->ullAvailVirtual  = b->ullAvailPhys;
    b->ullAvailExtendedVirtual = 0;
    b->dwMemoryLoad = b->ullTotalPhys
        ? (DWORD)(100 - (b->ullAvailPhys * 100 / b->ullTotalPhys)) : 0;
    return TRUE;
}

/* ===================================================================== */
/* Aligned allocation                                                     */
/* ===================================================================== */

void *_aligned_malloc(SIZE_T size, SIZE_T alignment)
{
    if (alignment < sizeof(void *)) alignment = sizeof(void *);
    /* round alignment up to a power of two */
    SIZE_T a = sizeof(void *);
    while (a < alignment) a <<= 1;
    void *p = NULL;
    if (posix_memalign(&p, a, size ? size : 1) != 0) return NULL;
    return p;
}

void _aligned_free(void *ptr) { free(ptr); }

/* ===================================================================== */
/* Case-insensitive string compare                                        */
/* ===================================================================== */

int _stricmp(const char *a, const char *b)            { return strcasecmp(a, b); }
int _strnicmp(const char *a, const char *b, SIZE_T n) { return strncasecmp(a, b, n); }

/* ===================================================================== */
/* Wide-string helpers (16-bit Xbox WCHAR)                                */
/* ===================================================================== */

SIZE_T xbox_wcslen(const WCHAR *s)
{
    SIZE_T n = 0;
    if (s) while (s[n]) n++;
    return n;
}

int xbox_wcsncmp(const WCHAR *a, const WCHAR *b, SIZE_T n)
{
    for (SIZE_T i = 0; i < n; i++) {
        if (a[i] != b[i]) return (int)a[i] - (int)b[i];
        if (a[i] == 0)    return 0;
    }
    return 0;
}

WCHAR *xbox_wcscat(WCHAR *dst, const WCHAR *src)
{
    SIZE_T d = xbox_wcslen(dst), i = 0;
    while (src[i]) { dst[d + i] = src[i]; i++; }
    dst[d + i] = 0;
    return dst;
}

WCHAR *xbox_wcscpy(WCHAR *dst, const WCHAR *src)
{
    SIZE_T i = 0;
    while (src[i]) { dst[i] = src[i]; i++; }
    dst[i] = 0;
    return dst;
}

/* ===================================================================== */
/* Time conversion                                                        */
/* ===================================================================== */

BOOL SystemTimeToFileTime(const SYSTEMTIME *st, LPFILETIME ft)
{
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = st->wYear - 1900;
    tm.tm_mon  = st->wMonth - 1;
    tm.tm_mday = st->wDay;
    tm.tm_hour = st->wHour;
    tm.tm_min  = st->wMinute;
    tm.tm_sec  = st->wSecond;
    time_t t = timegm(&tm);
    ULONGLONG ticks = FILETIME_EPOCH_DIFF
                    + (ULONGLONG)t * 10000000ULL
                    + (ULONGLONG)st->wMilliseconds * 10000ULL;
    ft->dwLowDateTime  = (DWORD)(ticks & 0xFFFFFFFFULL);
    ft->dwHighDateTime = (DWORD)(ticks >> 32);
    return TRUE;
}

BOOL FileTimeToSystemTime(const FILETIME *ft, LPSYSTEMTIME st)
{
    ULONGLONG ticks = ((ULONGLONG)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
    if (ticks < FILETIME_EPOCH_DIFF) { memset(st, 0, sizeof(*st)); return FALSE; }
    ULONGLONG since = ticks - FILETIME_EPOCH_DIFF;
    time_t t = (time_t)(since / 10000000ULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    fill_systemtime(st, &tm, (long)((since % 10000000ULL) * 100ULL));
    return TRUE;
}

/* ===================================================================== */
/* Exception handling (compile-shim -- SEH not yet emulated on Linux)     */
/* ===================================================================== */

VOID RtlUnwind(PVOID TargetFrame, PVOID TargetIp,
               PEXCEPTION_RECORD ExceptionRecord, PVOID ReturnValue)
{
    (void)TargetFrame; (void)TargetIp; (void)ExceptionRecord; (void)ReturnValue;
    /* TODO: Windows SEH unwinding is not yet emulated on Linux. */
}

VOID RaiseException(DWORD code, DWORD flags, DWORD nargs, const ULONG_PTR *args)
{
    (void)flags; (void)nargs; (void)args;
    fprintf(stderr, "[win32_compat] RaiseException(0x%08X): SEH not emulated\n", code);
    /* TODO: on Windows this does not return; SEH dispatch unimplemented. */
}

PVOID AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler)
{ (void)First; (void)Handler; return NULL; }   /* TODO: wire to sigaction */
ULONG RemoveVectoredExceptionHandler(PVOID h) { (void)h; return 1; }

#endif /* !_WIN32 */

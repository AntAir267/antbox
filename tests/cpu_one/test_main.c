/*
 * Guest threads on the one guest CPU (kernel_cpu.c, RECOMP_CPU=one).
 *
 * The test's threads stand in for guest threads: C between the runtime's
 * entry points is their guest code, back_edge() a loop back edge, call()
 * a kernel call. Each case is ordered by the scheduler's own rules, not by
 * timing; where a case waits for the clock thread it waits for the outcome.
 *  - a thread below the owner's priority does not run until the owner blocks;
 *  - a thread raised above the owner takes the CPU at the owner's next back
 *    edge, and again when its blocking call returns;
 *  - a thread created suspended waits for its resume; a thread that suspends
 *    itself stops there; a resume with nothing suspended does nothing;
 *  - four threads' unlocked read-modify-writes lose nothing, and no two are
 *    ever in guest code at once;
 *  - at the quantum's end an equal thread gets a turn;
 *  - an owner stuck in a call that should not block loses the CPU;
 *  - a routine a bridge runs inside a blocking call runs with the CPU;
 *  - a game's own blocking host code gives the CPU up for its length;
 *  - a wait with a zero timeout, or on an object already signalled, keeps
 *    the CPU;
 *  - a thread woken above the owner through the runtime's signal runs before
 *    the signalling call returns; one woken below does not;
 *  - a spinning thread stops when it is suspended, by the owner or by a
 *    thread inside a blocking call;
 *  - a thread created suspended is found by any of its handles before it
 *    has run, and not by a handle value that named another thread;
 *  - a poll loop on RAM keeps strict priority; one on a device register
 *    the model answers slowly (the PFB flush bit) lets a lower thread run,
 *    and the owner takes the CPU back from it by priority (8cd1aa24);
 *  - D3D's patch list (a cmpxchg chain against a routine's two plain moves)
 *    loses no record: a device line's routine runs only on the owner.
 * A watchdog fails the test instead of hanging it.
 *
 * From rtaranu/xboxrecomp 847b2963 (MIT; NOTICE), adapted: this kernel has
 * no xbox_GuestCpu* layer, so the cases call kernel_cpu.c's entry points as
 * the kernel thunk does, and the switch is set through recomp_env.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <stdio.h>
#ifdef _WIN32
#include <mmsystem.h>   /* timeBeginPeriod */
#endif
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
/* A spin the compiler keeps (the POSIX shim has no YieldProcessor). */
static volatile int s_spin_sink;
#define YieldProcessor() ((void)s_spin_sink++)
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        failures++;
}

static int32_t word(void)
{
    return (int32_t)InterlockedCompareExchange(
        (volatile LONG *)&g_xbox_guest_cpu_preempt, 0, 0);
}

static void back_edge(uint32_t va)
{
    if (word())
        xbox_CpuPreempt(va);
}

#define ORD_DELAY 99    /* KeDelayExecutionThread */
#define ORD_READ  219   /* NtReadFile: gives the CPU up at its entry */
#define ORD_PLAIN 1     /* a call that returns at once */

/* A kernel call that sleeps on the host. */
static void call_sleep(uint32_t ordinal, DWORD ms)
{
    int held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL, ordinal);

    if (ordinal == ORD_DELAY)
        xbox_CpuSleep(ms == 0);     /* as xbox_KeDelayExecutionThread does */
    Sleep(ms);
    if (held)
        xbox_CpuAcquire();
}

/* A wait as the kernel's wait functions make it. */
static DWORD call_wait_ms(HANDLE h, DWORD ms)
{
    int held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL, 159);
    DWORD r = xbox_CpuWait(&h, 1, FALSE, ms, FALSE);

    if (held)
        xbox_CpuAcquire();
    return r;
}

static void call_wait(uint32_t ordinal, HANDLE h)
{
    (void)ordinal;
    call_wait_ms(h, INFINITE);
}

/* A call that blocks on the host without saying so. */
static void call_stuck(uint32_t ordinal, HANDLE h)
{
    int held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL, ordinal);

    WaitForSingleObject(h, INFINITE);
    if (held)
        xbox_CpuAcquire();
}

/* A set event as the kernel's NtSetEvent makes it. */
static void call_set(HANDLE h)
{
    int held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL, ORD_PLAIN);

    SetEvent(h);
    xbox_CpuSignalled(h, 0, 0);
    if (held)
        xbox_CpuAcquire();
}

typedef struct {
    int id;
    void (*body)(void);
} Start;

static DWORD WINAPI thread_main(LPVOID p)
{
    Start *s = (Start *)p;

    xbox_CpuThreadAdopt(s->id);
    xbox_CpuJoin();
    s->body();
    xbox_CpuPart();
    return 0;
}

/* As the thread bridge does it: the slot first, then the host thread. */
static HANDLE spawn(Start *s, void (*body)(void), int suspended)
{
    HANDLE th;

    s->body = body;
    s->id = xbox_CpuThreadCreate(suspended);
    th = CreateThread(NULL, 0, thread_main, s, 0, NULL);
    xbox_CpuThreadBind(s->id, th);
    return th;
}

static DWORD WINAPI watchdog(LPVOID p)
{
    (void)p;
    Sleep(30000);
    printf("  watchdog: the test hung\n");
    fflush(stdout);
    ExitProcess(2);
    return 0;
}

/* ── Below the owner ─────────────────────────────────────── */

static volatile LONG a_ran;
static void a_body(void) { a_ran = 1; }

static void case_below(void)
{
    Start s;
    HANDLE th = spawn(&s, a_body, 0);
    ULONGLONG t0 = GetTickCount64();

    while (GetTickCount64() - t0 < 60)      /* three quanta of back edges */
        back_edge(0x1000);
    check(!a_ran, "a thread below the owner waits while the owner runs");
    call_wait(159, th);
    check(a_ran, "it runs when the owner blocks");
    CloseHandle(th);
}

/* ── Above the owner ─────────────────────────────────────── */

static volatile LONG b_stage;
static HANDLE b_go;
static void b_body(void)
{
    b_stage = 1;
    call_wait(159, b_go);
    b_stage = 2;
}

static void case_above(void)
{
    Start s;
    HANDLE th;
    int prev = 99;

    b_go = CreateEventA(NULL, FALSE, FALSE, NULL);
    th = spawn(&s, b_body, 0);
    check(xbox_CpuSetPriority(th, 5, &prev) && prev == 0,
          "a priority is set through the thread's handle");
    check(!b_stage && word(), "raised above the owner: it waits for a safe point");
    back_edge(0x2000);
    check(b_stage == 1, "it runs at the owner's next back edge, until it blocks");
    SetEvent(b_go);
    while (!word())
        ;                                   /* its wait returns on the host */
    check(b_stage == 1, "woken above the owner: not before a safe point");
    back_edge(0x2004);
    check(b_stage == 2, "and at the back edge it runs to its end");
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
    CloseHandle(b_go);
}

/* ── Suspend counts ──────────────────────────────────────── */

static volatile LONG c_stage;
static void c_body(void)
{
    unsigned long prev;
    int held;

    c_stage = 1;
    held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL, 231);
    xbox_CpuSuspend(GetCurrentThread(), &prev);
    if (held)
        xbox_CpuAcquire();
    c_stage = 2;
}

static void case_suspend(void)
{
    Start s;
    HANDLE th = spawn(&s, c_body, 1);
    unsigned long prev = 99;

    call_sleep(ORD_DELAY, 30);
    check(!c_stage, "created suspended: it does not run");
    check(xbox_CpuResume(th, &prev) && prev == 1, "the resume reports a count of one");
    while (c_stage != 1)
        call_sleep(ORD_DELAY, 1);
    call_sleep(ORD_DELAY, 30);
    check(c_stage == 1, "a thread that suspends itself stops there");
    check(xbox_CpuResume(th, &prev) && prev == 1, "its resume reports a count of one");
    call_wait(159, th);
    check(c_stage == 2, "and it runs on");
    CloseHandle(th);
}

/* ── Read-modify-writes ──────────────────────────────────── */

#define D_THREADS 4
#define D_ROUNDS  200000
static volatile LONG d_inside, d_overlap;
static long d_counter;
static void d_body(void)
{
    int i;

    for (i = 0; i < D_ROUNDS; i++) {
        long v;

        if (InterlockedIncrement(&d_inside) != 1)
            d_overlap = 1;
        v = d_counter;
        d_counter = v + 1;
        InterlockedDecrement(&d_inside);
        back_edge(0x3000);
        if (i % 50000 == 49999)
            call_sleep(238, 0);             /* NtYieldExecution */
    }
}

static void case_counter(void)
{
    Start s[D_THREADS];
    HANDLE th[D_THREADS];
    XboxCpuStats st;
    int i;

    xbox_CpuStatsGet(&st, 1);
    for (i = 0; i < D_THREADS; i++)
        th[i] = spawn(&s[i], d_body, 0);
    for (i = 0; i < D_THREADS; i++) {
        call_wait(159, th[i]);
        CloseHandle(th[i]);
    }
    xbox_CpuStatsGet(&st, 0);
    check(d_counter == (long)D_THREADS * D_ROUNDS,
          "four threads' unlocked increments lose nothing");
    check(!d_overlap, "no two threads were in guest code at once");
    check(st.switches >= D_THREADS, "and they took turns");
}

/* ── The quantum ─────────────────────────────────────────── */

static volatile LONG e_ran;
static void e_body(void) { e_ran = 1; }

static void case_quantum(void)
{
    Start s;
    HANDLE th = spawn(&s, e_body, 0);

    while (!e_ran)
        back_edge(0x4000);                  /* no kernel call: only the clock */
    check(e_ran, "at the quantum's end an equal thread gets a turn");
    call_wait(159, th);
    CloseHandle(th);
}

/* ── A call that should not block ────────────────────────── */

static HANDLE f_ev;
static void f_body(void) { SetEvent(f_ev); }

static void case_taken(void)
{
    Start s;
    HANDLE th;
    XboxCpuStats st;

    f_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    xbox_CpuStatsGet(&st, 1);
    th = spawn(&s, f_body, 0);
    call_stuck(ORD_PLAIN, f_ev);            /* only the other thread ends it */
    xbox_CpuStatsGet(&st, 0);
    check(st.taken == 1 && st.taken_ordinal == ORD_PLAIN,
          "an owner stuck in a plain call loses the CPU, and it is counted");
    check(xbox_CpuHeld(), "and has it back when the call returns");
    call_wait(159, th);
    CloseHandle(th);
    CloseHandle(f_ev);
}

/* ── A routine inside a blocking call ────────────────────── */

static void case_callback(void)
{
    int held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL, ORD_READ), took;

    check(held && !xbox_CpuHeld(), "a blocking call gives the CPU up");
    took = xbox_CpuEnterCallback();
    check(took && xbox_CpuHeld(), "a routine the bridge runs holds it");
    xbox_CpuLeaveCallback(took);
    check(!xbox_CpuHeld(), "and gives it back to the call");
    xbox_CpuAcquire();
    check(xbox_CpuHeld(), "the call's return takes it again");
    took = xbox_GuestHostCallEnter();
    check(took && !xbox_CpuHeld(), "a game's blocking host code gives it up");
    xbox_GuestHostCallLeave(took);
    check(xbox_CpuHeld(), "and takes it back");
}

/* ── Waits that do not block, and wakes through the runtime ─ */

static HANDLE g_ev;
static volatile LONG g_stage;
static void g_body(void)
{
    g_stage = 1;
    call_wait(159, g_ev);
    g_stage = 2;
}

static void case_wake(void)
{
    Start s;
    HANDLE th, ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    XboxCpuStats st;
    int prev, where;

    xbox_CpuStatsGet(&st, 1);
    check(call_wait_ms(ev, 0) == WAIT_TIMEOUT, "a wait with a zero timeout times out");
    SetEvent(ev);
    check(call_wait_ms(ev, INFINITE) == WAIT_OBJECT_0,
          "a wait on a signalled object returns");
    xbox_CpuStatsGet(&st, 0);
    check(st.blocks == 0, "and neither gave the CPU up");
    CloseHandle(ev);

    for (where = 0; where < 2; where++) {   /* the waiter above, then below */
        long sleeps = 0;

        g_stage = 0;
        g_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
        xbox_CpuStatsGet(&st, 1);
        th = spawn(&s, g_body, 0);
        xbox_CpuSetPriority(th, where ? -1 : 5, &prev);
        do {                                /* until its wait gave the CPU up */
            call_sleep(ORD_DELAY, 1);
            sleeps++;
            xbox_CpuStatsGet(&st, 0);
        } while (st.blocks <= sleeps);
        xbox_CpuStatsGet(&st, 1);
        call_set(g_ev);
        if (where)
            check(g_stage == 1, "woken below the owner: the owner goes on first");
        else
            check(g_stage == 2,
                  "woken above the owner: it ran before the set returned");
        xbox_CpuStatsGet(&st, 0);
        check(st.settles == 1 && st.settle_misses == 0,
              "the set waited for its waiter to come back");
        call_wait(159, th);
        CloseHandle(th);
        CloseHandle(g_ev);
    }
}

/* A waiter that is back from its host wait before the signalling call
 * looks (sweep L384, rtaranu 47ff7176): counted from xbox_CpuSignalBegin,
 * taken before the host signal, so the set still waits for it. Before,
 * the look came after the signal and found nobody waiting. */
#ifndef _WIN32
/* So the case builds against a runtime without it (to see it fail there). */
__attribute__((weak)) void xbox_CpuSignalBegin(HANDLE h) { (void)h; }
#endif

static void case_wake_early(void)
{
    Start s;
    HANDLE th;
    XboxCpuStats st;
    int prev, held;
    long sleeps = 0;

    g_stage = 0;
    g_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    xbox_CpuStatsGet(&st, 1);
    th = spawn(&s, g_body, 0);
    /* Below the owner, so the clock does not hand it the CPU while the
     * owner sleeps on the host inside the call (that would end the call's
     * order-keeping before Signalled looks). */
    xbox_CpuSetPriority(th, -1, &prev);
    do {
        call_sleep(ORD_DELAY, 1);
        sleeps++;
        xbox_CpuStatsGet(&st, 0);
    } while (st.blocks <= sleeps);
    xbox_CpuStatsGet(&st, 1);
    held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL, ORD_PLAIN);
    /* At DISPATCH, so the clock does not take the CPU from a call that
     * sits this long (CPU_TAKE_MS). */
    xbox_CpuIrql(2);
    xbox_CpuSignalBegin(g_ev);
    SetEvent(g_ev);
    Sleep(50);                      /* its host wait has returned by now */
    xbox_CpuSignalled(g_ev, 0, 0);
    xbox_CpuIrql(0);
    if (held)
        xbox_CpuAcquire();
    xbox_CpuStatsGet(&st, 0);
    check(st.settles == 1 && st.settle_misses == 0,
          "a waiter back before the set looked is still waited for");
    call_wait(159, th);
    CloseHandle(th);
    CloseHandle(g_ev);
}

/* ── A lower thread suspended while it spins ─────────────── */

static volatile LONG h_count, h_stop;
static void h_body(void)
{
    while (!h_stop) {
        h_count++;
        back_edge(0x5000);
    }
}

static void case_suspend_spinner(void)
{
    Start s;
    HANDLE th = spawn(&s, h_body, 0);
    unsigned long n;
    LONG c0, c1, c2;
    int prev;

    xbox_CpuSetPriority(th, -1, &prev);
    call_sleep(ORD_DELAY, 30);
    c0 = h_count;
    xbox_CpuSuspend(th, &n);
    call_sleep(ORD_DELAY, 30);
    c1 = h_count;
    call_sleep(ORD_DELAY, 30);
    c2 = h_count;
    check(c0 > 0, "a lower thread spins while the owner sleeps");
    check(c1 == c2, "suspended, it stops");
    xbox_CpuResume(th, &n);
    call_sleep(ORD_DELAY, 30);
    check(h_count != c2, "resumed, it goes on");
    {   /* suspended while it owns the CPU, by a thread in a blocking call */
        int held = xbox_CpuRelease(XBOX_GUEST_CPU_KERNEL, ORD_READ);

        Sleep(5);
        xbox_CpuSuspend(th, &n);
        Sleep(30);
        c1 = h_count;
        Sleep(30);
        c2 = h_count;
        xbox_CpuResume(th, &n);
        if (held)
            xbox_CpuAcquire();
        check(c1 == c2, "suspended while it runs, it stops at a back edge");
    }
    h_stop = 1;
    call_wait(159, th);
    CloseHandle(th);
}

/* ── A thread named by another handle before it has run ──── */

static volatile LONG i_ran;
static void i_body(void) { i_ran = 1; }

static void case_early_handle(void)
{
    Start s;
    HANDLE th, dup = NULL;
    unsigned long n = 99;

    s.body = i_body;
    s.id = xbox_CpuThreadCreate(1);
    th = CreateThread(NULL, 0, thread_main, &s, CREATE_SUSPENDED, NULL);
    xbox_CpuThreadBind(s.id, th);
    DuplicateHandle(GetCurrentProcess(), th, GetCurrentProcess(), &dup, 0,
                    FALSE, DUPLICATE_SAME_ACCESS);
    check(xbox_CpuResume(dup, &n) && n == 1,
          "a thread that has not run yet is resumed through another handle");
    ResumeThread(th);
    call_wait(159, th);
    check(i_ran, "and it runs");
    CloseHandle(dup);
    CloseHandle(th);
}

/* ── A handle value that named another living thread ─────── */

static HANDLE j_go;
static volatile LONG j_ran;
static void j_wait_body(void) { call_wait(159, j_go); }
static void j_body(void) { j_ran = 1; }

static void case_stale_handle(void)
{
    Start a, b;
    HANDLE tha, keep = NULL, thb;
    unsigned long n = 99;

    j_go = CreateEventA(NULL, TRUE, FALSE, NULL);
    tha = spawn(&a, j_wait_body, 0);
    DuplicateHandle(GetCurrentProcess(), tha, GetCurrentProcess(), &keep, 0,
                    FALSE, DUPLICATE_SAME_ACCESS);
    CloseHandle(tha);
    thb = spawn(&b, j_body, 1);
    /* Windows hands the closed value out again at once; the POSIX shim may
     * not, and then the case still checks the resume, without the reuse. */
    if (thb == tha)
        check(1, "a new thread gets the value of a living thread's closed handle");
    else
        printf("  %-66s %s\n", "(the host did not reuse the closed handle's value)", "--");
    check(xbox_CpuResume(thb, &n) && n == 1, "its resume reaches the new thread");
    call_wait(159, thb);
    check(j_ran, "and it runs");
    call_set(j_go);
    call_wait(159, keep);
    CloseHandle(thb);
    CloseHandle(keep);
    CloseHandle(j_go);
}

/* ── Polls: RAM at strict priority, a slow device register yields ── */

#define PFB_FLUSH_VA 0xFD100410u        /* on the device list */
#define RAM_VA       0x00100000u

static void poll_edge(uint32_t va, uint32_t addr)
{
    if (word() | (int32_t)InterlockedCompareExchange(
            (volatile LONG *)&g_xbox_guest_cpu_ready, 0, 0))
        xbox_CpuPoll(va, addr);
}

static volatile LONG k_ran, k_stop, k_spinning;
static void k_once(void) { k_ran = 1; }
static void k_spin(void)
{
    k_spinning = 1;
    while (!k_stop)
        back_edge(0x2100);
}

static void case_device_poll(void)
{
    Start s, s2;
    HANDLE th;
    ULONGLONG t0;
    XboxCpuStats st;

    th = spawn(&s, k_once, 0);
    t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 60)
        poll_edge(0x2000, RAM_VA);
    check(!k_ran, "a poll of RAM keeps strict priority: the lower thread waits");
    xbox_CpuStatsGet(&st, 1);
    t0 = GetTickCount64();
    while (!k_ran && GetTickCount64() - t0 < 2000)
        poll_edge(0x2004, PFB_FLUSH_VA);
    check(k_ran, "a poll of the PFB flush bit gives the CPU to the lower thread");
    call_wait(159, th);
    CloseHandle(th);

    /* A lower thread that never blocks: the owner is back by priority at
     * its back edge once the wait ends (the 1 ms cap here). */
    th = spawn(&s2, k_spin, 0);
    t0 = GetTickCount64();
    while (!k_spinning && GetTickCount64() - t0 < 2000)
        poll_edge(0x2004, PFB_FLUSH_VA);
    check(k_spinning && !k_stop,
          "the owner takes the CPU back from a lower thread that spins");
    xbox_CpuStatsGet(&st, 0);
    check(st.dev_waits >= 2, "the device waits are counted");
    k_stop = 1;
    call_wait(159, th);
    CloseHandle(th);
}

/* ── D3D's patch list (reduced; branch fable's tests/irq_exclusive) ── */

/* The thread chains a record with a cmpxchg from 0 and trusts the pending
 * routine to find it; the routine reads the link and clears it with two
 * plain moves. A routine run beside the thread loses a record chained
 * between the moves. On the CPU it runs only at the owner's safe points. */
static volatile LONG p_link, p_chained, p_consumed, p_stop, p_posts;
extern ptrdiff_t g_xbox_mem_offset;

static void p_routine(void)
{
    LONG x = p_link;                    /* mov eax, [link] */
    int i;

    for (i = 0; i < 64; i++)            /* the routine's work between */
        YieldProcessor();
    p_link = 0;                         /* mov [link], ... */
    if (x)
        p_consumed++;
}

/* A device model raising its line, from its own host thread. */
static DWORD WINAPI p_device(LPVOID p)
{
    int i;

    (void)p;
    while (!p_stop) {
        if (xbox_IrqPost(XBOX_IRQ_APU) != XBOX_IRQ_POSTED)
            InterlockedIncrement(&p_posts);     /* never under one */
        for (i = 0; i < 2000; i++)
            YieldProcessor();
    }
    return 0;
}

static void case_patch_list(void)
{
    XboxIrqStats st;
    HANDLE dev;
    ULONGLONG t0;
    LONG i;

    /* A routine runs on a worker stack, which the holder saves around it. */
    g_xbox_mem_offset = (ptrdiff_t)VirtualAlloc(NULL, 16u << 20,
                                                MEM_RESERVE | MEM_COMMIT,
                                                PAGE_READWRITE);
    g_fs_base = 0;                      /* IRQL off the KPCR */
    xbox_IrqSetHandler(XBOX_IRQ_APU, p_routine);
    xbox_IrqStatsGet(&st, 1);
    dev = CreateThread(NULL, 0, p_device, NULL, 0, NULL);
    t0 = GetTickCount64();
    for (i = 1; GetTickCount64() - t0 < 1000; i++) {
        back_edge(0x3000);
        if (InterlockedCompareExchange(&p_link, i, 0) == 0) {
            InterlockedIncrement(&p_chained);
            while (p_link == i && GetTickCount64() - t0 < 1000)
                back_edge(0x3004);
        }
    }
    p_stop = 1;
    WaitForSingleObject(dev, INFINITE);
    CloseHandle(dev);
    if (p_link)
        p_consumed++;                   /* the last may still wait */
    xbox_IrqStatsGet(&st, 1);
    xbox_IrqSetHandler(XBOX_IRQ_APU, NULL);
    printf("  (patch list: %ld chained, %ld routines on the owner)\n",
           (long)p_chained, st.on_holder[XBOX_IRQ_APU]);
    check(p_chained > 100 && p_chained == p_consumed,
          "D3D's patch list: no record lost, and the thread gets on");
    check(p_posts == 0 && st.forced[XBOX_IRQ_APU] == 0
          && st.ungated[XBOX_IRQ_APU] == 0,
          "every routine ran on the owner, none beside it");
}

int main(void)
{
    int prev;

#ifdef _WIN32
    timeBeginPeriod(1);
#endif
    recomp_env_set(RENV_CPU, "one");
    recomp_env_set(RENV_CPU_SETTLE_MS, "10000");  /* the order, not the time limit */
    CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
    xbox_CpuReloadConfig();
    xbox_IrqReloadConfig();
    check(xbox_CpuOne(), "cpu=one turns it on");
    xbox_CpuJoin();
    check(xbox_CpuHeld(), "the first thread owns the idle CPU");
    xbox_CpuSetPriority(GetCurrentThread(), 1, &prev);

    case_below();
    case_above();
    case_suspend();
    xbox_CpuSetPriority(GetCurrentThread(), 0, &prev);
    case_counter();
    case_quantum();
    case_taken();
    case_callback();
    case_wake();
    case_wake_early();
    case_suspend_spinner();
    case_early_handle();
    case_stale_handle();
    xbox_CpuSetPriority(GetCurrentThread(), 1, &prev);
    case_device_poll();
    xbox_CpuSetPriority(GetCurrentThread(), 0, &prev);
    case_patch_list();

    xbox_CpuPart();
    printf(failures ? "cpu-one FAIL (%d)\n" : "cpu-one PASS\n", failures);
    return failures != 0;
}

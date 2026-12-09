/*
 * kernel_timer_race: a re-armed kernel timer is never signalled by the
 * expiry of its previous arming.
 *
 * The timer thread takes a due one-shot out of its table under the timer
 * lock and signals the timer's event. KeSetTimerEx resets the event and arms
 * the table. Until the fix, the expiry signalled after dropping the lock and
 * the set reset before taking it, so a re-arm landing between the two was
 * signalled at once: armed for 10 s, it read signalled microseconds later,
 * and a thread waiting on it woke a whole period early. Now the reset, the
 * arming and the expiry's signal all happen under the lock (HP3-Recompiled's
 * order: Barthes-Recompiled/HP3-Recompiled ecd59ade, MIT).
 *
 * Shape: one thread plays the timer thread (xbox_kernel_fire_due_timers, a
 * pass at a time, back to back); the main thread arms the timer due at once,
 * waits a varying moment, re-arms it 10 s out, waits for two whole passes,
 * and looks at the timer's SignalState. It must read 0 every time. A long
 * shadow table (the timer's event is found by a linear scan, between the
 * expiry's table update and its signal) widens the window the old order
 * left open.
 *
 * The once-only start of the timer lock and thread (InitOnceExecuteOnce)
 * cannot be told apart from outside; it is covered only by this running.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;
int xbox_kernel_fire_due_timers(void);

enum {
    THUNK_VA   = 0x10000,
    STACK_VA   = 0x20000,
    TIMER_VA   = 0x40000,       /* the timer under test */
    FILL_VA    = 0x100000,      /* shadow-table filler, 40 bytes apart */
    FILLERS    = 3000,
    ROUNDS_MAX = 200000,
};
enum { T_INIT, T_SET, T_CANCEL };

static uint8_t *s_mem;
static volatile LONG s_passes, s_stop;

static uint32_t call(int slot, const uint32_t *args, int nargs)
{
    recomp_func_t fn = recomp_lookup_kernel(
        *(uint32_t *)(s_mem + THUNK_VA + 4u * (uint32_t)slot));
    uint32_t *sp = (uint32_t *)(s_mem + STACK_VA);
    int i;

    if (!fn) {
        printf("FAIL: thunk slot %d does not resolve\n", slot);
        exit(1);
    }
    sp[0] = 0xBEEF0001u;                  /* return address */
    for (i = 0; i < nargs; i++)
        sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    fn();
    if (g_esp != STACK_VA + 4u + 4u * (uint32_t)nargs) {
        printf("FAIL: slot %d popped %u bytes, expected %d\n",
               slot, g_esp - STACK_VA, 4 + 4 * nargs);
        exit(1);
    }
    return g_eax;
}

static void init_timer(uint32_t va)
{
    uint32_t a[2] = { va, 0 };            /* NotificationTimer */
    call(T_INIT, a, 2);
}

/* KeSetTimerEx(Timer, DueTime (100 ns, negative relative), Period 0, no
 * DPC); returns whether it was armed already. */
static uint32_t set_timer(uint32_t va, long long due)
{
    uint32_t a[5] = { va, (uint32_t)(unsigned long long)due,
                      (uint32_t)((unsigned long long)due >> 32), 0, 0 };
    return call(T_SET, a, 5);
}

static uint32_t cancel_timer(uint32_t va)
{
    uint32_t a[1] = { va };
    return call(T_CANCEL, a, 1);
}

static DWORD WINAPI timer_thread(LPVOID arg)
{
    (void)arg;
    while (!InterlockedCompareExchange(&s_stop, 0, 0)) {
        xbox_kernel_fire_due_timers();
        InterlockedIncrement(&s_passes);
    }
    return 0;
}

static void wait_passes(LONG n)
{
    LONG start = InterlockedCompareExchange(&s_passes, 0, 0);
    while (InterlockedCompareExchange(&s_passes, 0, 0) - start < n)
        ;
}

int main(void)
{
    uint8_t *mem;
    HANDLE th;
    unsigned rng = 12345u;
    long rounds = 0, took = 0, stale = 0;
    ULONGLONG t0;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) {
        printf("FAIL: no guest memory stand-in\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    s_mem = mem;
    *(uint32_t *)(mem + THUNK_VA + 0) = 0x80000000u | 113u;  /* KeInitializeTimerEx */
    *(uint32_t *)(mem + THUNK_VA + 4) = 0x80000000u | 150u;  /* KeSetTimerEx */
    *(uint32_t *)(mem + THUNK_VA + 8) = 0x80000000u |  97u;  /* KeCancelTimer */
    xbox_kernel_set_thunk_address(THUNK_VA, 3);
    xbox_kernel_bridge_init();

    for (i = 0; i < FILLERS; i++)
        init_timer(FILL_VA + 40u * (uint32_t)i);
    init_timer(TIMER_VA);

    if (cancel_timer(TIMER_VA) != 0) {
        printf("FAIL: KeCancelTimer before any KeSetTimer says it was set\n");
        return 1;
    }

    th = CreateThread(NULL, 0, timer_thread, NULL, 0, NULL);
    if (!th) {
        printf("FAIL: no timer thread\n");
        return 1;
    }

    t0 = GetTickCount64();
    while (rounds < ROUNDS_MAX && GetTickCount64() - t0 < 4000) {
        uint32_t was_set;
        volatile unsigned spin;

        set_timer(TIMER_VA, -1);              /* due at once */
        rng = rng * 1103515245u + 12345u;
        for (spin = (rng >> 16) & 0x3FF; spin; spin--)
            ;
        was_set = set_timer(TIMER_VA, -100000000LL);   /* 10 s out */
        wait_passes(2);
        if (!was_set)
            took++;                           /* the expiry got there first */
        if (*(volatile uint32_t *)(mem + TIMER_VA + 4) != 0)
            stale++;
        cancel_timer(TIMER_VA);
        rounds++;
    }
    InterlockedExchange(&s_stop, 1);
    WaitForSingleObject(th, INFINITE);

    printf("  %ld rounds, %ld with the expiry ahead of the re-arm, "
           "%ld re-arms signalled by the old expiry\n", rounds, took, stale);
    if (took == 0) {
        printf("FAIL: the expiry never got ahead of a re-arm: "
               "the test did not exercise the race\n");
        return 1;
    }
    if (stale) {
        printf("FAIL: a re-armed timer was signalled by its previous "
               "arming's expiry\n");
        return 1;
    }
    puts("PASS: a re-armed timer is never signalled by its old expiry.");
    return 0;
}

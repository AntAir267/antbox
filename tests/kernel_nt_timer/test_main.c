/*
 * kernel_nt_timer: NtCreateTimer / NtSetTimerEx timers fire, by their type.
 *
 * NtSetTimerEx was a stub that returned success and armed nothing, so a
 * waitable timer (XAPI's CreateWaitableTimer/SetWaitableTimer) never fired;
 * NtCreateTimer made every timer manual-reset whatever TimerType said; and
 * the POSIX shim's SetWaitableTimer ignored the period. Ghost Recon 2's sound
 * engine services its streams on a 50 ms periodic timer and had no music
 * (ElKev118/xboxrecomp d68ca4a36, MIT).
 *
 * TIMER_TYPE is NT's: 0 NotificationTimer (stays signalled, every waiter
 * goes), 1 SynchronizationTimer (one waiter goes, the timer resets) --
 * XAPI's CreateWaitableTimer passes bManualReset ? 0 : 1.
 *
 * Through the bridge, as a title calls them: 194 NtCreateTimer, 229
 * NtSetTimerEx, 233 NtWaitForSingleObject, 187 NtClose.
 *
 *   1. A relative one-shot synchronization timer fires, and its signal is
 *      taken by the wait that saw it.
 *   2. A notification timer stays signalled after a wait.
 *   3. A periodic timer fires again and again (5 ticks of 20 ms).
 *   4. An absolute due time (KeQuerySystemTime + 30 ms) fires.
 *   5. *PreviousState is written.
 *
 * Cross-platform.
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

enum { THUNK_VA = 0x10000, STACK_VA = 0x20000, DATA_VA = 0x30000 };
enum { O_CREATE, O_SET, O_WAIT, O_CLOSE };
enum { HANDLE_VA = DATA_VA, DUE_VA = DATA_VA + 0x10, TIMEOUT_VA = DATA_VA + 0x20,
       PREV_VA = DATA_VA + 0x30 };

static uint8_t *s_mem;
static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static uint32_t call(int slot, const uint32_t *args, int nargs)
{
    recomp_func_t fn = recomp_lookup_kernel(
        *(uint32_t *)(s_mem + THUNK_VA + 4u * (uint32_t)slot));
    uint32_t *sp = (uint32_t *)(s_mem + STACK_VA);
    int i;
    if (!fn) return 0xFFFFFFFFu;
    sp[0] = 0xBEEF0001u;
    for (i = 0; i < nargs; i++) sp[1 + i] = args[i];
    g_esp = STACK_VA;
    g_eax = 0xDEADBEEFu;
    fn();
    return g_eax;
}

static void put64(uint32_t va, long long v) { memcpy(s_mem + va, &v, 8); }

static uint32_t create(uint32_t type)
{
    uint32_t a[3] = { HANDLE_VA, 0, type };
    *(uint32_t *)(s_mem + HANDLE_VA) = 0;
    if (call(O_CREATE, a, 3) != 0) return 0;
    return *(uint32_t *)(s_mem + HANDLE_VA);
}

static uint32_t set(uint32_t h, long long due, int32_t period_ms)
{
    uint32_t a[8] = { h, DUE_VA, 0, 1, 0, 0, (uint32_t)period_ms, PREV_VA };
    put64(DUE_VA, due);
    return call(O_SET, a, 8);
}

/* NTSTATUS of a wait of at most ms. */
static uint32_t wait(uint32_t h, int ms)
{
    uint32_t a[3] = { h, 0, TIMEOUT_VA };
    put64(TIMEOUT_VA, -(long long)ms * 10000);
    return call(O_WAIT, a, 3);
}

static void close_h(uint32_t h)
{
    uint32_t a[1] = { h };
    call(O_CLOSE, a, 1);
}

int main(void)
{
    uint32_t h;
    int i, ticks;

    setvbuf(stdout, NULL, _IONBF, 0);
    s_mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!s_mem) { printf("no guest memory stand-in\n"); return 1; }
    g_xbox_mem_offset = (ptrdiff_t)s_mem;
    *(uint32_t *)(s_mem + THUNK_VA + 0)  = 0x80000000u | 194u;
    *(uint32_t *)(s_mem + THUNK_VA + 4)  = 0x80000000u | 229u;
    *(uint32_t *)(s_mem + THUNK_VA + 8)  = 0x80000000u | 233u;
    *(uint32_t *)(s_mem + THUNK_VA + 12) = 0x80000000u | 187u;
    xbox_kernel_set_thunk_address(THUNK_VA, 4);
    xbox_kernel_bridge_init();

    printf("kernel_nt_timer:\n");

    /* 1. Synchronization, relative 10 ms, one-shot. */
    h = create(1);
    check(h != 0, "NtCreateTimer(SynchronizationTimer)");
    s_mem[PREV_VA] = 0xEE;
    check(set(h, -100000, 0) == 0, "NtSetTimerEx relative 10 ms");
    check(s_mem[PREV_VA] != 0xEE, "PreviousState written");
    check(wait(h, 500) == 0, "1. synchronization timer fires");
    check(wait(h, 0) == 0x102, "1. ...and its signal was taken (next wait times out)");
    close_h(h);

    /* 2. Notification: stays signalled. */
    h = create(0);
    set(h, -100000, 0);
    check(wait(h, 500) == 0, "2. notification timer fires");
    check(wait(h, 0) == 0, "2. ...and stays signalled");
    close_h(h);

    /* 3. Periodic, 20 ms. */
    h = create(1);
    set(h, -200000, 20);
    for (i = 0, ticks = 0; i < 5; i++)
        if (wait(h, 500) == 0) ticks++;
    printf("    periodic ticks seen: %d of 5\n", ticks);
    check(ticks == 5, "3. periodic timer fires every period");
    close_h(h);

    /* 4. Absolute: the title's own system time + 30 ms. */
    {
        LARGE_INTEGER now;
        xbox_KeQuerySystemTime(&now);
        h = create(1);
        set(h, now.QuadPart + 300000, 0);
        check(wait(h, 1000) == 0, "4. absolute due time fires");
        close_h(h);
    }

    printf("kernel_nt_timer: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}

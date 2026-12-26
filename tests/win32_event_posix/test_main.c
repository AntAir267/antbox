/*
 * Events on the POSIX shim: set and pulse release the waiters there and then.
 *
 * Win32 and the NT kernel (KeSetEvent, KePulseEvent) release every thread
 * waiting on a manual-reset event at the moment it is set or pulsed, and one
 * thread waiting on an auto-reset event. The shim's waiters wake from a
 * condition variable later and re-read the state, so PulseEvent (set,
 * broadcast, clear under the lock) released no one, and a set followed by a
 * reset before a waiter ran sent it back to sleep. Checks:
 *
 *   1. PulseEvent of a manual-reset event releases every thread waiting
 *   2. and leaves it unsignalled: a wait that starts afterwards times out
 *   3. SetEvent then ResetEvent at once still releases a waiting thread
 *   4. a waiter that resets the event as it wakes does not rob a second one
 *   5. PulseEvent of an auto-reset event releases exactly one waiter
 *   6. PulseEvent of an auto-reset event with no waiter leaves it clear
 *   7. a wait-any on several objects sees a pulse between two of its polls
 *
 * Written against apexJCL/xboxrecomp fcee031's tests/win32_event_posix
 * (MIT), which checks the same rule for its opt-in events.
 */
#include "win32_compat.h"

#include <stdio.h>
#include <time.h>

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static void sleep_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static HANDLE g_ev, g_other;
static volatile LONG g_released, g_timedout;
static DWORD g_wait_ms = 2000;      /* bounded: a regression fails, not hangs */
static int g_multi, g_reset_on_wake;

static DWORD WINAPI waiter(LPVOID unused)
{
    DWORD r;

    (void)unused;
    if (g_multi) {
        HANDLE hs[2] = { g_other, g_ev };
        r = WaitForMultipleObjectsEx(2, hs, FALSE, g_wait_ms, FALSE);
        r = (r == WAIT_OBJECT_0 + 1) ? WAIT_OBJECT_0 : r;
    } else {
        r = WaitForSingleObject(g_ev, g_wait_ms);
    }
    if (r == WAIT_OBJECT_0) {
        /* As XDK D3D does before its next vblank wait. */
        if (g_reset_on_wake)
            ResetEvent(g_ev);
        InterlockedIncrement(&g_released);
    } else {
        InterlockedIncrement(&g_timedout);
    }
    return 0;
}

/* n waiters, given time to block; act; then the counts once all are done. */
static void run(int n, void (*act)(void))
{
    HANDLE t[8];
    int i;

    g_released = g_timedout = 0;
    for (i = 0; i < n; i++)
        t[i] = CreateThread(NULL, 0, waiter, NULL, 0, NULL);
    sleep_ms(100);
    act();
    for (i = 0; i < n; i++) {
        WaitForSingleObject(t[i], 5000);
        CloseHandle(t[i]);
    }
}

static void act_pulse(void) { PulseEvent(g_ev); }
static void act_set_reset(void) { SetEvent(g_ev); ResetEvent(g_ev); }
static void act_set(void) { SetEvent(g_ev); }

int main(void)
{
    char d[96];

    setvbuf(stdout, NULL, _IONBF, 0);

    /* 1, 2 */
    g_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    run(3, act_pulse);
    snprintf(d, sizeof d, "%ld released, %ld timed out", (long)g_released,
             (long)g_timedout);
    check(g_released == 3, "manual-reset pulse releases every waiter", d);
    check(WaitForSingleObject(g_ev, 50) == WAIT_TIMEOUT,
          "manual-reset pulse leaves the event unsignalled", NULL);

    /* 3 */
    run(2, act_set_reset);
    snprintf(d, sizeof d, "%ld released", (long)g_released);
    check(g_released == 2, "set then reset at once still releases the waiters", d);
    check(WaitForSingleObject(g_ev, 50) == WAIT_TIMEOUT,
          "a wait begun after the set and reset times out", NULL);

    /* 4 */
    g_reset_on_wake = 1;
    run(2, act_set);
    g_reset_on_wake = 0;
    snprintf(d, sizeof d, "%ld released", (long)g_released);
    check(g_released == 2, "a waiter's reset on waking does not rob the other", d);
    CloseHandle(g_ev);

    /* 5, 6 */
    g_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_wait_ms = 500;
    run(3, act_pulse);
    snprintf(d, sizeof d, "%ld released, %ld timed out", (long)g_released,
             (long)g_timedout);
    check(g_released == 1 && g_timedout == 2,
          "auto-reset pulse releases exactly one waiter", d);
    PulseEvent(g_ev);
    check(WaitForSingleObject(g_ev, 50) == WAIT_TIMEOUT,
          "auto-reset pulse with no waiter leaves the event clear", NULL);
    CloseHandle(g_ev);

    /* 7 */
    g_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_other = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_wait_ms = 2000;
    g_multi = 1;
    run(1, act_pulse);
    g_multi = 0;
    snprintf(d, sizeof d, "%ld released", (long)g_released);
    check(g_released == 1, "a wait-any sees a pulse between two polls", d);
    CloseHandle(g_ev);
    CloseHandle(g_other);

    /* 8: wait-all takes all or nothing (sweep L201). Two auto-reset events,
     * one set: the wait-all times out and leaves the set one set; a
     * semaphore unit is not taken either. */
    {
        HANDLE a = CreateEventW(NULL, FALSE, TRUE, NULL);
        HANDLE b = CreateEventW(NULL, FALSE, FALSE, NULL);
        HANDLE sem = CreateSemaphoreW(NULL, 1, 1, NULL);
        HANDLE ab[2], sb[2];
        DWORD r;
        ab[0] = a; ab[1] = b;
        sb[0] = sem; sb[1] = b;
        r = WaitForMultipleObjects(2, ab, TRUE, 50);
        snprintf(d, sizeof d, "returned %lu", (unsigned long)r);
        check(r == WAIT_TIMEOUT, "wait-all with one of two set times out", d);
        check(WaitForSingleObject(a, 0) == WAIT_OBJECT_0,
              "and leaves the set auto-reset event set", NULL);
        r = WaitForMultipleObjects(2, sb, TRUE, 50);
        check(r == WAIT_TIMEOUT && WaitForSingleObject(sem, 0) == WAIT_OBJECT_0,
              "a semaphore's unit is not taken by a wait-all that fails", NULL);
        SetEvent(a); SetEvent(b);
        r = WaitForMultipleObjects(2, ab, TRUE, 50);
        check(r == WAIT_OBJECT_0 && WaitForSingleObject(a, 0) == WAIT_TIMEOUT
                  && WaitForSingleObject(b, 0) == WAIT_TIMEOUT,
              "with both set it returns and takes both", NULL);
        CloseHandle(a); CloseHandle(b); CloseHandle(sem);
    }

    printf("\n%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}

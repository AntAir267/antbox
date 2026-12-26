/*
 * The POSIX shim's timed waits and the wall clock (win32_compat.c).
 *
 * Its deadlines were CLOCK_REALTIME, and its condition variables waited on
 * that clock: a wait taken just after the date was set back an hour lasted
 * the hour, one taken after it was set forward ended at once (Xrecomp
 * 26579eef). Here the test's own clock_gettime reads CLOCK_REALTIME an hour
 * behind the real one -- the kernel's futex still counts the real clock, as
 * it would after a date change -- and every wait of 200 ms must take about
 * 200 ms.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static volatile long s_realtime_shift;   /* seconds added to CLOCK_REALTIME */

/* Every caller in this executable reads the clock through this. */
int clock_gettime(clockid_t id, struct timespec *ts)
{
    int r = (int)syscall(SYS_clock_gettime, id, ts);
    if (r == 0 && id == CLOCK_REALTIME)
        ts->tv_sec += s_realtime_shift;
    return r;
}

static int failures;

static void check(int ok, const char *what, double ms)
{
    printf("  %-56s %s (%.0f ms)\n", what, ok ? "PASS" : "FAIL", ms);
    if (!ok) failures++;
}

static double mono_ms(void)
{
    struct timespec ts;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

#define ABOUT_200(ms) ((ms) >= 180.0 && (ms) < 2000.0)

int main(void)
{
    HANDLE ev, ev2, tm;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    double t0, took;
    DWORD r;

    setvbuf(stdout, NULL, _IONBF, 0);
    ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    ev2 = CreateEventW(NULL, FALSE, FALSE, NULL);
    InitializeCriticalSection(&cs);
    InitializeConditionVariable(&cv);
    tm = CreateWaitableTimerW(NULL, TRUE, NULL);

    s_realtime_shift = -3600;            /* the date went back an hour */

    t0 = mono_ms();
    r = WaitForSingleObject(ev, 200);
    took = mono_ms() - t0;
    check(r == WAIT_TIMEOUT && ABOUT_200(took), "WaitForSingleObject(event, 200)", took);

    {
        HANDLE both[2] = { ev, ev2 };
        t0 = mono_ms();
        r = WaitForMultipleObjects(2, both, FALSE, 200);
        took = mono_ms() - t0;
        check(r == WAIT_TIMEOUT && ABOUT_200(took), "WaitForMultipleObjects(2, any, 200)", took);
    }

    EnterCriticalSection(&cs);
    t0 = mono_ms();
    SleepConditionVariableCS(&cv, &cs, 200);
    took = mono_ms() - t0;
    LeaveCriticalSection(&cs);
    check(ABOUT_200(took), "SleepConditionVariableCS(200)", took);

    {
        LARGE_INTEGER due;
        due.QuadPart = -2000000LL;       /* 200 ms, relative */
        SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
        t0 = mono_ms();
        r = WaitForSingleObject(tm, 5000);
        took = mono_ms() - t0;
        check(r == WAIT_OBJECT_0 && ABOUT_200(took), "a 200 ms waitable timer", took);
    }

    {
        /* An absolute due time is the wall clock's: 200 ms from its "now". */
        LARGE_INTEGER due;
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        due.QuadPart = (((LONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime) + 2000000LL;
        SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE);
        t0 = mono_ms();
        r = WaitForSingleObject(tm, 5000);
        took = mono_ms() - t0;
        check(r == WAIT_OBJECT_0 && ABOUT_200(took), "an absolute due time 200 ms ahead", took);
    }

    s_realtime_shift = 0;
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

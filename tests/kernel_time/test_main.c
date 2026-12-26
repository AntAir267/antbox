/*
 * The guest's clocks: KeTickCount, the interrupt time and the time data
 * exports (kernel_hal.c guest_clock_ms, kernel_bridge.c, xbox_memory_layout.c
 * xbox_KeTimeDataUpdate).
 *
 * Before: KeTickCount was the host's GetTickCount (15.6 ms steps on
 * Windows) with no guest-clock skew, KeQueryInterruptTime GetTickCount64 x
 * 10000 plus the skew -- two bases, apart under a time warp (rtaranu
 * 57246ebe). KeInterruptTime (120) and KeSystemTime (154) are data exports
 * (KSYSTEM_TIME) but were routed as functions, so the thunk held a synthetic
 * VA and a title reading the variable read whatever lay there (rtaranu
 * dbcc3dd4).
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "platform/host_time.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern ptrdiff_t g_xbox_mem_offset;
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

/* Weak where the compiler has it, so the same test builds against the
 * runtime from before the fix (and fails there) instead of not linking. */
#if defined(__GNUC__) && !defined(_WIN32)
void xbox_KeTimeDataUpdate(void) __attribute__((weak));
#define TIME_DATA_UPDATE() do { if (xbox_KeTimeDataUpdate) xbox_KeTimeDataUpdate(); } while (0)
#else
#define TIME_DATA_UPDATE() xbox_KeTimeDataUpdate()
#endif

static uint8_t *mem;
static int failures;
#define G32(va) (*(volatile uint32_t *)(mem + (va)))

enum { THUNK_VA = 0x10000 };
enum { S_INTERRUPT, S_SYSTEM, S_TICK, S_COUNT };
static const uint32_t ordinals[S_COUNT] = { 120, 154, 156 };

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-64s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* A KSYSTEM_TIME read the console's way. */
static uint64_t ksys_read(uint32_t va)
{
    uint32_t hi, lo;
    do {
        hi = G32(va + 4);
        lo = G32(va);
    } while (hi != G32(va + 8));
    return ((uint64_t)hi << 32) | lo;
}

#if defined(__linux__)
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* The host's clocks, moved: this definition is linked before the C library's.
 * Added to what the kernel says, in seconds. */
static long s_add_mono, s_add_boot, s_add_real;

int clock_gettime(clockid_t id, struct timespec *ts)
{
    int r = (int)syscall(SYS_clock_gettime, id, ts);
    if (r == 0)
        ts->tv_sec += id == CLOCK_MONOTONIC ? s_add_mono
                    : id == CLOCK_BOOTTIME ? s_add_boot
                    : id == CLOCK_REALTIME ? s_add_real : 0;
    return r;
}

static double real_ms(void)
{
    struct timespec ts;
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static int64_t sys_now(void)
{
    LARGE_INTEGER t;
    xbox_KeQuerySystemTime(&t);
    return t.QuadPart;
}

/* An absolute time 50 ms from the title's now, waited for both ways. */
static void absolute_waits(const char *when)
{
    char what[120], detail[80];
    LARGE_INTEGER t;
    HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    double t0, ms;

    t.QuadPart = sys_now() + 500000;
    t0 = real_ms();
    xbox_NtWaitForSingleObject(ev, FALSE, &t);
    ms = real_ms() - t0;
    snprintf(detail, sizeof detail, "%.1f ms", ms);
    snprintf(what, sizeof what, "%s: a wait until now + 50 ms takes 50 ms", when);
    check(ms >= 40 && ms < 5000, what, detail);

    t.QuadPart = sys_now() + 500000;
    t0 = real_ms();
    xbox_KeDelayExecutionThread(0, FALSE, &t);
    ms = real_ms() - t0;
    snprintf(detail, sizeof detail, "%.1f ms", ms);
    snprintf(what, sizeof what, "%s: a delay until now + 50 ms too", when);
    check(ms >= 40 && ms < 5000, what, detail);
    CloseHandle(ev);
}

static int mode_uptime(void)
{
    char detail[120];
    struct timespec ts;
    int64_t c0, c1, hz;
    uint32_t t0, t1;

    /* Up for 24.86 days: the tick's sign bit is a moment away. */
    syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts);
    s_add_mono = 2147483 - ts.tv_sec;
    t0 = xbox_GuestTickCount();
    snprintf(detail, sizeof detail, "%u ms", t0);
    check(t0 > 0 && t0 < 600000u, "the first tick is small on a PC up for 25 days", detail);
    hz = xbox_KeQueryPerformanceFrequency().QuadPart;
    c0 = xbox_KeQueryPerformanceCounter().QuadPart;
    snprintf(detail, sizeof detail, "%lld", (long long)hz);
    check(hz == 3375000, "the performance counter is the console's 3,375,000 Hz", detail);
    snprintf(detail, sizeof detail, "count %lld", (long long)c0);
    check(c0 >= 0 && c0 < 60 * 3375000ll, "and starts near zero", detail);
    usleep(200000);
    c1 = xbox_KeQueryPerformanceCounter().QuadPart;
    snprintf(detail, sizeof detail, "%lld counts", (long long)(c1 - c0));
    check(c1 - c0 >= 675000 && c1 - c0 < 5 * 675000, "200 ms is about 675,000 counts", detail);
    usleep(1000000);
    t1 = xbox_GuestTickCount();
    snprintf(detail, sizeof detail, "%u, then %u", t0, t1);
    check(t1 > t0 && (int32_t)t1 > 0, "the tick keeps its sign", detail);

    /* Three hours of play: the usual microseconds still fit. */
    s_add_mono += 3 * 3600;
    c1 = xbox_KeQueryPerformanceCounter().QuadPart;
    snprintf(detail, sizeof detail, "count %lld", (long long)c1);
    check(c1 >= 3 * 3600 * 3375000ll && c1 < INT64_MAX / 1000000,
          "counter * 1000000 fits 64 bits after 3 hours", detail);
    return failures != 0;
}

static int mode_sleep(void)
{
    char detail[120];
    int64_t s0, moved;
    uint32_t t0, t1;

    s0 = sys_now();
    t0 = xbox_GuestTickCount();
    s_add_boot += 3600;                 /* what a Linux sleep of an hour does */
    s_add_real += 3600;
    moved = sys_now() - s0;
    t1 = xbox_GuestTickCount();
    snprintf(detail, sizeof detail, "%.1f s", (double)moved / 1e7);
    check(moved >= 36000000000ll && moved < 36000000000ll + 100000000ll,
          "the title's date moves on over the machine's sleep", detail);
    snprintf(detail, sizeof detail, "%u ms", t1 - t0);
    check(t1 - t0 < 10000u, "its tick does not", detail);
    absolute_waits("after a sleep");
    s_add_real -= 7200;
    absolute_waits("after the PC's clock was set back");
    return failures != 0;
}

static int mode_detseed(void)
{
    recomp_env_set(RENV_DETSEED, "1");
    absolute_waits("detseed");
    return failures != 0;
}
#endif

int main(int argc, char **argv)
{
    char detail[200];
    uint32_t va_int, va_sys, va_tick, kdata = XBOX_KERNEL_DATA_BASE;
    int k, steps_ok = 1, same_ok = 1;
    uint64_t t0, t1, prev;

    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(__linux__)
    if (argc > 1)
        return !strcmp(argv[1], "uptime") ? mode_uptime()
             : !strcmp(argv[1], "sleep") ? mode_sleep()
             : !strcmp(argv[1], "detseed") ? mode_detseed() : 2;
#else
    (void)argc; (void)argv;
#endif
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) { printf("no guest memory\n"); return 1; }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    for (k = 0; k < S_COUNT; k++)
        G32(THUNK_VA + 4u * (uint32_t)k) = 0x80000000u | ordinals[k];
    xbox_kernel_set_thunk_address(THUNK_VA, S_COUNT);
    xbox_kernel_bridge_init();

    /* ── 120 / 154 are data ── */
    va_int = G32(THUNK_VA);
    va_sys = G32(THUNK_VA + 4);
    va_tick = G32(THUNK_VA + 8);
    snprintf(detail, sizeof detail, "thunks 0x%08X 0x%08X, data page 0x%08X",
             va_int, va_sys, kdata);
    check(va_int >= kdata && va_int < kdata + XBOX_KERNEL_DATA_SIZE
              && va_sys >= kdata && va_sys < kdata + XBOX_KERNEL_DATA_SIZE,
          "KeInterruptTime and KeSystemTime thunks point at kernel data", detail);
    check(recomp_lookup_kernel(va_int) == NULL && recomp_lookup_kernel(va_sys) == NULL,
          "and not at a function bridge", NULL);
    if (va_int < kdata || va_int >= kdata + XBOX_KERNEL_DATA_SIZE)
        va_int = kdata + 0x520;        /* (not readable before the fix) */
    if (va_sys < kdata || va_sys >= kdata + XBOX_KERNEL_DATA_SIZE)
        va_sys = kdata + 0x530;

    TIME_DATA_UPDATE();
    {
        uint64_t it = ksys_read(va_int), st = ksys_read(va_sys);
        uint32_t tick = G32(va_tick);
        snprintf(detail, sizeof detail, "interrupt %llu, tick %u",
                 (unsigned long long)it, tick);
        check(it == (uint64_t)tick * 10000u,
              "KeInterruptTime is KeTickCount x 10000 exactly", detail);
        check(G32(va_int + 4) == G32(va_int + 8) && G32(va_sys + 4) == G32(va_sys + 8),
              "High1Time == High2Time once written", NULL);
        /* After 2001 and before 2100, in 100 ns units since 1601. */
        snprintf(detail, sizeof detail, "system time %llu", (unsigned long long)st);
        check(st > 126227808000000000ull && st < 157469184000000000ull,
              "KeSystemTime holds the system time (100 ns since 1601)", detail);
    }

    /* ── 1 ms steps, one base ── */
    t0 = xbox_KeQueryInterruptTime();
    prev = t0;
    for (k = 0; k < 200; k++) {
        uint64_t it = xbox_KeQueryInterruptTime();
        uint32_t tick = xbox_GuestTickCount();
        uint64_t it2 = xbox_KeQueryInterruptTime();
        if (it % 10000u)
            steps_ok = 0;
        /* The tick read between two interrupt reads lies between them. */
        if ((uint64_t)tick * 10000u < it || (uint64_t)tick * 10000u > it2)
            same_ok = 0;
        if (it < prev)
            steps_ok = 0;
        prev = it2;
        Sleep(1);
    }
    t1 = xbox_KeQueryInterruptTime();
    snprintf(detail, sizeof detail, "advanced %.1f ms", (double)(t1 - t0) / 1e4);
    check(steps_ok, "KeQueryInterruptTime moves in whole 1 ms steps, never back", detail);
    check(same_ok, "KeTickCount and the interrupt time share one base", NULL);
    check(t1 - t0 >= 200u * 10000u, "200 sleeps of 1 ms advance it at least 200 ms", detail);

    /* ── a time warp moves both ── */
    xbox_TimeWarpEnable(0);
    {
        uint32_t tick0 = xbox_GuestTickCount();
        uint64_t it0 = xbox_KeQueryInterruptTime();
        xbox_TimeWarpTo(xbox_GuestNowNs() + 500ull * 1000000ull);
        {
            uint32_t tick1 = xbox_GuestTickCount();
            uint64_t it1 = xbox_KeQueryInterruptTime();
            snprintf(detail, sizeof detail, "tick +%u, interrupt +%.1f ms",
                     tick1 - tick0, (double)(it1 - it0) / 1e4);
            check(tick1 - tick0 >= 500u && tick1 - tick0 < 1500u,
                  "a 500 ms warp moves KeTickCount 500 ms", detail);
            check(it1 - it0 >= 500u * 10000u && it1 - it0 < 1500u * 10000u,
                  "and the interrupt time with it", detail);
        }
        TIME_DATA_UPDATE();
        snprintf(detail, sizeof detail, "data %u, function %u", G32(va_tick),
                 xbox_GuestTickCount());
        check(G32(va_tick) + 2u >= xbox_GuestTickCount()
                  && ksys_read(va_int) == (uint64_t)G32(va_tick) * 10000u,
              "the data exports follow the warp too", detail);
    }

    VirtualFree(mem, 0, MEM_RELEASE);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

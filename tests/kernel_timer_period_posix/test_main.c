/*
 * A periodic kernel timer keeps its period when it fires late.
 *
 * kernel_fire_timers re-armed a periodic timer at the moment it noticed the
 * expiry plus one period, so every late wake-up (the timer thread's sleep,
 * a busy host) moved every later expiry back and the rate drifted down.
 * The next expiry is the previous due time plus the period, as the
 * console's clock interrupt keeps it within its 1 ms tick; a timer a whole
 * period or more behind (a host sleep, a stall) starts again one period
 * from now rather than firing the missed ones in a burst
 * (MisterAlex95/Xrecomp a5362684, MIT).
 *
 * The guest clock is moved by hand (xbox_TimeWarpTo), so the lateness is
 * exact: a 1 s timer fires 600 ms late at 1.6 s, and its next expiry is at
 * 2.0 s, not at 2.6 s.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"
#include "platform/host_time.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
extern RECOMP_TLS uint32_t g_esp, g_eax;
extern ptrdiff_t g_xbox_mem_offset;
extern recomp_func_t recomp_lookup_kernel(uint32_t);

#define BASE       0x00010000u
#define TLS_DIR    (BASE + 0x800)
#define TLS_DATA   (BASE + 0x900)
#define TLS_INDEX  (BASE + 0x940)
#define THUNKS     (BASE + 0xA00)
#define DPC_FN_VA  0x00011000u
#define TIMER_VA   (BASE + 0xB00)
#define DPC_VA     (BASE + 0xB40)

#define G32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define MS 1000000ull

static int failures;
static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static volatile LONG s_fires;
static volatile uint64_t s_fire_at[16];

static void dpc_routine(void)
{
    LONG n = InterlockedIncrement(&s_fires);
    if (n <= 16)
        s_fire_at[n - 1] = xbox_GuestNowNs();
    g_esp += 20;
}

recomp_func_t recomp_lookup(unsigned int va);
recomp_func_t recomp_lookup(unsigned int va)
{
    return va == DPC_FN_VA ? dpc_routine : NULL;
}
recomp_func_t recomp_lookup_manual(unsigned int va);
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return NULL; }

static uint32_t kcall(int slot, int n, const uint32_t *args)
{
    recomp_func_t fn = recomp_lookup_kernel(G32(THUNKS + 4u * (uint32_t)slot));
    int i;

    if (!fn) { printf("  import %d not resolved\n", slot); exit(3); }
    g_esp = XBOX_STACK_TOP - 0x1000;
    G32(g_esp) = 0xBEEF0001u;
    for (i = 0; i < n; i++)
        G32(g_esp + 4u + 4u * (uint32_t)i) = args[i];
    fn();
    return g_eax;
}

enum { K_INIT_DPC, K_INIT_TIMER, K_SET_TIMER_EX, K_CANCEL, K_COUNT };

/* Up to ms of real time for the fire count to reach want. */
static int fires_reach(LONG want, int ms)
{
    while (s_fires < want && ms-- > 0)
        Sleep(1);
    return s_fires >= want;
}

static unsigned char *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    unsigned char *b;
    long len;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    rewind(f);
    b = malloc((size_t)len);
    if (!b || fread(b, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(b); return NULL; }
    fclose(f);
    *n = (size_t)len;
    return b;
}

static void put32(unsigned char *b, uint32_t off, uint32_t v) { memcpy(b + off, &v, 4); }

int main(int argc, char **argv)
{
    size_t n = 0;
    unsigned char *xbe;
    uint32_t args[5];
    uint64_t g0;
    char detail[160];

    setvbuf(stdout, NULL, _IONBF, 0);
    recomp_env_set(RENV_AC97_READY, NULL);
    xbe = load(argc > 1 ? argv[1] : "tools/conformance/test.xbe", &n);
    if (!xbe || n < 0x1000) { fprintf(stderr, "cannot read the test XBE\n"); return 2; }
    put32(xbe, 0x12C, TLS_DIR);
    put32(xbe, TLS_DIR - BASE + 0x00, TLS_DATA);
    put32(xbe, TLS_DIR - BASE + 0x04, TLS_DATA + 32);
    put32(xbe, TLS_DIR - BASE + 0x08, TLS_INDEX);
    put32(xbe, TLS_DIR - BASE + 0x0C, 0);
    put32(xbe, TLS_DIR - BASE + 0x10, 16);
    put32(xbe, THUNKS - BASE + 0x00, 0x80000000u | 107);   /* KeInitializeDpc */
    put32(xbe, THUNKS - BASE + 0x04, 0x80000000u | 113);   /* KeInitializeTimerEx */
    put32(xbe, THUNKS - BASE + 0x08, 0x80000000u | 150);   /* KeSetTimerEx */
    put32(xbe, THUNKS - BASE + 0x0C, 0x80000000u | 97);    /* KeCancelTimer */
    put32(xbe, THUNKS - BASE + 0x10, 0);

    if (!xbox_MemoryLayoutInit(xbe, n)) { fprintf(stderr, "memory layout failed\n"); return 2; }
    xbox_kernel_set_thunk_address(THUNKS, K_COUNT);
    xbox_kernel_bridge_init();
    xbox_TimeWarpEnable(0);              /* the clock moves when this test says */

    args[0] = DPC_VA; args[1] = DPC_FN_VA; args[2] = 0x1234;
    kcall(K_INIT_DPC, 3, args);
    args[0] = TIMER_VA; args[1] = 0;
    kcall(K_INIT_TIMER, 2, args);

    printf("periodic timer\n");
    g0 = xbox_GuestNowNs();
    /* Due in 1 s, then every 1000 ms. */
    args[0] = TIMER_VA; args[1] = (uint32_t)-10000000; args[2] = 0xFFFFFFFFu;
    args[3] = 1000; args[4] = DPC_VA;
    kcall(K_SET_TIMER_EX, 5, args);

    xbox_TimeWarpTo(g0 + 1600 * MS);     /* 600 ms late */
    check(fires_reach(1, 1000), "first expiry, 600 ms late", NULL);

    xbox_TimeWarpTo(g0 + 2100 * MS);     /* past 2.0 s, not near 2.6 s */
    snprintf(detail, sizeof detail, "%ld fires by guest %.0f ms",
             (long)s_fires, (double)(xbox_GuestNowNs() - g0) / 1e6);
    check(fires_reach(2, 300), "second expiry at 2.0 s: the period is kept", detail);

    /* Three periods behind: one expiry, not a burst, and the next one a
     * period after it. */
    xbox_TimeWarpTo(g0 + 5500 * MS);
    fires_reach(3, 300);
    Sleep(200);
    snprintf(detail, sizeof detail, "%ld fires", (long)s_fires);
    check(s_fires == 3, "whole periods behind: one expiry, no burst", detail);
    xbox_TimeWarpTo(g0 + 6200 * MS);
    Sleep(200);
    snprintf(detail, sizeof detail, "%ld fires", (long)s_fires);
    check(s_fires == 3, "...and none before a period has passed again", detail);
    xbox_TimeWarpTo(g0 + 6700 * MS);
    check(fires_reach(4, 300), "...then the next one, a period on", NULL);

    args[0] = TIMER_VA;
    kcall(K_CANCEL, 1, args);
    printf("kernel_timer_period_posix: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}

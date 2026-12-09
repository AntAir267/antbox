/*
 * nv2a_ack_loop: the GPU thread (nv2a-ack, src/kernel/xbox_memory_layout.c)
 * as a title sees it, through the registers and the kernel's data, with the
 * real thread running. Each case in a fresh process (the layout and the
 * thread keep their state in statics).
 *
 *   tick      KeTickCount keeps moving at its 1 ms rate while the walker
 *             is busy: a segment whose three draws take 40 ms each. It
 *             used to be written by the ack loop between walks, so it
 *             stood still for the 120 ms of the walk and then jumped.
 *   wake      RECOMP_DEBUG=pb_wake=1 at spin pacing: KickOffs (the flush
 *             bit set, then spun on through RECOMP_SPIN_WAIT as a lowered
 *             loop does), each followed by a PUT store and a wait for GET,
 *             with the thread asleep in between. Every kick is answered and
 *             every PUT consumed, the lowered loop's passes poke it (no
 *             timeouts given up on), and a kick's wait is short.
 *   wake_sleep  the same at sleep pacing (xbox_SpinWait blocks, woken by
 *             the ack).
 *   wake_unlowered  pb_wake=1 with a KickOff spin that was not lowered
 *             (no RECOMP_SPIN_WAIT): every kick is still answered, by the
 *             1 ms backstop, and after three the wake is given up and the
 *             loop polls as before.
 *   cpu       the CPU the process spends outside the test's own thread
 *             while the title kicks every 2 ms: pb_wake against the 50 us
 *             poll, which it must undercut.
 *
 * Exit 0 when every case passes. POSIX.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "kernel.h"
#include "kernel_pacing.h"
#include "nv2a_pb_state.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"
#include "platform/host_time.h"

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
extern ptrdiff_t xbox_GetMemoryOffset(void);
int xbox_Nv2aWakeStats(char *buf, size_t n);

/* The kernel library expects these from the title's generated code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define REG_PUT   0xFD800040u
#define REG_GET   0xFD800044u
#define REG_KICK  0xFD100410u
#define KICK_BIT  0x00010000u
#define BASE      (XBOX_CONTIG_BASE + (24u << 20))

static uint8_t *s_mem;
static uint32_t s_wp;
static int s_fail;

static void check(int ok, const char *what)
{
    printf("  %-60s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok)
        s_fail = 1;
}

static volatile uint32_t *reg(uint32_t va) { return (volatile uint32_t *)(s_mem + va); }

static void put(uint32_t w)
{
    memcpy(s_mem + s_wp, &w, 4);
    s_wp += 4;
}

static void m1(uint32_t method, uint32_t param)
{
    put(1u << 18 | method);
    put(param);
}

static void set_put(uint32_t va)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);  /* the commands before PUT */
    *reg(REG_PUT) = va & 0x0FFFFFFFu;
}

static void build_xbe(uint8_t *xbe, size_t n)
{
    uint32_t v;
    memset(xbe, 0, n);
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);   /* base address */
    v = (uint32_t)n; memcpy(xbe + 0x108, &v, 4);    /* header size */
    v = 0;           memcpy(xbe + 0x11C, &v, 4);    /* no sections */
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);    /* section headers */
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4); /* empty thunks */
}

static int boot(void)
{
    static uint8_t xbe[0x1000];
    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe))
        return 0;
    s_mem = (uint8_t *)xbox_GetMemoryOffset();
    return 1;
}

static uint32_t tick(void)
{
    return *(volatile uint32_t *)(s_mem + XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT);
}

/* ---- tick -------------------------------------------------------------- */

static void slow_draw(const struct nv2a_pb_draw *d)
{
    (void)d;
    usleep(40000);
}

static const struct nv2a_pb_backend s_slow = { .on_draw = slow_draw };

static int case_tick(void)
{
    uint64_t t0, last_change, gap = 0, busy_from = 0, busy_to = 0;
    uint32_t t, prev, first, k;

    recomp_env_set(RENV_PB_EXEC, "1");
    /* Three separate 40 ms draws: draw merging would hand the backend one. */
    recomp_env_set(RENV_DRAW_MERGE, "0");
    if (!boot())
        return 2;
    nv2a_pb_exec_method(0, 0x0100, 0);   /* the executor's first-call setup */
    nv2a_pb_set_backend(&s_slow);
    set_put(BASE);                        /* where the walker starts */
    usleep(20000);
    s_wp = BASE;
    for (k = 0; k < 3; k++) {             /* three draws, 40 ms each */
        m1(0x17FC, 5);                    /* TRIANGLES */
        put(0x40000000u | 3u << 18 | 0x1800u);   /* ARRAY_ELEMENT16 x3 */
        put(0x00010000u); put(0x00030002u); put(0x00050004u);
        m1(0x17FC, 0);
    }
    first = prev = tick();
    t0 = last_change = xbox_HostNowNs();
    set_put(s_wp);
    while (xbox_HostNowNs() - t0 < 250000000ull) {
        uint64_t now = xbox_HostNowNs();
        if (*reg(REG_GET) != (s_wp & 0x0FFFFFFFu)) {
            if (!busy_from)
                busy_from = now;
            busy_to = now;
        }
        t = tick();
        if (t != prev) {
            if (now - last_change > gap)
                gap = now - last_change;
            last_change = now;
            prev = t;
        }
        usleep(200);
    }
    printf("  walk busy %.1f ms; KeTickCount +%u in %.1f ms, longest stand %.1f ms\n",
           (busy_to - busy_from) / 1e6, prev - first,
           (xbox_HostNowNs() - t0) / 1e6, gap / 1e6);
    check(busy_to - busy_from >= 100000000ull, "the walk took its 120 ms (draws ran)");
    check(*reg(REG_GET) == (s_wp & 0x0FFFFFFFu), "GET reached PUT");
    check(gap < 20000000ull, "KeTickCount never stood still 20 ms during the walk");
    check(prev - first >= 200u && prev - first <= 300u, "KeTickCount moved ~250 in 250 ms");
    return s_fail;
}

/* ---- the KickOff --------------------------------------------------------- */

static int s_lowered = 1;

/* One pass of a lowered loop's back edge, as templates/runtime/
 * recomp_types.h defines RECOMP_SPIN_WAIT. */
static void spin_pass(uint32_t va)
{
    if (!s_lowered) {
        xbox_CpuRelax();
        return;
    }
    if (g_xbox_spin_sleep | g_xbox_irq_pending | g_xbox_pb_armed)
        xbox_SpinWait(va);
}

/* D3D's KickOff: the flush, its spin, then PUT; then (as D3D's wait for
 * idle) a spin until GET reaches it. Returns the kick's wait in ns, or 0
 * when it was not answered within 100 ms. */
static uint64_t kickoff(uint64_t *get_ns)
{
    uint64_t t0 = xbox_HostNowNs(), t1;
    __atomic_fetch_or(reg(REG_KICK), KICK_BIT, __ATOMIC_SEQ_CST);
    while (*reg(REG_KICK) & KICK_BIT) {
        if (xbox_HostNowNs() - t0 > 100000000ull)
            return 0;
        spin_pass(0x00011000u);
    }
    t1 = xbox_HostNowNs();
    m1(0x0100, 0);                        /* NO_OPERATION: a segment */
    set_put(s_wp);
    while (*reg(REG_GET) != (s_wp & 0x0FFFFFFFu)) {
        if (xbox_HostNowNs() - t1 > 100000000ull)
            return 0;
        spin_pass(0x00011100u);
    }
    *get_ns = xbox_HostNowNs() - t1;
    return t1 - t0 ? t1 - t0 : 1;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

#define KICKS 200

/* `period_us` between kicks; the waits and the CPU of the other threads
 * meanwhile. Returns the number of kicks answered. */
static int kicks(unsigned period_us, uint64_t *kw, uint64_t *gw, uint64_t *other_cpu)
{
    uint64_t c0 = xbox_ProcessCpuNs() - xbox_ThreadCpuNs();
    int i, ok = 0;
    s_wp = BASE;
    set_put(BASE);
    usleep(20000);                        /* the walker starts here */
    for (i = 0; i < KICKS; i++) {
        uint64_t g = 0, k;
        usleep(period_us);
        k = kickoff(&g);
        kw[i] = k;
        gw[i] = g;
        ok += k != 0;
    }
    if (other_cpu)
        *other_cpu = xbox_ProcessCpuNs() - xbox_ThreadCpuNs() - c0;
    qsort(kw, KICKS, sizeof *kw, cmp_u64);
    qsort(gw, KICKS, sizeof *gw, cmp_u64);
    return ok;
}

static int case_wake(int sleep_pacing)
{
    static uint64_t kw[KICKS], gw[KICKS];
    char stats[200] = "";
    int ok;

    recomp_env_set(RENV_PB_WAKE, "1");
    if (sleep_pacing)
        xbox_PacingSetMode(XBOX_PACING_SLEEP);
    if (!boot())
        return 2;
    ok = kicks(1500, kw, gw, NULL);
    xbox_Nv2aWakeStats(stats, sizeof stats);
    printf("  kick wait p50 %.0f us p99 %.0f us; PUT to GET p50 %.0f us p99 %.0f us\n  %s\n",
           kw[KICKS / 2] / 1e3, kw[KICKS * 99 / 100] / 1e3,
           gw[KICKS / 2] / 1e3, gw[KICKS * 99 / 100] / 1e3, stats);
    check(ok == KICKS, "every kick answered and every PUT consumed");
    check(strstr(stats, "wake:") && !strstr(stats, "given up"), "the wake still on");
    check(!strstr(stats, "pokes 0 "), "the lowered loops' passes poked it");
    check(kw[KICKS / 2] < 500000u, "half the kicks answered within 0.5 ms");
    return s_fail;
}

static int case_wake_unlowered(void)
{
    static uint64_t kw[KICKS], gw[KICKS];
    char stats[200] = "";
    int ok;

    recomp_env_set(RENV_PB_WAKE, "1");
    if (!boot())
        return 2;
    s_lowered = 0;
    ok = kicks(1500, kw, gw, NULL);
    xbox_Nv2aWakeStats(stats, sizeof stats);
    printf("  kick wait p50 %.0f us p99 %.0f us\n  %s\n",
           kw[KICKS / 2] / 1e3, kw[KICKS * 99 / 100] / 1e3, stats);
    check(ok == KICKS, "every kick answered and every PUT consumed");
    check(strstr(stats, "given up") != NULL, "the wake given up");
    check(kw[KICKS / 2] < 500000u, "then polled: half the kicks within 0.5 ms");
    return s_fail;
}

/* One child of case_cpu: the other threads' CPU over the kicks, in ns, to
 * a pipe. */
static int cpu_child(int wake, int fd)
{
    static uint64_t kw[KICKS], gw[KICKS];
    uint64_t c = 0;
    if (wake)
        recomp_env_set(RENV_PB_WAKE, "1");
    if (!boot())
        return 2;
    if (kicks(2000, kw, gw, &c) != KICKS)
        return 3;
    return write(fd, &c, sizeof c) == sizeof c ? 0 : 4;
}

static int s_cpu_wake;
static int cpu_one(void)
{
    int fd[2], st;
    pid_t p;
    uint64_t c = 0;
    if (pipe(fd))
        return 2;
    p = fork();
    if (p == 0) {
        close(fd[0]);
        if (!getenv("NV2A_ACK_LOOP_VERBOSE"))
            freopen("/dev/null", "w", stderr);
        _exit(cpu_child(s_cpu_wake, fd[1]));
    }
    close(fd[1]);
    if (read(fd[0], &c, sizeof c) != sizeof c)
        c = 0;
    close(fd[0]);
    waitpid(p, &st, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st))
        return -1;
    printf("  %s: %.1f ms CPU outside the title's thread over %d kicks\n",
           s_cpu_wake ? "pb_wake=1" : "polling  ", c / 1e6, KICKS);
    return (int)(c / 1000u);              /* us */
}

static int case_cpu(void)
{
    int poll, wake;
    s_cpu_wake = 0;
    poll = cpu_one();
    s_cpu_wake = 1;
    wake = cpu_one();
    if (poll < 0 || wake < 0) {
        check(0, "both runs finished");
        return 1;
    }
    check(wake < poll * 8 / 10, "pb_wake spends under 80% of the polling's CPU");
    return s_fail;
}

static int case_wake_spin(void) { return case_wake(0); }
static int case_wake_sleep(void) { return case_wake(1); }

static int run(int (*fn)(void))
{
    int st;
    pid_t p;
    fflush(stdout);
    p = fork();
    if (p == 0) {
        /* The layout's own lines go to stderr; keep the report readable. */
        if (!getenv("NV2A_ACK_LOOP_VERBOSE"))
            freopen("/dev/null", "w", stderr);
        setvbuf(stdout, NULL, _IOLBF, 0);
        _exit(fn());
    }
    if (p < 0 || waitpid(p, &st, 0) != p)
        return 99;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 98;
}

int main(int argc, char **argv)
{
    static const struct { const char *name; int (*fn)(void); } cases[] = {
        { "tick", case_tick },
        { "wake", case_wake_spin },
        { "wake_sleep", case_wake_sleep },
        { "wake_unlowered", case_wake_unlowered },
        { "cpu", case_cpu },
    };
    int i, fails = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (i = 0; i < (int)(sizeof cases / sizeof cases[0]); i++) {
        int r;
        if (argc > 1 && strcmp(argv[1], cases[i].name))
            continue;
        printf("%s\n", cases[i].name);
        r = cases[i].fn == case_cpu ? case_cpu() : run(cases[i].fn);
        printf("%s %s\n", r ? "FAIL" : "ok  ", cases[i].name);
        fails += r != 0;
    }
    printf("nv2a_ack_loop: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}

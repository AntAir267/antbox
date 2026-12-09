/*
 * lockstep - the determinism gate (src/platform/lockstep.h, host_time.h),
 * without a game. One process per mode, since the runtime reads
 * RECOMP_DEBUG once:
 *
 *   unit            the hash, the range list, the trace writer's bytes
 *   clock1          lockstep=1: held between ticks, a release moves it to
 *                   the edge, the hold lets it run, never backwards
 *   clock2          lockstep=2: runs up to 1 ns before the next edge
 *   game PATH SEED [BUG_TICK]
 *                   a simulated title (a thread that steps its state once
 *                   per vblank and flips) and a renderer of random speed
 *                   (SEED) that releases each flip; the trace goes to PATH
 *                   and the run ends itself after 30 ticks (lockstep_ticks).
 *                   With BUG_TICK the title's logic changes at that tick.
 *
 * CMakeLists.txt then has tools/lockstep/compare.py find two seeds the same
 * and the changed logic at record BUG_TICK.
 */
#include "lockstep.h"
#include "host_time.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

static int s_fail;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); s_fail = 1; } } while (0)

static void set_env(const char *k, const char *v)
{
#ifdef _WIN32
    _putenv_s(k, v);
#else
    setenv(k, v, 1);
#endif
}

#define FRAME_NS 16666667ull
#define MS 1000000ull

/* ── unit ── */

static int unit(void)
{
    uint8_t buf[64];
    uint64_t h, hs[4];
    LsRange r[4];
    int i, n;
    static uint8_t mem[0x3800];

    for (i = 0; i < 64; i++)
        buf[i] = (uint8_t)(i * 7 + 1);
    h = ls_hash(buf, 64);
    CHECK(h == ls_hash(buf, 64));
    for (i = 0; i < 64 * 8; i += 37) {      /* any one bit, anywhere */
        buf[i / 8] ^= (uint8_t)(1u << (i % 8));
        CHECK(ls_hash(buf, 64) != h);
        buf[i / 8] ^= (uint8_t)(1u << (i % 8));
    }
    buf[10] = 0;
    CHECK(ls_hash(buf, 10) != ls_hash(buf, 11));   /* a zero tail still counts */
    CHECK(ls_hash(buf, 13) != ls_hash(buf + 1, 13));

    n = ls_parse_ranges("0x1000-0x2000, 0x3000+0x400,4096+16", r, 4);
    CHECK(n == 3);
    CHECK(r[0].va == 0x1000 && r[0].len == 0x1000);
    CHECK(r[1].va == 0x3000 && r[1].len == 0x400);
    CHECK(r[2].va == 4096 && r[2].len == 16);
    CHECK(ls_parse_ranges("0x1000", r, 4) == -1);
    CHECK(ls_parse_ranges("5-3", r, 4) == -1);
    CHECK(ls_parse_ranges("1-2x", r, 4) == -1);
    CHECK(ls_parse_ranges("1-2,3-4", r, 1) == -1);

    /* Two ranges, 0x2800 + 0x1000 bytes: 3 + 1 chunks, the third short. */
    r[0].va = 0x100000; r[0].len = 0x2800; strcpy(r[0].name, ".data");
    r[1].va = 0x103000; r[1].len = 0x0800; strcpy(r[1].name, ".bss");
    CHECK(ls_chunk_count(r, 2) == 4);
    for (i = 0; i < (int)sizeof mem; i++)
        mem[i] = (uint8_t)i;
    ls_hash_ranges(r, 2, (uintptr_t)mem - 0x100000, hs);
    CHECK(hs[0] == ls_hash(mem, 4096));
    CHECK(hs[2] == ls_hash(mem + 0x2000, 0x800));
    CHECK(hs[3] == ls_hash(mem + 0x3000, 0x800));
    {
        const char *p = "lockstep_unit.trace";
        LsTrace *t = ls_trace_open(p, r, 2, 1);
        FILE *f;
        long size;
        CHECK(t != NULL);
        if (!t)
            return 1;
        CHECK(ls_trace_tick(t, 0, 0, hs) == 0);
        hs[2] ^= 1;
        CHECK(ls_trace_tick(t, 1, LOCKSTEP_FLAG_FREE, hs) == 0);
        CHECK(ls_trace_tick(t, 2, 0, hs) == 0);
        ls_trace_close(t);
        f = fopen(p, "rb");
        CHECK(f != NULL);
        if (!f)
            return 1;
        fseek(f, 0, SEEK_END);
        size = ftell(f);
        fclose(f);
        /* header 24 + 2 x 32; records 12 + 4 x 12, 12 + 12, 12 */
        CHECK(size == 24 + 64 + 60 + 24 + 12);
    }
    return s_fail;
}

/* ── clocks ── */

static int clock1(void)
{
    uint64_t g0, g, h, ms, e, origin;

    set_env("RECOMP_DEBUG", "lockstep=1,lockstep_hold=200");
    CHECK(xbox_LockstepMode() == 1);
    CHECK(xbox_TimeWarpOn());
    origin = xbox_LockstepOriginNs();
    g0 = xbox_GuestNowNs();
    h = xbox_HostNowNs();
    CHECK(g0 > h + 86000ull * 1000000000ull);       /* a day ahead */
    xbox_HostSleepNs(30 * MS);
    CHECK(xbox_GuestNowNs() == g0);                  /* held */
    h = xbox_HostNowNs() + xbox_GuestSkewNs();      /* two host reads: within a ms */
    CHECK(h <= g0 && h + MS > g0);
    CHECK(xbox_LockstepTicks() == 0);

    xbox_TimeWarpTo(g0 + FRAME_NS);                  /* a flip's release */
    g = xbox_GuestNowNs();
    CHECK(g == g0 + FRAME_NS);
    CHECK(xbox_LockstepTicks() == 1);
    CHECK(xbox_LockstepTickMs(&ms) && ms == (g0 + FRAME_NS - origin) / MS);
    CHECK(xbox_LockstepElapsedNs(&e) && e == g - origin);
    xbox_TimeWarpTo(g0);                             /* already there: no tick */
    CHECK(xbox_LockstepTicks() == 1 && xbox_GuestNowNs() == g);

    xbox_HostSleepNs(320 * MS);                      /* past the 200 ms hold */
    g = xbox_GuestNowNs();
    CHECK(g > g0 + FRAME_NS + 50 * MS && g < g0 + FRAME_NS + 300 * MS);
    xbox_TimeWarpTo(g0 + 2 * FRAME_NS);              /* behind the clock now */
    CHECK(xbox_LockstepTicks() == 1);
    CHECK(xbox_GuestNowNs() >= g);                   /* never backwards */
    g = xbox_GuestNowNs();
    xbox_TimeWarpTo(g + FRAME_NS);
    CHECK(xbox_LockstepTicks() == 2);
    CHECK(xbox_GuestNowNs() == g + FRAME_NS);
    xbox_HostSleepNs(20 * MS);
    CHECK(xbox_GuestNowNs() == g + FRAME_NS);        /* held again */
    return s_fail;
}

static int clock2(void)
{
    uint64_t g0, g;

    set_env("RECOMP_DEBUG", "lockstep=2,lockstep_hold=200");
    CHECK(xbox_LockstepMode() == 2);
    g0 = xbox_GuestNowNs();
    xbox_HostSleepNs(5 * MS);
    CHECK(xbox_GuestNowNs() == g0);                  /* no edge known: held */
    xbox_LockstepNextEdge(g0 + FRAME_NS);
    g = xbox_GuestNowNs();
    CHECK(g > g0 && g < g0 + FRAME_NS);              /* runs toward it */
    xbox_HostSleepNs(30 * MS);
    CHECK(xbox_GuestNowNs() == g0 + FRAME_NS - 1);   /* and stops 1 ns short */
    xbox_TimeWarpTo(g0 + FRAME_NS);
    CHECK(xbox_GuestNowNs() == g0 + FRAME_NS);
    CHECK(xbox_LockstepTicks() == 1);
    return s_fail;
}

/* ── a simulated title ── */

#define SIM_VA    0x00100000u
#define SIM_SIZE  (3 * 4096 + 100)
static uint8_t s_sim[SIM_SIZE];
static volatile int s_flipped;          /* frames flipped */
static uint64_t s_g0;
static int s_bug_tick = -1;
static unsigned s_seed;

static unsigned rnd(unsigned *s)
{
    *s = *s * 1103515245u + 12345u;
    return (*s >> 16) & 0x7FFF;
}

/* A host that takes its own time: 0-3 ms, differently in each run. */
static void host_jitter(unsigned *s)
{
    xbox_HostSleepNs((uint64_t)(rnd(s) % 3000u) * 1000u);
}

#ifdef _WIN32
static DWORD WINAPI title_thread(LPVOID arg)
#else
static void *title_thread(void *arg)
#endif
{
    unsigned s = s_seed * 7u + 3u;
    uint64_t last = xbox_GuestNowNs();
    uint32_t pos = 1, vel = 3;
    int k;
    (void)arg;
    for (k = 0; ; k++) {
        /* The frame's logic: a step that reads the clock (as a title's
         * dt), so a clock that leaked the host's time would show. */
        uint64_t now = xbox_GuestNowNs();
        uint32_t dt = (uint32_t)(now - last);
        last = now;
        vel += dt / 1000000u;
        pos += vel;
        memcpy(s_sim + 16, &dt, 4);
        host_jitter(&s);
        memcpy(s_sim + 4096 + (pos % 4000u), &pos, 4);
        host_jitter(&s);
        s_sim[(k * 37) % SIM_SIZE] = (uint8_t)k;
        if (k == s_bug_tick)
            s_sim[4096 + 1234] ^= 0x40;        /* the "change that touched the game" */
        s_flipped = k + 1;                     /* flip */
        /* The title waits for the next vblank (its flip's): the guest's
         * clock reaches it only when the renderer releases it. */
        xbox_GuestSleepUntilNs(s_g0 + (uint64_t)(k + 1) * FRAME_NS);
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static int game(const char *path, unsigned seed, int bug)
{
    static char env[512];
    unsigned s = seed;
    int k;

    snprintf(env, sizeof env, "lockstep=1,lockstep_ticks=30,lockstep_settle=5,lockstep_trace=%s", path);
    set_env("RECOMP_DEBUG", env);
    s_seed = seed;
    s_bug_tick = bug;
    CHECK(xbox_LockstepMode() == 1);
    xbox_LockstepDeclare(SIM_VA, SIM_SIZE, "sim");
    xbox_LockstepSetMemory((uintptr_t)s_sim - SIM_VA);
    s_g0 = xbox_GuestNowNs();
    {
#ifdef _WIN32
        CreateThread(NULL, 0, title_thread, NULL, 0, NULL);
#else
        pthread_t t;
        pthread_create(&t, NULL, title_thread, NULL);
#endif
    }
    /* The renderer: takes each flip in its own time, then releases its
     * vblank. The 30th release's hash ends the process (lockstep_ticks). */
    for (k = 0; k < 1000; k++) {
        while (s_flipped <= k)
            xbox_HostSleepNs(100000u);
        host_jitter(&s);
        xbox_TimeWarpTo(s_g0 + (uint64_t)(k + 1) * FRAME_NS);
    }
    fprintf(stderr, "FAIL: lockstep_ticks did not end the run\n");
    return 1;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    int r;

    if (!strcmp(mode, "unit"))
        r = unit();
    else if (!strcmp(mode, "clock1"))
        r = clock1();
    else if (!strcmp(mode, "clock2"))
        r = clock2();
    else if (!strcmp(mode, "game") && argc >= 4)
        r = game(argv[2], (unsigned)atoi(argv[3]), argc > 4 ? atoi(argv[4]) : -1);
    else {
        fprintf(stderr, "usage: lockstep_test unit|clock1|clock2|game PATH SEED [BUG_TICK]\n");
        return 2;
    }
    if (!r)
        printf("lockstep %s: ok\n", mode);
    return r;
}

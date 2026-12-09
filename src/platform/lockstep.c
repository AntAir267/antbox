/*
 * lockstep.c - see lockstep.h. Written for AntBox; the gate's idea (a tick
 * clock and per-tick state hashes compared between two runs) is the one
 * recompose and DirectXbox use (GPL: the idea only, none of their code).
 */
#include "lockstep.h"
#include "host_time.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

/* ── Hash ─────────────────────────────────────────────────────── */

#define LS_K1 0x9E3779B97F4A7C15ull
#define LS_K2 0xC2B2AE3D27D4EB4Full

static uint64_t ls_step(uint64_t h, uint64_t w)
{
    /* Each step is a bijection of h for a given word, and w * K2 one of w,
     * so two inputs that differ in one word always hash apart. */
    h ^= w * LS_K2;
    h = (h << 31) | (h >> 33);
    return h * LS_K1;
}

uint64_t ls_hash(const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = LS_K1 ^ ((uint64_t)n * LS_K2);
    size_t i = 0;

    /* Guest memory is little-endian, and so is every host AntBox runs on:
     * the words are read as stored. */
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, b + i, 8);
        h = ls_step(h, w);
    }
    if (i < n) {
        uint64_t w = 0;
        size_t k;
        for (k = 0; i + k < n; k++)
            w |= (uint64_t)b[i + k] << (8 * k);
        h = ls_step(h, w);
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
}

uint32_t ls_chunk_count(const LsRange *r, int n)
{
    uint32_t c = 0;
    int i;
    for (i = 0; i < n; i++)
        c += (r[i].len + LS_CHUNK - 1) / LS_CHUNK;
    return c;
}

void ls_hash_ranges(const LsRange *r, int n, uintptr_t offset, uint64_t *out)
{
    int i;
    for (i = 0; i < n; i++) {
        uint32_t off;
        for (off = 0; off < r[i].len; off += LS_CHUNK) {
            uint32_t len = r[i].len - off < LS_CHUNK ? r[i].len - off : LS_CHUNK;
            *out++ = ls_hash((const void *)((uintptr_t)r[i].va + off + offset), len);
        }
    }
}

int ls_parse_ranges(const char *s, LsRange *out, int max)
{
    int n = 0;

    while (s && *s) {
        char *end, sep;
        unsigned long long lo, hi;
        while (*s == ',' || *s == ' ')
            s++;
        if (!*s)
            break;
        lo = strtoull(s, &end, 0);
        if (end == s || (*end != '-' && *end != '+'))
            return -1;
        sep = *end;
        s = end + 1;
        hi = strtoull(s, &end, 0);
        if (end == s)
            return -1;
        if (sep == '+')
            hi += lo;
        if (hi <= lo || hi > 0x100000000ull || n >= max)
            return -1;
        out[n].va = (uint32_t)lo;
        out[n].len = (uint32_t)(hi - lo);
        snprintf(out[n].name, sizeof out[n].name, "0x%08X", (unsigned)lo);
        n++;
        s = end;
        if (*s && *s != ',')
            return -1;
    }
    return n;
}

/* ── Trace ────────────────────────────────────────────────────── */

struct LsTrace {
    FILE *f;
    uint32_t chunks;
    uint64_t *last;
    int first;
};

static void put32(FILE *f, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    fwrite(b, 1, 4, f);
}

static void put64(FILE *f, uint64_t v)
{
    put32(f, (uint32_t)v);
    put32(f, (uint32_t)(v >> 32));
}

LsTrace *ls_trace_open(const char *path, const LsRange *r, int n, uint32_t mode)
{
    LsTrace *t = (LsTrace *)calloc(1, sizeof *t);
    int i;

    if (!t)
        return NULL;
    t->chunks = ls_chunk_count(r, n);
    t->last = (uint64_t *)calloc(t->chunks ? t->chunks : 1, sizeof *t->last);
    t->f = fopen(path, "wb");
    if (!t->f || !t->last) {
        if (t->f)
            fclose(t->f);
        free(t->last);
        free(t);
        return NULL;
    }
    t->first = 1;
    fwrite("AXLSTEP1", 1, 8, t->f);
    put32(t->f, 1);
    put32(t->f, LS_CHUNK);
    put32(t->f, mode);
    put32(t->f, (uint32_t)n);
    for (i = 0; i < n; i++) {
        char name[LS_NAME_LEN];
        memset(name, 0, sizeof name);
        strncpy(name, r[i].name, sizeof name - 1);
        put32(t->f, r[i].va);
        put32(t->f, r[i].len);
        fwrite(name, 1, sizeof name, t->f);
    }
    fflush(t->f);
    return t;
}

int ls_trace_tick(LsTrace *t, uint32_t tick, uint32_t flags, const uint64_t *h)
{
    uint32_t i, changed = 0;

    if (!t)
        return -1;
    for (i = 0; i < t->chunks; i++)
        changed += t->first || h[i] != t->last[i];
    put32(t->f, tick);
    put32(t->f, flags);
    put32(t->f, changed);
    for (i = 0; i < t->chunks; i++) {
        if (t->first || h[i] != t->last[i]) {
            put32(t->f, i);
            put64(t->f, h[i]);
            t->last[i] = h[i];
        }
    }
    t->first = 0;
    /* A run may end any way (a crash is a finding too): every record is on
     * disk when the next tick starts. */
    fflush(t->f);
    return ferror(t->f) ? -1 : 0;
}

void ls_trace_close(LsTrace *t)
{
    if (!t)
        return;
    fclose(t->f);
    free(t->last);
    free(t);
}

/* ── In a run ─────────────────────────────────────────────────── */

#ifdef _WIN32
static SRWLOCK s_mu = SRWLOCK_INIT;
#define mu_lock()    AcquireSRWLockExclusive(&s_mu)
#define mu_unlock()  ReleaseSRWLockExclusive(&s_mu)
#else
static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
#define mu_lock()    pthread_mutex_lock(&s_mu)
#define mu_unlock()  pthread_mutex_unlock(&s_mu)
#endif

static struct {
    LsRange decl[LS_MAX_RANGES], def[LS_MAX_RANGES], r[LS_MAX_RANGES];
    int ndecl, ndef, n;
    uintptr_t offset;
    int started;           /* ranges fixed, trace open (or failed: t NULL) */
    int point;             /* the title hashes at its own point */
    uint32_t chunks;
    uint64_t *cur, *nxt;
    LsTrace *t;
    uint64_t settle_ns, stop_at;
    unsigned unsettled;
} S;

static void add_range(LsRange *a, int *n, uint32_t va, uint32_t len, const char *name)
{
    if (*n >= LS_MAX_RANGES || !len)
        return;
    a[*n].va = va;
    a[*n].len = len;
    memset(a[*n].name, 0, LS_NAME_LEN);
    strncpy(a[*n].name, name ? name : "?", LS_NAME_LEN - 1);
    (*n)++;
}

void xbox_LockstepDeclare(uint32_t va, uint32_t len, const char *name)
{
    if (xbox_LockstepMode() <= 0)
        return;
    mu_lock();
    if (S.started)
        fprintf(stderr, "[LOCKSTEP] %s 0x%08X+0x%X declared after the trace began:"
                " not hashed (declare from main, before the first frame)\n",
                name ? name : "?", va, len);
    else
        add_range(S.decl, &S.ndecl, va, len, name);
    mu_unlock();
}

void xbox_LockstepDefaultRange(uint32_t va, uint32_t len, const char *name)
{
    if (xbox_LockstepMode() <= 0)
        return;
    mu_lock();
    if (!S.started)
        add_range(S.def, &S.ndef, va, len, name);
    mu_unlock();
}

/* Under s_mu. Fix the ranges and open the trace, once. */
static int ls_start(void)
{
    const char *env, *path;
    const LsRange *src = NULL;
    const char *from = "";
    int i, n = 0;

    if (S.started)
        return S.t != NULL;
    S.started = 1;
    env = recomp_env(RENV_LOCKSTEP_RANGES);
    if (env && *env) {
        n = ls_parse_ranges(env, S.r, LS_MAX_RANGES);
        if (n <= 0) {
            fprintf(stderr, "[LOCKSTEP] lockstep_ranges=%s: not lo-hi,va+len,...; no trace\n", env);
            return 0;
        }
        from = "lockstep_ranges";
    } else if (S.ndecl) {
        src = S.decl, n = S.ndecl, from = "the title's (xbox_LockstepDeclare)";
    } else if (S.ndef) {
        src = S.def, n = S.ndef, from = "the XBE's .data/.bss";
    } else {
        fprintf(stderr, "[LOCKSTEP] no state to hash (no lockstep_ranges, none declared,"
                " no .data/.bss): no trace\n");
        return 0;
    }
    if (src)
        memcpy(S.r, src, (size_t)n * sizeof *src);
    S.n = n;
    S.chunks = ls_chunk_count(S.r, n);
    S.cur = (uint64_t *)calloc(S.chunks ? S.chunks : 1, sizeof *S.cur);
    S.nxt = (uint64_t *)calloc(S.chunks ? S.chunks : 1, sizeof *S.nxt);
    path = recomp_env(RENV_LOCKSTEP_TRACE);
    if (!path || !*path)
        path = "lockstep.trace";
    S.t = (S.cur && S.nxt) ? ls_trace_open(path, S.r, n, (uint32_t)xbox_LockstepMode()) : NULL;
    if (!S.t) {
        fprintf(stderr, "[LOCKSTEP] cannot write the trace %s: no trace\n", path);
        return 0;
    }
    S.settle_ns = (uint64_t)recomp_env_int(RENV_LOCKSTEP_SETTLE, 20) * 1000000u;
    S.stop_at = (uint64_t)recomp_env_int(RENV_LOCKSTEP_TICKS, 0);
    fprintf(stderr, "[LOCKSTEP] trace %s: %d range(s) from %s, %u chunks of %u bytes:\n",
            path, n, from, S.chunks, LS_CHUNK);
    for (i = 0; i < n; i++)
        fprintf(stderr, "[LOCKSTEP]   %-12s 0x%08X-0x%08X\n", S.r[i].name, S.r[i].va,
                S.r[i].va + S.r[i].len);
    fflush(stderr);
    return 1;
}

/* Under s_mu: one record, then the end of the run when lockstep_ticks says. */
static void ls_write(uint64_t tick, unsigned flags)
{
    ls_trace_tick(S.t, (uint32_t)tick, flags, S.cur);
    if (S.stop_at && tick + 1 >= S.stop_at) {
        ls_trace_close(S.t);
        S.t = NULL;
        fprintf(stderr, "[LOCKSTEP] %llu ticks traced (lockstep_ticks); %u did not settle;"
                " the run ends\n", (unsigned long long)(tick + 1), S.unsettled);
        fflush(NULL);
        /* Not exit(): the title's threads are still running, and the
         * renderer's static destructors would run under them. */
        _Exit(0);
    }
}

/* The release hook (host_time.c): the tick that ends, hashed once the state
 * has stopped changing. */
static void ls_on_tick(uint64_t tick, unsigned flags)
{
    uint64_t t0;

    mu_lock();
    if (S.point || !ls_start()) {
        mu_unlock();
        return;
    }
    ls_hash_ranges(S.r, S.n, S.offset, S.cur);
    if (S.settle_ns) {
        t0 = xbox_HostNowNs();
        for (;;) {
            uint64_t *sw;
            if (xbox_HostNowNs() - t0 >= S.settle_ns) {
                flags |= LOCKSTEP_FLAG_UNSETTLED;
                if (S.unsettled++ < 10)
                    fprintf(stderr, "[LOCKSTEP] tick %llu: the state still changed after"
                            " %llu ms; hashed as it was (flagged)\n", (unsigned long long)tick,
                            (unsigned long long)(S.settle_ns / 1000000u));
                break;
            }
            xbox_HostSleepNs(1000000u);
            ls_hash_ranges(S.r, S.n, S.offset, S.nxt);
            sw = S.cur, S.cur = S.nxt, S.nxt = sw;
            if (!memcmp(S.cur, S.nxt, (size_t)S.chunks * sizeof *S.cur))
                break;
        }
    }
    ls_write(tick, flags);
    mu_unlock();
}

void xbox_LockstepSetMemory(uintptr_t offset)
{
    if (xbox_LockstepMode() <= 0)
        return;
    mu_lock();
    S.offset = offset;
    mu_unlock();
    xbox_LockstepSetTickHook(ls_on_tick);
}

void xbox_LockstepHashPoint(void)
{
    if (xbox_LockstepMode() <= 0)
        return;
    mu_lock();
    if (!S.point) {
        S.point = 1;
        fprintf(stderr, "[LOCKSTEP] the title hashes at its own point from now on\n");
    }
    if (ls_start()) {
        ls_hash_ranges(S.r, S.n, S.offset, S.cur);
        ls_write(xbox_LockstepTicks(), LOCKSTEP_FLAG_POINT);
    }
    mu_unlock();
}

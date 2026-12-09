/*
 * timeline_trace.c - see timeline_trace.h.
 *
 * The idea (a Chrome trace-event timeline of the executor and the title's
 * threads, written for ui.perfetto.dev) is WNBDEV/xboxrecomp's frame
 * profiler, src/kernel/frame_trace.c at 70f8724 (MIT, (c) 2026 sp00nz).
 * Its recorder is a fixed array filled once for a window of seconds; this
 * one is a ring that keeps the newest events for as long as the run goes,
 * so the stretch that matters (the stutter just seen) is the one written.
 *
 * The ring: a writer takes the next index with one atomic add and fills
 * that slot, seqlock-style: the slot's sequence is cleared, the fields
 * stored, then the sequence set to index + 1. The reader keeps a slot only
 * when it reads the same, expected, sequence before and after copying it,
 * so a slot being written (or overwritten by the next lap) is skipped, not
 * torn. Two writers on one slot would need one of them preempted for a
 * whole lap of the ring mid-store; the copy check catches all but a store
 * interleaved exactly, and the worst case is one wrong event.
 */
#include "timeline_trace.h"
#include "recomp_env.h"
#include "recomp_exit_hook.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_lock = SRWLOCK_INIT;        /* rows and init */
static SRWLOCK s_flush_lock = SRWLOCK_INIT;  /* one write at a time */
#define TL_LOCK(l)   AcquireSRWLockExclusive(l)
#define TL_UNLOCK(l) ReleaseSRWLockExclusive(l)
#else
#include <pthread.h>
#include <unistd.h>
#if defined(__linux__) || defined(__ANDROID__)
#include <sys/prctl.h>      /* PR_GET_NAME: no _GNU_SOURCE needed */
#include <sys/syscall.h>
#endif
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_flush_lock = PTHREAD_MUTEX_INITIALIZER;
#define TL_LOCK(l)   pthread_mutex_lock(l)
#define TL_UNLOCK(l) pthread_mutex_unlock(l)
#endif

#if defined(_MSC_VER)
#define TL_THREAD_LOCAL __declspec(thread)
static uint64_t tl_fetch_add(volatile uint64_t *p)
{
    return (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)p, 1);
}
static uint64_t tl_load_acq(const volatile uint64_t *p)
{
    uint64_t v = *p;
    MemoryBarrier();
    return v;
}
static void tl_store_rel(volatile uint64_t *p, uint64_t v)
{
    MemoryBarrier();
    *p = v;
}
#define TL_FENCE() MemoryBarrier()
#else
#define TL_THREAD_LOCAL _Thread_local
static uint64_t tl_fetch_add(volatile uint64_t *p)
{
    return __atomic_fetch_add(p, 1, __ATOMIC_RELAXED);
}
static uint64_t tl_load_acq(const volatile uint64_t *p)
{
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
static void tl_store_rel(volatile uint64_t *p, uint64_t v)
{
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
#define TL_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif

#define TL_DEFAULT_EVENTS (1u << 18)
#define TL_ROWS 256

typedef struct {
    volatile uint64_t seq;      /* index + 1 once complete; 0 while written */
    const char *name;
    uint64_t t0, t1;            /* host ns; an instant has t1 == 0 */
    uint32_t arg;
    uint16_t row;
    uint16_t pad;
} TlEvent;

typedef struct {
    char name[48];
    uint64_t os_tid;            /* 0 for a track */
} TlRow;

volatile int xbox_tl_on_ = -1;
static TlEvent *s_ring;
static uint64_t s_mask;
static volatile uint64_t s_head;
static uint64_t s_t0;           /* the trace's zero */
static char *s_path;
static TlRow s_rows[TL_ROWS];
static volatile int s_nrows;
static TL_THREAD_LOCAL int t_row = -1;
static int s_hooks_set;

static uint64_t os_tid(void)
{
#ifdef _WIN32
    return (uint64_t)GetCurrentThreadId();
#elif defined(__APPLE__)
    uint64_t id = 0;
    pthread_threadid_np(NULL, &id);
    return id;
#elif defined(__linux__) || defined(__ANDROID__)
    return (uint64_t)syscall(SYS_gettid);
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}

/* A new row; under s_lock. -1 when the table is full (the events are then
 * dropped: 256 threads is not a run anyone reads as a timeline). */
static int row_new_locked(const char *name, uint64_t tid)
{
    int r = s_nrows;
    if (r >= TL_ROWS)
        return -1;
    snprintf(s_rows[r].name, sizeof s_rows[r].name, "%s", name);
    s_rows[r].os_tid = tid;
    s_nrows = r + 1;
    return r;
}

static int my_row(void)
{
    int r = t_row;
    char name[40];

    if (r >= 0)
        return r;
    name[0] = 0;
    /* The OS name until the thread names itself (xbox_log_thread_role). */
#if defined(__linux__) || defined(__ANDROID__)
    prctl(PR_GET_NAME, (unsigned long)name, 0, 0, 0);   /* 16 bytes at most */
#elif defined(__APPLE__)
    pthread_getname_np(pthread_self(), name, sizeof name);
#endif
    if (!name[0])
        snprintf(name, sizeof name, "thread");
    TL_LOCK(&s_lock);
    r = row_new_locked(name, os_tid());
    TL_UNLOCK(&s_lock);
    t_row = r < 0 ? TL_ROWS : r;   /* full: never asked again */
    return t_row;
}

void xbox_TlThreadName(const char *name)
{
    int r;

    if (!xbox_TlOn() || !name)
        return;
    r = my_row();
    if (r >= TL_ROWS)
        return;
    TL_LOCK(&s_lock);
    snprintf(s_rows[r].name, sizeof s_rows[r].name, "%s", name);
    TL_UNLOCK(&s_lock);
}

int xbox_TlTrack(const char *name)
{
    int r, i;

    if (!xbox_TlOn() || !name)
        return -1;
    TL_LOCK(&s_lock);
    for (i = 0; i < s_nrows; i++)
        if (!s_rows[i].os_tid && !strcmp(s_rows[i].name, name))
            break;
    r = i < s_nrows ? i : row_new_locked(name, 0);
    TL_UNLOCK(&s_lock);
    return r;
}

static void put(int row, const char *name, uint64_t t0, uint64_t t1, uint32_t arg)
{
    uint64_t i;
    TlEvent *e;

    if (row < 0 || row >= TL_ROWS || !s_ring)
        return;
    i = tl_fetch_add(&s_head);
    e = &s_ring[i & s_mask];
    tl_store_rel(&e->seq, 0);
    TL_FENCE();
    e->name = name;
    e->t0 = t0;
    e->t1 = t1;
    e->arg = arg;
    e->row = (uint16_t)row;
    tl_store_rel(&e->seq, i + 1);
}

void xbox_TlSpan(const char *name, uint64_t t0, uint64_t t1, uint32_t arg)
{
    if (!xbox_TlOn())
        return;
    put(my_row(), name, t0, t1 < t0 ? t0 : t1, arg);
}

void xbox_TlInstant(const char *name, uint64_t t, uint32_t arg)
{
    if (!xbox_TlOn())
        return;
    put(my_row(), name, t ? t : xbox_HostNowNs(), 0, arg);
}

void xbox_TlTrackSpan(int track, const char *name, uint64_t t0, uint64_t t1, uint32_t arg)
{
    if (!xbox_TlOn())
        return;
    put(track, name, t0, t1 < t0 ? t0 : t1, arg);
}

/* ── Writing ───────────────────────────────────────────────────────────── */

static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            fprintf(f, "\\%c", c);
        else if (c < 0x20)
            fprintf(f, "\\u%04x", c);
        else
            fputc(c, f);
    }
    fputc('"', f);
}

/* Microseconds from the trace's zero, as Chrome's format counts. */
static double us_of(uint64_t t)
{
    return t > s_t0 ? (double)(t - s_t0) / 1000.0 : 0.0;
}

static int replace_file(const char *tmp, const char *path)
{
#ifdef _WIN32
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(tmp, path);
#endif
}

long xbox_TlFlush(void)
{
    uint64_t h, n, lo, j, w0;
    long written = 0;
    size_t plen;
    char *tmp;
    FILE *f;
    int r, nrows;
    TlRow rows[TL_ROWS];

    if (xbox_tl_on_ <= 0 || !s_ring || !s_path)
        return -1;
    w0 = xbox_HostNowNs();
    TL_LOCK(&s_flush_lock);
    plen = strlen(s_path);
    tmp = (char *)malloc(plen + 5);
    if (!tmp) {
        TL_UNLOCK(&s_flush_lock);
        return -1;
    }
    memcpy(tmp, s_path, plen);
    memcpy(tmp + plen, ".tmp", 5);
    f = fopen(tmp, "wb");
    if (!f) {
        fprintf(stderr, "[TIMELINE] cannot write %s\n", tmp);
        free(tmp);
        TL_UNLOCK(&s_flush_lock);
        return -1;
    }
    setvbuf(f, NULL, _IOFBF, 1 << 20);

    TL_LOCK(&s_lock);
    nrows = s_nrows;
    memcpy(rows, s_rows, sizeof rows[0] * (size_t)nrows);
    TL_UNLOCK(&s_lock);

    fprintf(f, "{\"displayTimeUnit\":\"ms\",\"traceEvents\":[\n"
               "{\"ph\":\"M\",\"name\":\"process_name\",\"pid\":1,\"tid\":0,"
               "\"args\":{\"name\":\"recomp\"}}");
    for (r = 0; r < nrows; r++) {
        char label[80];
        if (rows[r].os_tid)
            snprintf(label, sizeof label, "%.47s [%llu]", rows[r].name,
                     (unsigned long long)rows[r].os_tid);
        else
            snprintf(label, sizeof label, "%.47s", rows[r].name);
        fprintf(f, ",\n{\"ph\":\"M\",\"name\":\"thread_name\",\"pid\":1,\"tid\":%d,"
                   "\"args\":{\"name\":", r + 1);
        json_str(f, label);
        fprintf(f, "}},\n{\"ph\":\"M\",\"name\":\"thread_sort_index\",\"pid\":1,"
                   "\"tid\":%d,\"args\":{\"sort_index\":%d}}", r + 1, r);
    }

    h = tl_load_acq(&s_head);
    n = h < s_mask + 1 ? h : s_mask + 1;
    lo = h - n;
    for (j = lo; j < h; j++) {
        const TlEvent *e = &s_ring[j & s_mask];
        TlEvent c;
        uint64_t s1 = tl_load_acq(&e->seq);
        if (s1 != j + 1)
            continue;                   /* being written, or lapped */
        c.name = e->name;
        c.t0 = e->t0;
        c.t1 = e->t1;
        c.arg = e->arg;
        c.row = e->row;
        TL_FENCE();
        if (tl_load_acq(&e->seq) != s1 || !c.name || c.row >= nrows)
            continue;
        fprintf(f, ",\n{\"ph\":\"%s\",\"name\":", c.t1 ? "X" : "i");
        json_str(f, c.name);
        if (c.t1)
            fprintf(f, ",\"pid\":1,\"tid\":%d,\"ts\":%.3f,\"dur\":%.3f,\"args\":{\"arg\":%u}}",
                    c.row + 1, us_of(c.t0), (double)(c.t1 - c.t0) / 1000.0, c.arg);
        else
            fprintf(f, ",\"s\":\"t\",\"pid\":1,\"tid\":%d,\"ts\":%.3f,\"args\":{\"arg\":%u}}",
                    c.row + 1, us_of(c.t0), c.arg);
        written++;
    }
    fprintf(f, "\n]}\n");
    r = ferror(f);
    if (fclose(f) || r || replace_file(tmp, s_path)) {
        fprintf(stderr, "[TIMELINE] write of %s failed\n", s_path);
        written = -1;
    }
    free(tmp);
    TL_UNLOCK(&s_flush_lock);
    /* The write's own cost, on the thread that paid it. */
    if (written >= 0)
        xbox_TlSpan("timeline write", w0, xbox_HostNowNs(), (uint32_t)written);
    return written;
}

/* ── Start and stop ────────────────────────────────────────────────────── */

static void at_exit(void)
{
    long n = xbox_TlFlush();
    if (n >= 0)
        fprintf(stderr, "[TIMELINE] %ld events written to %s (ui.perfetto.dev)\n", n, s_path);
}

static void at_window_exit(const char *why)
{
    (void)why;
    at_exit();
}

static unsigned s_every_s;

#ifdef _WIN32
static DWORD WINAPI flusher(LPVOID p)
#else
static void *flusher(void *p)
#endif
{
    (void)p;
    xbox_TlThreadName("timeline");
    while (xbox_tl_on_ > 0) {
        xbox_HostSleepNs((uint64_t)s_every_s * 1000000000ull);
        if (xbox_tl_on_ > 0)
            xbox_TlFlush();
    }
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

/* Under s_lock. 0 on success. */
static int start_locked(const char *path, unsigned events)
{
    uint64_t size = 1;

    if (!events)
        events = TL_DEFAULT_EVENTS;
    if (events < 1024)
        events = 1024;
    while (size < events)
        size <<= 1;
    s_ring = (TlEvent *)calloc((size_t)size, sizeof *s_ring);
    s_path = (char *)malloc(strlen(path) + 1);
    if (!s_ring || !s_path) {
        free(s_ring);
        free(s_path);
        s_ring = NULL;
        s_path = NULL;
        return -1;
    }
    strcpy(s_path, path);
    s_mask = size - 1;
    s_head = 0;
    s_t0 = xbox_HostNowNs();
    return 0;
}

int xbox_TlInit(void)
{
    if (xbox_tl_on_ >= 0)
        return xbox_tl_on_;
    TL_LOCK(&s_lock);
    if (xbox_tl_on_ < 0) {
        const char *p = recomp_env(RENV_TIMELINE_TRACE);
        int on = 0;
        if (p && *p && strcmp(p, "0")) {
            const char *path = strcmp(p, "1") ? p : "timeline.json";
            unsigned ev = (unsigned)recomp_env_ulong(RENV_TIMELINE_EVENTS, 0);
            if (!start_locked(path, ev)) {
                on = 1;
                fprintf(stderr, "[TIMELINE] recording the newest %llu events, written to %s"
                        " at exit (RECOMP_TRACE=timeline)\n",
                        (unsigned long long)(s_mask + 1), path);
            } else {
                fprintf(stderr, "[TIMELINE] no memory for the ring\n");
            }
        }
#ifdef _WIN32
        MemoryBarrier();
#else
        __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
        xbox_tl_on_ = on;
        if (on && !s_hooks_set) {
            s_hooks_set = 1;
            atexit(at_exit);
            recomp_exit_hook_add(at_window_exit);
            s_every_s = (unsigned)recomp_env_ulong(RENV_TIMELINE_SECS, 0);
            if (s_every_s) {
#ifdef _WIN32
                HANDLE th = CreateThread(NULL, 0, flusher, NULL, 0, NULL);
                if (th)
                    CloseHandle(th);
#else
                pthread_t th;
                if (!pthread_create(&th, NULL, flusher, NULL))
                    pthread_detach(th);
#endif
            }
        }
    }
    TL_UNLOCK(&s_lock);
    return xbox_tl_on_;
}

void xbox_TlStart(const char *path, unsigned events)
{
    TL_LOCK(&s_lock);
    if (xbox_tl_on_ <= 0 && !start_locked(path, events))
        xbox_tl_on_ = 1;
    TL_UNLOCK(&s_lock);
}

void xbox_TlStop(void)
{
    if (xbox_tl_on_ <= 0)
        return;
    xbox_TlFlush();
    TL_LOCK(&s_flush_lock);
    TL_LOCK(&s_lock);
    xbox_tl_on_ = 0;
    free(s_ring);
    free(s_path);
    s_ring = NULL;
    s_path = NULL;
    TL_UNLOCK(&s_lock);
    TL_UNLOCK(&s_flush_lock);
}

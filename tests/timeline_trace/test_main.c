/*
 * RECOMP_TRACE=timeline (src/platform/timeline_trace.h): spans from two
 * threads written as Chrome trace-event JSON.
 *
 *   rows      each thread gets its row, named by xbox_TlThreadName; a
 *             track is a row of its own
 *   nesting   spans recorded inside one another (the inner one ends, and
 *             is recorded, first) come out nested on their thread's row;
 *             tools/perf/timeline.py --check, the second ctest step,
 *             parses the file and verifies it
 *   bounded   a ring of n events keeps the newest n: a flush after more
 *             writes n, and those are the last ones
 *   off       with the trace off nothing is recorded and xbox_TlNow is 0
 *
 * Usage: timeline_trace_test <out.json> [<wrap.json>]
 */
#include "timeline_trace.h"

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

static uint64_t s_base;

/* frame [0, 1000] us > walk [100, 600] > hold [200, 300]; then walk2
 * [700, 900]; an instant at 950. Inner spans are recorded first, as a
 * call site records them (at their end). */
static void record_row(uint64_t off_us)
{
    uint64_t b = s_base + off_us * 1000u;
    xbox_TlSpan("hold", b + 200000u, b + 300000u, 3);
    xbox_TlSpan("walk", b + 100000u, b + 600000u, 2);
    xbox_TlSpan("walk", b + 700000u, b + 900000u, 2);
    xbox_TlInstant("flip", b + 950000u, 7);
    xbox_TlSpan("frame", b, b + 1000000u, 1);
}

#ifdef _WIN32
static DWORD WINAPI worker(LPVOID p)
#else
static void *worker(void *p)
#endif
{
    (void)p;
    xbox_TlThreadName("worker \"two\"");   /* a name that needs escaping */
    record_row(250);                        /* overlaps main's in time: other row */
#ifdef _WIN32
    return 0;
#else
    return NULL;
#endif
}

static long count_in(const char *path, const char *needle)
{
    FILE *f = fopen(path, "rb");
    long n = 0, len;
    char *buf, *p;

    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (char *)malloc((size_t)len + 1);
    if (!buf || fread(buf, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        free(buf);
        return -1;
    }
    buf[len] = 0;
    fclose(f);
    for (p = buf; (p = strstr(p, needle)) != NULL; p++)
        n++;
    free(buf);
    return n;
}

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : "timeline_test.json";
    const char *wrap = argc > 2 ? argv[2] : "timeline_wrap.json";
    int track, i;
    long n;

    /* Off: nothing, and the clock reads 0 so call sites skip their ends. */
    xbox_tl_on_ = 0;
    CHECK(xbox_TlNow() == 0);
    xbox_TlSpan("never", 1, 2, 0);
    CHECK(xbox_TlFlush() == -1);

    xbox_TlStart(out, 0);
    CHECK(xbox_TlOn());
    s_base = xbox_HostNowNs();
    xbox_TlThreadName("main");
    record_row(0);
    track = xbox_TlTrack("guest frames");
    CHECK(track >= 0);
    CHECK(xbox_TlTrack("guest frames") == track);
    /* Abutting spans on a track: nested is not needed, crossing is not. */
    xbox_TlTrackSpan(track, "frame", s_base, s_base + 500000u, 1);
    xbox_TlTrackSpan(track, "frame", s_base + 500000u, s_base + 1000000u, 2);
    {
#ifdef _WIN32
        HANDLE th = CreateThread(NULL, 0, worker, NULL, 0, NULL);
        WaitForSingleObject(th, INFINITE);
        CloseHandle(th);
#else
        pthread_t th;
        pthread_create(&th, NULL, worker, NULL);
        pthread_join(th, NULL);
#endif
    }
    /* The spans above are stamped up to 1.25 ms ahead; the flush's own
     * span on main's row must come after them, not cross them. */
    while (xbox_HostNowNs() < s_base + 1300000u)
        xbox_HostSleepNs(200000u);
    n = xbox_TlFlush();
    /* 5 a row x 2 + 2 on the track; the flush's own span comes after. */
    CHECK(n == 12);
    xbox_TlStop();
    CHECK(!xbox_TlOn());
    CHECK(count_in(out, "\"thread_name\"") == 3);
    CHECK(count_in(out, "\"name\":\"main [") == 1);
    CHECK(count_in(out, "worker \\\"two\\\" [") == 1);
    CHECK(count_in(out, "\"name\":\"walk\"") == 4);
    /* The final flush (xbox_TlStop) also has the first flush's own span. */
    CHECK(count_in(out, "\"name\":\"timeline write\"") == 1);

    /* Bounded: a ring of 1024 (the least) after 5000 spans holds the last
     * 1024; the oldest kept is span 5000 - 1024. */
    xbox_TlStart(wrap, 1024);
    for (i = 0; i < 5000; i++)
        xbox_TlSpan("w", s_base + (uint64_t)i * 1000u, s_base + (uint64_t)i * 1000u + 500u,
                    (uint32_t)i);
    n = xbox_TlFlush();
    CHECK(n == 1024);
    /* The flush's own span took the oldest slot (3976's), so the last
     * write (xbox_TlStop's) starts at 3977. */
    xbox_TlStop();
    CHECK(count_in(wrap, "\"name\":\"w\"") == 1023);
    CHECK(count_in(wrap, "\"arg\":3976}") == 0);
    CHECK(count_in(wrap, "\"arg\":3977}") == 1);
    CHECK(count_in(wrap, "\"arg\":4999}") == 1);

    if (!s_fail)
        printf("timeline_trace: ok\n");
    return s_fail;
}

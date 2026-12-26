/*
 * The hang watchdog's decision (hang_watch.h), on a made clock.
 *
 * Before: a process stopped for more than the limit (a debugger, Ctrl-Z), or a
 * PC that slept on Windows, was reported as a hang the moment it went on, with
 * a dump of guest memory, unless a flip came before the next look.
 */
#include "hang_watch.h"

#include <stdio.h>

static int failures;
static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static uint64_t now;
static unsigned stalled;

static hang_watch_event pass(hang_watch *w, uint32_t flips, uint64_t step)
{
    now += step;
    hang_watch_gap(w, now);
    return hang_watch_step(w, now, flips, 15, &stalled);
}

/* 250 ms passes until something happens; the ms that took. */
static uint64_t until(hang_watch *w, uint32_t flips, hang_watch_event want)
{
    uint64_t t0 = now;
    while (now - t0 < 200000) {
        hang_watch_event e = pass(w, flips, 250);
        if (e != HANG_WATCH_QUIET)
            return e == want ? now - t0 : 0;
    }
    return 0;
}

int main(void)
{
    hang_watch w;

    /* An ordinary hang. */
    now = 1000;
    hang_watch_init(&w, now, 0);
    check(pass(&w, 7, 250) == HANG_WATCH_QUIET, "a flip is nothing to report");
    check(until(&w, 7, HANG_WATCH_REPORT) == 15000 && stalled == 15, "15 s without a flip is a hang");
    check(until(&w, 7, HANG_WATCH_STILL) == 15000 && stalled == 30, "and said again 15 s later");
    check(pass(&w, 8, 250) == HANG_WATCH_RESUMED && stalled == 30, "a flip ends it");
    check(until(&w, 8, HANG_WATCH_REPORT) == 15000, "the next one is reported too");

    /* Before the first flip: 60 s. */
    hang_watch_init(&w, now, 0);
    check(until(&w, 0, HANG_WATCH_REPORT) == 60000, "60 s before the first flip");

    /* Stopped for a minute with no flip since the last look. */
    hang_watch_init(&w, now, 0);
    pass(&w, 9, 250);
    check(pass(&w, 9, 60000) == HANG_WATCH_QUIET, "a stop of 60 s is not a hang");
    check(until(&w, 9, HANG_WATCH_REPORT) == 15000 && stalled == 15, "a real one after it is, 15 s on");

    /* 10 s into a hang, a stop: the 10 s count, the stop does not. */
    hang_watch_init(&w, now, 0);
    pass(&w, 9, 250);
    for (int i = 0; i < 40; i++)
        pass(&w, 9, 250);
    pass(&w, 9, 60000);
    check(until(&w, 9, HANG_WATCH_REPORT) == 5000, "a hang from before the stop keeps its count");

    printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

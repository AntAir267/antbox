/*
 * hang_watch.h - when the hang watchdog reports (xbox_crash.c, hang_loop),
 * apart from its clock and its report so a test can drive it.
 */
#ifndef XBOX_HANG_WATCH_H
#define XBOX_HANG_WATCH_H

#include <stdint.h>

/* The loop looks every 250 ms; a pass this much later than the last one means
 * the process was stopped, or the PC slept (Windows, whose clock counts it). */
#define HANG_WATCH_GAP_MS 2000u

typedef struct {
    uint64_t prev;          /* the last pass, ms */
    uint64_t t_last;        /* when the flip count last moved */
    uint64_t next_note;
    uint32_t last;          /* the flip count then */
    int      reported;
} hang_watch;

typedef enum { HANG_WATCH_QUIET, HANG_WATCH_REPORT, HANG_WATCH_STILL, HANG_WATCH_RESUMED } hang_watch_event;

static inline void hang_watch_init(hang_watch *w, uint64_t now, uint32_t flips)
{
    w->prev = w->t_last = now;
    w->next_note = 0;
    w->last = flips;
    w->reported = 0;
}

/* Once each pass, first: the time nothing ran, 0 on an ordinary pass. It is
 * left out of the count, which keeps what it had before the gap. Counted, it
 * gave a hang report and a memory dump as the game went on. */
static inline uint64_t hang_watch_gap(hang_watch *w, uint64_t now)
{
    uint64_t gap = now - w->prev;

    w->prev = now;
    if (gap <= HANG_WATCH_GAP_MS)
        return 0;
    w->t_last += gap;
    w->next_note += gap;
    return gap;
}

/* What to do about this pass; *stalled_s is the seconds without a flip. */
static inline hang_watch_event hang_watch_step(hang_watch *w, uint64_t now, uint32_t flips,
                                               unsigned hang_secs, unsigned *stalled_s)
{
    unsigned limit;

    *stalled_s = (unsigned)((now - w->t_last) / 1000);
    if (flips != w->last) {
        int was = w->reported;
        w->last = flips;
        w->t_last = now;
        w->reported = 0;
        return was ? HANG_WATCH_RESUMED : HANG_WATCH_QUIET;
    }
    /* Boot to the first flip loads and decodes; give it longer. */
    limit = flips ? hang_secs : (hang_secs > 60 ? hang_secs : 60);
    if (w->reported ? now < w->next_note : now - w->t_last < limit * 1000ull)
        return HANG_WATCH_QUIET;
    w->next_note = now + hang_secs * 1000ull;
    if (w->reported)
        return HANG_WATCH_STILL;
    w->reported = 1;
    return HANG_WATCH_REPORT;
}

#endif /* XBOX_HANG_WATCH_H */

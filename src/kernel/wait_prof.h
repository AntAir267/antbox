/*
 * wait_prof.h - the kernel wait profiler's table (wait_prof.c).
 *
 * RECOMP_TRACE=wait_prof (kernel_wait_prof.c): every kernel call that can
 * block -- the waits, KeDelayExecutionThread, file I/O, a critical section
 * that may be held (xbox_WakeOrdinalBlocks) -- is timed and charged to
 * (thread, ordinal, guest call site, the next two return addresses found
 * up the guest stack). At exit the sites are printed by total time, with
 * their call counts, longest call and timeouts.
 *
 * This header and wait_prof.c need only the C library, so the table can be
 * tested by itself (tests/kernel_wait_prof); the caller holds a lock.
 *
 * The idea, and the "via" return addresses, are from the RECOMP_WAIT_PROF
 * profiler of LegendaryXP's MechAssault2-recomp (MIT, (c) 2026 thebe;
 * patches/xboxrecomp-ma2-runtime.patch), which printed the costliest sites
 * every two seconds. This one keeps the whole run and reports at exit.
 */
#ifndef XBOXRECOMP_WAIT_PROF_H
#define XBOXRECOMP_WAIT_PROF_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define WAIT_PROF_SITES 1024     /* distinct (thread, ordinal, site, via) kept */
#define WAIT_PROF_VIA   2

typedef struct {
    uint32_t thread;             /* small per-run thread number */
    uint32_t ordinal;
    uint32_t caller;             /* the guest return address of the kernel call */
    uint32_t via[WAIT_PROF_VIA]; /* the next return addresses up the stack, 0 if none */
    uint32_t n, timeouts;
    uint64_t tot_ns, max_ns;
    int      used;
} WaitProfSite;

typedef struct {
    WaitProfSite site[WAIT_PROF_SITES];
    uint64_t dropped;            /* calls of sites that did not fit */
    uint64_t calls;
} WaitProfTable;

/* STATUS_TIMEOUT, what a wait returns when its timeout ran out */
#define WAIT_PROF_STATUS_TIMEOUT 0x00000102u

void wait_prof_clear(WaitProfTable *t);
void wait_prof_add(WaitProfTable *t, uint32_t thread, uint32_t ordinal, uint32_t caller,
                   const uint32_t via[WAIT_PROF_VIA], uint64_t ns, uint32_t status);

/* The first WAIT_PROF_VIA words of stack[0..n) inside [code_lo, code_hi)
 * other than caller, into via (0 where none): return addresses further up
 * the guest stack, roughly (a stale word that looks like code can show up).
 * Returns how many were found. */
int wait_prof_via(const uint32_t *stack, size_t n, uint32_t caller,
                  uint32_t code_lo, uint32_t code_hi, uint32_t via[WAIT_PROF_VIA]);

/* The name of a blocking ordinal, or NULL. */
const char *wait_prof_name(uint32_t ordinal);

/* Writes the top sites by total time (all with top 0); returns how many
 * were written. Sorts the table in place. */
size_t wait_prof_report(WaitProfTable *t, FILE *f, size_t top);

#endif

/*
 * kernel_wait_prof.h - RECOMP_TRACE=wait_prof, the per-call-site kernel
 * wait profiler (kernel_wait_prof.c; the table is wait_prof.c).
 *
 * Off by default. On, the kernel thunk dispatch times every call of an
 * ordinal that can block (xbox_WakeOrdinalBlocks: KeWaitForSingleObject /
 * MultipleObjects, the Nt waits, KeDelayExecutionThread, NtYieldExecution,
 * file opens, reads and writes, RtlEnterCriticalSection) and charges it to
 * the thread, the ordinal, the guest call site and the next two return
 * addresses up the guest stack. The table is written at exit, by total
 * time: RECOMP_TRACE=wait_prof to stderr, wait_prof=<file> to a file;
 * wait_prof_top=<n> rows (default 40, 0 all).
 *
 * RECOMP_TRACE=kwait has the same calls second by second; this is the whole
 * run in one table, with the callers' callers.
 */
#ifndef XBOXRECOMP_KERNEL_WAIT_PROF_H
#define XBOXRECOMP_KERNEL_WAIT_PROF_H

#include <stdint.h>

extern int xbox_wait_prof_state_;      /* -1 not read yet, 0 off, 1 on */
int xbox_WaitProfInit(void);
static inline int xbox_WaitProfOn(void)
{
    int s = xbox_wait_prof_state_;
    return s > 0 || (s < 0 && xbox_WaitProfInit());
}

/* One blocking call: its ordinal, the guest call site, the guest address
 * just past its stack arguments (where the caller's frame goes on), its
 * wall time and the status it returned. */
void xbox_WaitProfCall(uint32_t ordinal, uint32_t caller, uint32_t stack_after_args,
                       uint64_t ns, uint32_t status);

/* Write the table now (it is also written at exit). */
void xbox_WaitProfReport(void);

#endif

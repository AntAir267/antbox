/*
 * What an ended thread leaves behind on a POSIX host -- written to fail.
 * (Stacks are counted distinct and per address here, not per mapping: on
 * this kernel the leaked stacks merged into two mappings and the original
 * count passed on the old shim.)
 *
 * On the console a thread's stack goes when the thread ends, while its
 * object, with the exit code, lasts as long as a handle to it is open. The
 * shim's CreateThread started joinable threads and never joined them, so
 * every thread that ended kept its stack mapped: two hundred of them took
 * 1.6 GiB of address space.
 *
 *   1. Threads that end, with their handles closed, give their stacks back:
 *      of the 4 MiB stacks sixty-four of them ran on, fewer than a quarter
 *      are still mapped once they have ended (glibc keeps a few for the next
 *      threads). The stacks are counted, not the address space: a thread
 *      that allocates is given a malloc arena, 64 MiB of address space that
 *      glibc keeps for the next threads, and these threads allocate. Left
 *      out under the thread sanitizer, which keeps ended threads itself.
 *   2. A thread that has ended is not reached through its handle:
 *      terminating it leaves a newer thread running, also when the newer
 *      thread was given the ended one's stack, and so its pthread_t.
 *   3. Its handle still works once the host thread has gone: a wait on it
 *      is satisfied, again and again, and the exit code reads back.
 *
 * From spriteice/xboxrecomp 703b5e8, tests/thread_end (MIT); case 3 is
 * AntBox's.
 */
#define _GNU_SOURCE
#include "win32_compat.h"

#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#if defined(__SANITIZE_THREAD__)
#define UNDER_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define UNDER_TSAN 1
#endif
#endif

#define THREADS      64
#define STACK_BYTES  (4u << 20)
#define BLOCK_BYTES  64          /* what each of them allocates */

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-58s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* How many distinct stacks (addresses 1 MiB apart or more; a reused stack
 * counts once) among these are still mapped, or -1 if the maps can't be
 * read. Counted per stack, not per mapping: the kernel merges neighbouring
 * anonymous mappings, so 64 leaked stacks can be a single mapping. */
static int mappings_holding(const uintptr_t *at, int n)
{
    char *line = NULL;
    size_t size = 0;
    int i, j, held = 0;
    int mapped[THREADS] = { 0 };
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f)
        return -1;
    while (getline(&line, &size, f) > 0) {
        uintptr_t lo, hi;
        if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR, &lo, &hi) != 2) continue;
        for (i = 0; i < n; i++)
            if (at[i] >= lo && at[i] < hi) mapped[i] = 1;
    }
    free(line);
    fclose(f);
    for (i = 0; i < n; i++) {
        int seen = 0;
        if (!mapped[i]) continue;
        for (j = 0; j < i && !seen; j++)
            seen = mapped[j] && (at[i] >> 20) == (at[j] >> 20);
        if (!seen) held++;
    }
    return held;
}

/* Waits until the host thread with this id has gone, and says whether it
 * did within 5 s. A thread's handle is signalled as it ends, a moment before
 * its host thread has, and glibc gives its stack to a new thread only then. */
static int until_gone(pid_t tid)
{
    char path[64];
    struct timespec t0, now;
    snprintf(path, sizeof path, "/proc/self/task/%d", (int)tid);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    while (access(path, F_OK) == 0) {
        sched_yield();
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - t0.tv_sec > 5)
            return 0;
    }
    return 1;
}

/* ---- 1. the stacks of threads that ended ---------------------------------- */

static volatile pid_t g_tid;
static uintptr_t g_stack[THREADS];   /* an address on each thread's stack */

/* Notes where its stack is, through arg, and allocates. */
static DWORD WINAPI returns(LPVOID arg)
{
    char on_stack;
    void *volatile block = malloc(BLOCK_BYTES);
    free(block);
    *(uintptr_t *)arg = (uintptr_t)&on_stack;
    g_tid = gettid();
    return 7;
}

static void stacks_given_back(void)
{
    char detail[128];
    int i, kept, ended = 1, kept_code = 1;

#if defined(UNDER_TSAN)
    printf("  (the stacks' case is left out under the thread sanitizer)\n");
    return;
#endif
    for (i = 0; i < THREADS && ended; i++) {
        DWORD code = 0;
        HANDLE h = CreateThread(NULL, STACK_BYTES, returns, &g_stack[i], 0, NULL);
        if (!h) {
            check(0, "CreateThread with a 4 MiB stack", NULL);
            return;
        }
        ended = WaitForSingleObject(h, 5000) == WAIT_OBJECT_0;
        if (ended && (!GetExitCodeThread(h, &code) || code != 7))
            kept_code = 0;
        CloseHandle(h);
        if (ended)
            ended = until_gone(g_tid);
    }
    check(ended, "64 threads end, and their host threads go", NULL);
    check(kept_code, "each one's exit code is kept until its handle closes", NULL);
    if (!ended)
        return;
    kept = mappings_holding(g_stack, THREADS);
    snprintf(detail, sizeof detail,
             "%d of the 64 stacks they ran on are still mapped", kept);
    check(kept >= 0 && kept < THREADS / 4,
          "threads that ended gave their stacks back", detail);
    if (kept >= 0 && kept < THREADS / 4)
        printf("  (%d of the stacks they ran on still mapped)\n", kept);
}

/* ---- 2. a thread that ended, reached through its handle ------------------- */

static pthread_t g_ended, g_newer;
static volatile pid_t g_ended_tid;
static volatile int g_newer_started;
static int g_pipe[2];

static DWORD WINAPI notes_itself(LPVOID arg)
{
    (void)arg;
    g_ended = pthread_self();
    g_ended_tid = gettid();
    return 3;
}

/* Blocks in read, where a cancel would end it, until the main thread writes. */
static DWORD WINAPI blocks(LPVOID arg)
{
    char c;
    (void)arg;
    g_newer = pthread_self();
    __atomic_store_n(&g_newer_started, 1, __ATOMIC_RELEASE);
    if (read(g_pipe[0], &c, 1) != 1) return 0;
    return 5;
}

static void ended_not_reached(void)
{
    HANDLE ended, newer;
    DWORD code = 0;
    int reused, ran_on;

    if (pipe(g_pipe) != 0) {
        check(0, "pipe", NULL);
        return;
    }
    ended = CreateThread(NULL, 0, notes_itself, NULL, 0, NULL);
    if (!ended || WaitForSingleObject(ended, 5000) != WAIT_OBJECT_0 ||
        !until_gone(g_ended_tid)) {
        check(0, "a first thread ends, and its host thread goes", NULL);
        return;
    }

    newer = CreateThread(NULL, 0, blocks, NULL, 0, NULL);
    if (!newer) {
        check(0, "CreateThread", NULL);
        return;
    }
    while (!__atomic_load_n(&g_newer_started, __ATOMIC_ACQUIRE)) sched_yield();
    reused = pthread_equal(g_ended, g_newer);

    TerminateThread(ended, 9);

    if (write(g_pipe[1], "x", 1) != 1) {
        check(0, "write", NULL);
        return;
    }
    ran_on = WaitForSingleObject(newer, 5000) == WAIT_OBJECT_0 &&
             GetExitCodeThread(newer, &code) && code == 5;
    check(ran_on, "terminating an ended thread leaves a newer one running",
          reused ? "the newer thread was given the ended one's stack"
                 : "the newer thread was not given the ended one's stack");
    if (ran_on)
        printf("  (the newer thread %s the ended one's stack)\n",
               reused ? "was given" : "was not given");
    CloseHandle(newer);
    CloseHandle(ended);
}

/* ---- 3. the handle of a thread that has gone ------------------------------ */

static void handle_outlives_thread(void)
{
    DWORD code = 0;
    HANDLE h = CreateThread(NULL, 0, notes_itself, NULL, 0, NULL);
    int ok;

    if (!h || WaitForSingleObject(h, 5000) != WAIT_OBJECT_0 ||
        !until_gone(g_ended_tid)) {
        check(0, "a thread ends, and its host thread goes", NULL);
        return;
    }
    ok = WaitForSingleObject(h, 0) == WAIT_OBJECT_0
         && WaitForSingleObject(h, 100) == WAIT_OBJECT_0;
    check(ok, "a wait on the handle of a gone thread is satisfied", NULL);
    check(GetExitCodeThread(h, &code) && code == 3,
          "and its exit code reads back", NULL);
    {
        HANDLE hs[1] = { h };
        check(WaitForMultipleObjects(1, hs, TRUE, 100) == WAIT_OBJECT_0,
              "a wait-all on it is satisfied too", NULL);
    }
    CloseHandle(h);
}

int main(void)
{
    printf("thread_end_posix: what an ended thread leaves behind\n");
    stacks_given_back();
    ended_not_reached();
    handle_outlives_thread();
    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}

/*
 * Guest priorities on the host scheduler: RECOMP_DEBUG=thread_prio
 * (kernel_thread.c host_class_for_priority, win32_compat.c
 * w32_thread_host_class).
 *
 * Maximum Chase's priority -2 thread spins `while (!flag) count++` on the
 * guest core; on the console it runs only while the title's other threads
 * block, here it took an equal share of the one core from them. The cases:
 *  1. thread_prio off (the default): KeSetBasePriorityThread(-2) leaves the
 *     host thread SCHED_OTHER (a forked child, so the switch is read fresh).
 *  2. Both on the guest core at priority 0 (thread_prio=1): the host shares
 *     it, the worker gets about half. This shows the pair does share one
 *     core, so case 3 means something.
 *  3. The same pair with the spinner at -2, set by its creator while it was
 *     suspended (the class waits for the thread to start): it is SCHED_IDLE,
 *     and the worker gets nearly all of the core (>= 90%).
 *  4. A thread that lowers itself to -2 and is raised back to 0: either the
 *     host lets it go back (RLIMIT_NICE >= 20, or CAP_SYS_NICE) and it is
 *     SCHED_OTHER, or it stays SCHED_IDLE and the refusal is counted; the
 *     class w32_thread_host_class reports matches the host's either way.
 *  5. -1 under thread_prio=1 stays SCHED_OTHER at nice 0.
 */
#include "kernel.h"
#include "recomp_env.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int s_fail;
#define CHECK(c, ...) do { if (!(c)) { s_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define RUN_MS 600

static volatile int s_go, s_stop;

typedef struct {
    int lower_self;         /* KeSetBasePriorityThread(self, -2) first */
    int policy_at_start;    /* sched_getscheduler at entry */
    double cpu_ms;          /* its own CPU time over the run */
    int on_core;            /* it ran pinned to one core */
} Spin;

static double thread_cpu_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static DWORD WINAPI spin(LPVOID arg)
{
    Spin *s = (Spin *)arg;
    volatile unsigned long count = 0;
    cpu_set_t set;
    double t0;

    xbox_GuestThreadPin("test-spin");
    s->on_core = pthread_getaffinity_np(pthread_self(), sizeof set, &set) == 0
                 && CPU_COUNT(&set) == 1;
    s->policy_at_start = sched_getscheduler(0);
    if (s->lower_self)
        xbox_KeSetBasePriorityThread(GetCurrentThread(), -2);
    while (!s_go)
        sched_yield();
    t0 = thread_cpu_ms();
    while (!s_stop)
        count++;
    s->cpu_ms = thread_cpu_ms() - t0;
    return 0;
}

/* Runs a worker and a spinner on the guest core for RUN_MS; the spinner's
 * priority is set by this thread while it is suspended. Returns the
 * worker's share of their CPU time (-1: they were not on one core). */
static double pair_share(LONG spinner_priority, int *spinner_policy)
{
    Spin w, s;
    HANDLE hw, hs;

    memset(&w, 0, sizeof w);
    memset(&s, 0, sizeof s);
    s_go = s_stop = 0;
    hs = CreateThread(NULL, 0, spin, &s, CREATE_SUSPENDED, NULL);
    CHECK(hs != NULL, "spinner thread");
    xbox_KeSetBasePriorityThread(hs, spinner_priority);
    ResumeThread(hs);
    hw = CreateThread(NULL, 0, spin, &w, 0, NULL);
    CHECK(hw != NULL, "worker thread");
    Sleep(50);
    s_go = 1;
    Sleep(RUN_MS);
    s_stop = 1;
    WaitForSingleObject(hw, 5000);
    WaitForSingleObject(hs, 5000);
    CloseHandle(hw);
    CloseHandle(hs);
    *spinner_policy = s.policy_at_start;
    fprintf(stderr, "  spinner at %ld: worker %.0f ms, spinner %.0f ms of CPU"
            " (spinner policy %d)\n", (long)spinner_priority, w.cpu_ms,
            s.cpu_ms, s.policy_at_start);
    if (!w.on_core || !s.on_core || w.cpu_ms + s.cpu_ms <= 0)
        return -1;
    return w.cpu_ms / (w.cpu_ms + s.cpu_ms);
}

static volatile int s_self_policy[3];
static volatile int s_self_cls;

static DWORD WINAPI lower_then_raise(LPVOID arg)
{
    (void)arg;
    xbox_KeSetBasePriorityThread(GetCurrentThread(), -2);
    s_self_policy[0] = sched_getscheduler(0);
    xbox_KeSetBasePriorityThread(GetCurrentThread(), 0);
    s_self_policy[1] = sched_getscheduler(0);
    s_self_cls = w32_thread_host_class(GetCurrentThread(), 0);
    xbox_KeSetBasePriorityThread(GetCurrentThread(), -1);
    s_self_policy[2] = sched_getscheduler(0);
    return 0;
}

static volatile int s_below_policy, s_below_nice;

static DWORD WINAPI below_normal(LPVOID arg)
{
    (void)arg;
    xbox_KeSetBasePriorityThread(GetCurrentThread(), -1);
    s_below_policy = sched_getscheduler(0);
    errno = 0;
    s_below_nice = getpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid));
    return 0;
}

int main(void)
{
    int policy = -1;
    double share;
    long set = 0, stuck = 0;
    HANDLE th;

    /* 1. Off: a fresh process, with no RECOMP_DEBUG. */
    {
        pid_t pid;
        int status = 0;

        unsetenv("RECOMP_DEBUG");
        fflush(stderr);
        pid = fork();
        if (pid == 0) {
            xbox_KeSetBasePriorityThread(GetCurrentThread(), -2);
            _exit(sched_getscheduler(0) == SCHED_OTHER ? 0 : 1);
        }
        CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status)
              && WEXITSTATUS(status) == 0,
              "thread_prio off: -2 left the thread SCHED_OTHER (status %#x)", status);
    }

    setenv("RECOMP_DEBUG", "thread_prio=1", 1);
    recomp_env_reload();

    /* 2. Both at 0: one core, shared. */
    share = pair_share(0, &policy);
    if (share < 0) {
        fprintf(stderr, "SKIP: the guest threads are not pinned to one core here\n");
        return s_fail ? 1 : 0;
    }
    CHECK(policy == SCHED_OTHER, "priority 0 spinner policy %d", policy);
    CHECK(share > 0.25 && share < 0.75,
          "two priority-0 threads on one core share it: worker %.2f", share);

    /* 3. Spinner at -2, set while it was suspended. */
    share = pair_share(-2, &policy);
    CHECK(policy == SCHED_IDLE, "the -2 spinner started SCHED_IDLE (policy %d)", policy);
    CHECK(share >= 0.90, "the worker gets the core from a -2 spinner: %.3f", share);
    fprintf(stderr, "  worker share with the spinner at -2: %.3f\n", share);

    /* 4. Lowered, then raised. */
    th = CreateThread(NULL, 0, lower_then_raise, NULL, 0, NULL);
    CHECK(th != NULL, "lower_then_raise thread");
    WaitForSingleObject(th, 5000);
    CloseHandle(th);
    w32_thread_host_class_counts(&set, &stuck);
    CHECK(s_self_policy[0] == SCHED_IDLE, "-2 on itself: SCHED_IDLE (%d)", s_self_policy[0]);
    if (s_self_policy[1] == SCHED_OTHER) {
        CHECK(s_self_cls == 0, "raised back: class 0 reported (%d)", s_self_cls);
        CHECK(s_self_policy[2] == SCHED_OTHER, "-1 under thread_prio=1: SCHED_OTHER");
        fprintf(stderr, "  raise allowed here (RLIMIT_NICE or CAP_SYS_NICE)\n");
    } else {
        CHECK(s_self_policy[1] == SCHED_IDLE, "refused raise stays SCHED_IDLE (%d)",
              s_self_policy[1]);
        CHECK(s_self_cls == 2, "refused raise: class 2 reported (%d)", s_self_cls);
        CHECK(stuck >= 1, "refused raise counted (%ld)", stuck);
        fprintf(stderr, "  raise refused here, as expected without CAP_SYS_NICE\n");
    }
    CHECK(set >= 2, "classes applied counted (%ld)", set);

    /* 5. -1 is left alone at thread_prio=1. */
    th = CreateThread(NULL, 0, below_normal, NULL, 0, NULL);
    WaitForSingleObject(th, 5000);
    CloseHandle(th);
    CHECK(s_below_policy == SCHED_OTHER && s_below_nice == 0,
          "-1 at thread_prio=1: SCHED_OTHER nice 0 (policy %d, nice %d)",
          s_below_policy, s_below_nice);

    if (s_fail) {
        fprintf(stderr, "thread_prio_posix: %d check(s) failed\n", s_fail);
        return 1;
    }
    fprintf(stderr, "thread_prio_posix: all checks passed\n");
    return 0;
}

/*
 * A guest thread's host stack on a POSIX host -- written to fail.
 *
 * Win32 CreateThread takes the size as the initial commit; the reservation
 * comes from the executable, so a thread can always grow past it. The POSIX
 * shim handed the guest's request (the Xbox default is 64 KiB) straight to
 * pthread, and lifted code, which calls natively and goes deep, overflowed it
 * (BeyondTomrrow/xboxrecomp 62057cf1, MIT: at the first vblank interrupt).
 *
 *   1. A thread asked for 64 KiB can use 2 MiB of stack.
 *   2. It reserves at least 16 MiB (pthread_getattr_np).
 *   3. It has an alternate signal stack, so a SIGSEGV handler installed with
 *      SA_ONSTACK (as the games' fault handlers are) still runs when the
 *      thread's own stack has overflowed, and can report it. Shown by
 *      overflowing one on purpose and catching it.
 *
 * Linux only.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "win32_compat.h"

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static int failures;
static void check(int ok, const char *what)
{
    printf("  %-60s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

/* Touches `kib` KiB of stack, a page at a time, without the compiler
 * folding it away. */
static __attribute__((noinline)) unsigned deep(unsigned kib)
{
    volatile unsigned char buf[1024];
    buf[0] = (unsigned char)kib;
    buf[1023] = 1;
    if (kib == 0)
        return buf[1023];
    return deep(kib - 1) + buf[0];
}

static size_t s_reserve;
static int s_alt_on;
static unsigned s_deep;

static DWORD WINAPI probe(LPVOID p)
{
    pthread_attr_t a;
    stack_t ss;
    (void)p;
    if (pthread_getattr_np(pthread_self(), &a) == 0) {
        pthread_attr_getstacksize(&a, &s_reserve);
        pthread_attr_destroy(&a);
    }
    if (sigaltstack(NULL, &ss) == 0)
        s_alt_on = !(ss.ss_flags & SS_DISABLE) && ss.ss_size >= 64 * 1024;
    return 0;
}

static DWORD WINAPI use_2mib(LPVOID p)
{
    (void)p;
    s_deep = deep(2048);
    return 0;
}

/* The overflow: recursion until the guard page, caught on the alternate
 * stack and jumped out of. */
static __thread sigjmp_buf t_jb;
static __thread volatile int t_armed;
static volatile int s_caught;

static void on_segv(int sig, siginfo_t *si, void *uc)
{
    (void)si; (void)uc;
    if (t_armed) {
        t_armed = 0;
        s_caught = 1;
        siglongjmp(t_jb, 1);
    }
    signal(sig, SIG_DFL);
}

static __attribute__((noinline)) unsigned runaway(unsigned n)
{
    volatile unsigned char buf[4096];
    buf[0] = (unsigned char)n;
    return runaway(n + 1) + buf[0];
}

static DWORD WINAPI overflow(LPVOID p)
{
    (void)p;
    if (sigsetjmp(t_jb, 1) == 0) {
        t_armed = 1;
        runaway(0);
    }
    return 0;
}

int main(void)
{
    HANDLE h;
    struct sigaction sa;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("thread_stack_posix:\n");

    h = CreateThread(NULL, 65536, probe, NULL, 0, NULL);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    printf("    reserve %zu KiB\n", s_reserve / 1024);
    check(s_reserve >= ((size_t)16 << 20), "64 KiB request reserves >= 16 MiB");
    check(s_alt_on, "thread has an alternate signal stack");

    s_deep = 0;
    h = CreateThread(NULL, 65536, use_2mib, NULL, 0, NULL);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    check(s_deep != 0, "64 KiB request: 2 MiB of recursion runs");

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    h = CreateThread(NULL, 65536, overflow, NULL, 0, NULL);
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    check(s_caught, "stack overflow reaches an SA_ONSTACK handler");

    printf("thread_stack_posix: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}

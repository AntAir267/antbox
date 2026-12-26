/*
 * The main thread's own handle, duplicated (the POSIX shim,
 * win32_compat.c self_thread_object).
 *
 * Before: the shim had no object for a thread it did not create, so
 * DuplicateHandle(GetCurrentThread()) on the main thread handed back the
 * pseudo handle itself, which names whoever uses it. Another thread queuing
 * an APC "to the main thread" through it queued it to itself (sweep L257,
 * Xrecomp 0e95bd99).
 */
#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static HANDLE s_main;
static volatile DWORD s_apc_tid;
static volatile int s_apc_runs;
static DWORD s_queued;

static VOID CALLBACK apc(ULONG_PTR d)
{
    (void)d;
    s_apc_tid = GetCurrentThreadId();
    s_apc_runs++;
}

static DWORD WINAPI worker(LPVOID p)
{
    (void)p;
    s_queued = QueueUserAPC(apc, s_main, 7);
    SleepEx(0, TRUE);            /* an APC queued to this thread would run here */
    return 0;
}

int main(void)
{
    DWORD main_tid = GetCurrentThreadId();
    HANDLE t;
    int failures = 0, ok;

    setvbuf(stdout, NULL, _IONBF, 0);
    ok = DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                         &s_main, 0, FALSE, DUPLICATE_SAME_ACCESS);
    printf("  %-62s %s\n", "DuplicateHandle(GetCurrentThread()) is a real handle",
           ok && s_main && s_main != (HANDLE)(LONG_PTR)-2 ? "PASS" : "FAIL");
    failures += !(ok && s_main && s_main != (HANDLE)(LONG_PTR)-2);

    t = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    WaitForSingleObject(t, 5000);
    CloseHandle(t);
    SleepEx(10, TRUE);
    ok = s_queued && s_apc_runs == 1 && s_apc_tid == main_tid;
    printf("  %-62s %s (queued %lu, runs %d, on tid %lu, main %lu)\n",
           "an APC another thread queues through it runs on the main thread",
           ok ? "PASS" : "FAIL", (unsigned long)s_queued, s_apc_runs,
           (unsigned long)s_apc_tid, (unsigned long)main_tid);
    failures += !ok;
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

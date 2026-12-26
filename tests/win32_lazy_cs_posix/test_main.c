/*
 * A zeroed CRITICAL_SECTION first entered by 16 threads at once (the POSIX
 * shim, win32_compat.c cs_lazy).
 *
 * Before: each racing thread could make its own mutex and the last store
 * won, so two threads ran inside the section together and a plain counter
 * lost increments (sweep L240, Xrecomp cb1887b8). Many rounds, each on a
 * fresh zeroed section, all threads released together.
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

#define THREADS 16
#define ROUNDS  300
#define EACH    2000

static CRITICAL_SECTION *s_cs;
static volatile long s_counter;
static volatile LONG s_go, s_ready;

static DWORD WINAPI worker(LPVOID p)
{
    int i;
    (void)p;
    InterlockedIncrement(&s_ready);
    while (!s_go) { }
    for (i = 0; i < EACH; i++) {
        EnterCriticalSection(s_cs);
        long v = s_counter;
        if ((i & 63) == 0) Sleep(0);
        s_counter = v + 1;
        LeaveCriticalSection(s_cs);
    }
    return 0;
}

int main(void)
{
    int r, t, bad = 0;
    long worst = THREADS * EACH;

    setvbuf(stdout, NULL, _IONBF, 0);
    for (r = 0; r < ROUNDS; r++) {
        HANDLE h[THREADS];
        s_cs = calloc(1, sizeof *s_cs);         /* never initialised */
        s_counter = 0; s_go = 0; s_ready = 0;
        for (t = 0; t < THREADS; t++)
            h[t] = CreateThread(NULL, 0, worker, NULL, 0, NULL);
        while (s_ready < THREADS) Sleep(0);
        s_go = 1;
        for (t = 0; t < THREADS; t++) {
            WaitForSingleObject(h[t], INFINITE);
            CloseHandle(h[t]);
        }
        if (s_counter != THREADS * EACH) {
            bad++;
            if (s_counter < worst) worst = s_counter;
        }
        /* not deleted: a lost mutex of the old race would be leaked anyway */
    }
    printf("  %-62s %s (%d of %d rounds short, worst %ld of %d)\n",
           "16 threads first-enter a zeroed CRITICAL_SECTION: no lost update",
           bad ? "FAIL" : "PASS", bad, ROUNDS, worst, THREADS * EACH);
    printf("\n%d failure(s)\n", bad ? 1 : 0);
    return bad ? 1 : 0;
}

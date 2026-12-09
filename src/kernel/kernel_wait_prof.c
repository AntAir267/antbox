/*
 * kernel_wait_prof.c - RECOMP_TRACE=wait_prof; see kernel_wait_prof.h.
 *
 * The idea and the "via" return addresses come from the RECOMP_WAIT_PROF
 * profiler of LegendaryXP's MechAssault2-recomp (MIT, (c) 2026 thebe;
 * patches/xboxrecomp-ma2-runtime.patch, kernel_bridge.c hunk); this is
 * written for AntBox: blocking ordinals only, the whole run, reported at
 * exit through recomp_env.
 *
 * Off, the dispatch pays one load and a branch (xbox_WaitProfOn).
 */
#include "kernel.h"
#include "kernel_wait_prof.h"
#include "recomp_env.h"
#include "wait_prof.h"
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int xbox_wait_prof_state_ = -1;

extern ptrdiff_t g_xbox_mem_offset;

#define VIA_SCAN_WORDS 64            /* how far up the stack "via" looks */

static WaitProfTable *s_table;
static CRITICAL_SECTION s_lock;
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static volatile LONG s_threads;
static XBOX_THREAD_LOCAL int t_thread = -1;
static int s_reported;

static void report_at_exit(void)
{
    xbox_WaitProfReport();
}

static BOOL CALLBACK wait_prof_init_once(PINIT_ONCE o, PVOID p, PVOID *c)
{
    const char *v = recomp_env(RENV_WAIT_PROF);
    int on = v && *v && strcmp(v, "0") != 0;

    (void)o; (void)p; (void)c;
    if (on) {
        s_table = (WaitProfTable *)calloc(1, sizeof *s_table);
        on = s_table != NULL;
    }
    if (on) {
        InitializeCriticalSection(&s_lock);
        atexit(report_at_exit);
        fprintf(stderr, "[WAITPROF] on: blocking kernel calls by thread and guest call site,"
                        " written at exit%s%s\n", strcmp(v, "1") ? " to " : "",
                strcmp(v, "1") ? v : "");
    }
    xbox_wait_prof_state_ = on;
    return TRUE;
}

int xbox_WaitProfInit(void)
{
    InitOnceExecuteOnce(&s_once, wait_prof_init_once, NULL, NULL);
    return xbox_wait_prof_state_;
}

void xbox_WaitProfCall(uint32_t ordinal, uint32_t caller, uint32_t stack_after_args,
                       uint64_t ns, uint32_t status)
{
    uint32_t words[VIA_SCAN_WORDS], via[WAIT_PROF_VIA] = {0, 0};
    size_t n = 0;

    if (xbox_wait_prof_state_ <= 0)
        return;
    if (t_thread < 0)
        t_thread = (int)InterlockedIncrement(&s_threads) - 1;
    /* The caller's frame and those above it: guest RAM, below the image's
     * top of memory [guess: guest stacks live in the low RAM window]. */
    if (stack_after_args >= 0x10000u &&
        (uint64_t)stack_after_args + sizeof words <= (uint64_t)g_xbox_total_ram) {
        memcpy(words, (const void *)((uintptr_t)stack_after_args + g_xbox_mem_offset), sizeof words);
        n = VIA_SCAN_WORDS;
    }
    if (n)
        wait_prof_via(words, n, caller, g_xbox_code_lo, g_xbox_code_hi, via);
    EnterCriticalSection(&s_lock);
    wait_prof_add(s_table, (uint32_t)t_thread, ordinal, caller, via, ns, status);
    LeaveCriticalSection(&s_lock);
}

void xbox_WaitProfReport(void)
{
    const char *v = recomp_env(RENV_WAIT_PROF);
    const char *top = recomp_env(RENV_WAIT_PROF_TOP);
    FILE *f = stderr;

    if (xbox_wait_prof_state_ <= 0 || !s_table)
        return;
    EnterCriticalSection(&s_lock);
    if (s_reported) {
        LeaveCriticalSection(&s_lock);
        return;
    }
    s_reported = 1;
    if (v && strcmp(v, "1") != 0) {
        f = fopen(v, "w");
        if (!f) {
            fprintf(stderr, "[WAITPROF] cannot write %s; the table follows here\n", v);
            f = stderr;
        }
    }
    {
        /* A copy: the report sorts what it is given, and threads still
         * running past exit go on adding to the hashed table. */
        WaitProfTable *copy = (WaitProfTable *)malloc(sizeof *copy);
        if (copy) {
            memcpy(copy, s_table, sizeof *copy);
            LeaveCriticalSection(&s_lock);
            wait_prof_report(copy, f, top && *top ? (size_t)strtoul(top, NULL, 0) : 40);
            free(copy);
        } else {
            LeaveCriticalSection(&s_lock);
        }
    }
    if (f != stderr)
        fclose(f);
}

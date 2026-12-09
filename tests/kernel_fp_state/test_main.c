/* The guest's x87 control word and MXCSR as the Xbox kernel hands them out.
 *
 * 1. A thread starts with CW 0x027F (53-bit precision, round to nearest,
 *    every exception masked) and MXCSR 0x1F80, whatever its creator has set:
 *    the retail kernel writes those two into each new thread's FXSAVE area.
 *    0x037F, the FNINIT value, is not what a title sees; the
 *    CRT compares the control word against 0x027F to pick its fast paths.
 * 2. KeSaveFloatingPointState keeps the caller's CW and MXCSR in the buffer
 *    and gives it a clean unit (FNINIT, then CW 0x027F, MXCSR 0x1F80);
 *    KeRestoreFloatingPointState puts them back. D3D brackets its own
 *    transform code with the pair, so a title running at PC=24 does not
 *    narrow D3D's arithmetic, and whatever is loaded in between does not leak
 *    back into the title. They were no-ops. */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

extern RECOMP_TLS uint16_t g_fp_control_word;
extern RECOMP_TLS uint32_t g_mxcsr;
void *recomp_lookup(ULONG address) { (void)address; abort(); }
void *recomp_lookup_manual(ULONG address) { (void)address; abort(); }

static uint16_t seen_cw;
static uint32_t seen_mxcsr;
#ifdef _WIN32
static DWORD WINAPI fresh_thread(LPVOID unused)
#else
static void *fresh_thread(void *unused)
#endif
{
    (void)unused;
    seen_cw = g_fp_control_word;
    seen_mxcsr = g_mxcsr;
    return 0;
}

static int failed;
static void check(const char *what, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s (cw=%04X mxcsr=%08X)\n", what,
                g_fp_control_word, (unsigned)g_mxcsr);
        failed = 1;
    }
}

int main(void)
{
    uint8_t outer[32], inner[32];

    check("the first thread starts at CW 0x027F", g_fp_control_word == 0x027F);
    check("the first thread starts at MXCSR 0x1F80", g_mxcsr == 0x1F80);

    /* A title at single precision, chopping, with FTZ on. */
    g_fp_control_word = 0x0C7F;
    g_mxcsr = 0x9F80;
#ifdef _WIN32
    {
        HANDLE t = CreateThread(NULL, 0, fresh_thread, NULL, 0, NULL);
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }
#else
    {
        pthread_t t;
        pthread_create(&t, NULL, fresh_thread, NULL);
        pthread_join(t, NULL);
    }
#endif
    check("a new thread does not inherit its creator's CW", seen_cw == 0x027F);
    check("a new thread does not inherit its creator's MXCSR", seen_mxcsr == 0x1F80);

    memset(outer, 0xCC, sizeof outer);
    memset(inner, 0xCC, sizeof inner);
    check("save succeeds", xbox_KeSaveFloatingPointState(outer) == STATUS_SUCCESS);
    check("save hands out CW 0x027F", g_fp_control_word == 0x027F);
    check("save hands out MXCSR 0x1F80", g_mxcsr == 0x1F80);

    g_fp_control_word = 0x037F;             /* the bracketed code's own choice */
    check("nested save succeeds", xbox_KeSaveFloatingPointState(inner) == STATUS_SUCCESS);
    g_fp_control_word = 0x0F7F;
    g_mxcsr = 0x7F80;
    check("nested restore succeeds", xbox_KeRestoreFloatingPointState(inner) == STATUS_SUCCESS);
    check("nested restore gives back the inner CW", g_fp_control_word == 0x037F);
    check("nested restore gives back the clean MXCSR", g_mxcsr == 0x1F80);

    check("restore succeeds", xbox_KeRestoreFloatingPointState(outer) == STATUS_SUCCESS);
    check("restore gives back the title's CW", g_fp_control_word == 0x0C7F);
    check("restore gives back the title's MXCSR", g_mxcsr == 0x9F80);

    if (failed) return 1;
    puts("PASS: threads start at CW 0x027F/MXCSR 0x1F80; KeSave/RestoreFloatingPointState pair");
    return 0;
}

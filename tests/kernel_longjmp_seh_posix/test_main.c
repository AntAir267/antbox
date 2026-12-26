/*
 * A guest longjmp out of __try frames (xbox_memory_layout.c
 * recomp_guest_longjmp, recomp_longjmp_unwind).
 *
 * Before: the native jump restored the registers and left -- fs:[0] stayed
 * on the frames the jump abandoned and no __finally between ran (sweep L208,
 * Xrecomp 176bb805). Now, as the CRT's longjmp: a global unwind to the
 * buffer's registration, then the setjmp caller's own try levels.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"
#include "xbox_seh.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
extern RECOMP_TLS uint32_t g_esp, g_eax, g_ebp, g_seh_ebp, g_fs_base;
extern ptrdiff_t g_xbox_mem_offset;
jmp_buf *recomp_setjmp_slot(uint32_t buf_va);
int recomp_guest_longjmp(uint32_t buf_va, uint32_t value);

#define G32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))

#define HANDLER_VA  0x00011000u   /* an inner frame's handler          */
#define FINALLY_VA  0x00011100u   /* the setjmp caller's __finally     */
#define UNWINDFN_VA 0x00011200u   /* a _setjmp3 buffer's unwind function */

static int failures;
static int s_handler_calls, s_handler_unwinding, s_finally_calls, s_unwindfn_calls;
static uint32_t s_finally_ebp, s_unwindfn_arg;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static void handler(void)          /* (record, frame, context, dctx), cdecl */
{
    uint32_t rec = G32(g_esp + 4);
    s_handler_calls++;
    s_handler_unwinding += (G32(rec + 4) & 2u) != 0;   /* EXCEPTION_UNWINDING */
    g_eax = 1;                                          /* ContinueSearch */
}
static void finally_block(void) { s_finally_calls++; s_finally_ebp = g_ebp; }
static void unwind_fn(void) { s_unwindfn_calls++; s_unwindfn_arg = G32(g_esp + 4); }

recomp_func_t recomp_lookup(uint32_t va);
recomp_func_t recomp_lookup(uint32_t va)
{
    if (va == HANDLER_VA) return handler;
    if (va == FINALLY_VA) return finally_block;
    if (va == UNWINDFN_VA) return unwind_fn;
    return NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t va);
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

static unsigned char *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    unsigned char *b;
    long sz;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((size_t)sz);
    if (b && fread(b, 1, (size_t)sz, f) != (size_t)sz) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)sz;
    return b;
}

/* Guest stack layout, top down: the setjmp caller's EH3 registration R1
 * (with its scope table), the jmp_buf, then an inner function's frame R2. */
#define STK     (XBOX_STACK_TOP - 0x2000)
#define R1      (STK + 0x100)
#define SCOPE   (STK + 0x140)
#define BUF     (STK + 0x180)
#define R2      (STK + 0x40)

static void arm_buf(uint32_t registration, uint32_t trylevel, uint32_t cookie)
{
    memset((void *)((uintptr_t)BUF + g_xbox_mem_offset), 0, 0x40);
    G32(BUF + 0x00) = R1 + 0x10;          /* ebp */
    G32(BUF + 0x10) = STK + 0x1F0;        /* esp */
    G32(BUF + 0x14) = 0x00012345u;        /* eip */
    G32(BUF + 0x18) = registration;
    G32(BUF + 0x1C) = trylevel;
    G32(BUF + 0x20) = cookie;
    G32(BUF + 0x24) = UNWINDFN_VA;
}

static void run(const char *what, uint32_t buf_reg, uint32_t trylevel, uint32_t cookie,
                int inner)
{
    volatile int landed = 0;
    jmp_buf *jb;

    s_handler_calls = s_handler_unwinding = s_finally_calls = s_unwindfn_calls = 0;
    /* R1: EH3 frame {next, handler, scope table, try level}; level 0 is
     * a __try/__finally entered after the setjmp. */
    G32(R1 + 0x0) = XBOX_SEH_END_OF_CHAIN;
    G32(R1 + 0x4) = 0;
    G32(R1 + 0x8) = SCOPE;
    G32(R1 + 0xC) = 0;
    G32(SCOPE + 0) = 0xFFFFFFFFu;         /* enclosing level */
    G32(SCOPE + 4) = 0;                   /* no filter: a __finally */
    G32(SCOPE + 8) = FINALLY_VA;
    G32(g_fs_base) = buf_reg == XBOX_SEH_END_OF_CHAIN ? XBOX_SEH_END_OF_CHAIN : R1;
    arm_buf(buf_reg, trylevel, cookie);
    if (inner) {                          /* an inner function's frame */
        G32(R2 + 0) = G32(g_fs_base);
        G32(R2 + 4) = HANDLER_VA;
        G32(g_fs_base) = R2;
    }
    g_esp = STK;
    jb = recomp_setjmp_slot(BUF);
    if (setjmp(*jb) == 0) {
        recomp_guest_longjmp(BUF, 1);
        check(0, what, "longjmp returned");
        return;
    }
    landed = 1;
    (void)landed;
    printf("%s\n", what);
}

int main(int argc, char **argv)
{
    size_t n = 0;
    unsigned char *xbe;
    char d[160];

    setvbuf(stdout, NULL, _IONBF, 0);
    recomp_env_set(RENV_AC97_READY, NULL);
    xbe = load(argc > 1 ? argv[1] : "tools/conformance/test.xbe", &n);
    if (!xbe || n < 0x1000) { fprintf(stderr, "cannot read the test XBE\n"); return 2; }
    if (!xbox_MemoryLayoutInit(xbe, n)) { fprintf(stderr, "memory layout failed\n"); return 2; }

    /* 1. setjmp with no frame of its own; an inner __try frame is live. */
    run("longjmp past an inner frame, buffer registration = end of chain",
        XBOX_SEH_END_OF_CHAIN, 0xFFFFFFFFu, 0, 1);
    snprintf(d, sizeof d, "handler calls %d (unwinding %d), fs:[0] 0x%08X",
             s_handler_calls, s_handler_unwinding, G32(g_fs_base));
    check(s_handler_calls == 1 && s_handler_unwinding == 1,
          "the abandoned frame's handler runs once, as an unwind", d);
    check(G32(g_fs_base) == XBOX_SEH_END_OF_CHAIN, "fs:[0] is the buffer's registration", d);

    /* 2. The setjmp caller's own __try/__finally, entered after setjmp
     * (saved try level -1, current 0), plus an inner frame. */
    run("longjmp out of the setjmp caller's __try (EH3, plain setjmp)",
        R1, 0xFFFFFFFFu, 0, 1);
    snprintf(d, sizeof d, "handler %d finally %d ebp 0x%08X level 0x%08X fs:[0] 0x%08X",
             s_handler_calls, s_finally_calls, s_finally_ebp, G32(R1 + 0xC), G32(g_fs_base));
    check(s_handler_calls == 1, "the inner frame is unwound", d);
    check(s_finally_calls == 1 && s_finally_ebp == R1 + 0x10,
          "the caller's __finally runs once, with its frame's ebp", d);
    check(G32(R1 + 0xC) == 0xFFFFFFFFu && G32(g_fs_base) == R1,
          "try level back to the setjmp's, fs:[0] = the caller's frame", d);

    /* 3. A _setjmp3 buffer: its unwind function does the local half. */
    run("longjmp with a _setjmp3 ('VC20') buffer", R1, 0xFFFFFFFFu, 0x56433230u, 0);
    snprintf(d, sizeof d, "unwind fn %d arg 0x%08X finally %d", s_unwindfn_calls,
             s_unwindfn_arg, s_finally_calls);
    check(s_unwindfn_calls == 1 && s_unwindfn_arg == BUF && s_finally_calls == 0,
          "its unwind function is called with the buffer instead", d);

    /* 4. A buffer whose registration is not on the chain: nothing unwound. */
    run("longjmp with a stale registration", STK + 0x800, 0xFFFFFFFFu, 0, 1);
    snprintf(d, sizeof d, "handler %d finally %d", s_handler_calls, s_finally_calls);
    check(s_handler_calls == 0 && s_finally_calls == 0, "a stale buffer unwinds nothing", d);

    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

/*
 * The replacement check's own gate (a regression gate, D11): a
 * correct replacement of add3 (gate.S) passes, and each deliberately wrong
 * one is caught for the reason it is wrong -- a wrong result, the frame
 * popped wrong, an unexpected byte written, the x87 stack left deeper, a
 * callee-saved register or the direction flag changed, an external effect
 * from a replacement whose class allows none, a decline where the case
 * expects the call taken. Then record and replay: a capture of one call
 * replays to the same verdicts, and a capture that leaves out a page the
 * original writes is reported invalid, not passed or failed.
 */
#define RECOMP_GENERATED_CODE
#define RECOMP_REG_LOCALS
#include "recomp_types.h"
#include "rc.h"
#include "standins.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIN   0x00400000u
#define OUT   0x00200000u
#define STACK 0x003F0000u

static uint8_t *s_win;
static uint32_t rd(uint32_t va) { uint32_t v; memcpy(&v, s_win + va, 4); return v; }
static void wr(uint32_t va, uint32_t v) { memcpy(s_win + va, &v, 4); }
static uint8_t *mem(void) { return (uint8_t *)(uintptr_t)g_xbox_mem_offset; }
static uint32_t grd(uint32_t va) { uint32_t v; memcpy(&v, mem() + va, 4); return v; }
static void gwr(uint32_t va, uint32_t v) { memcpy(mem() + va, &v, 4); }

/* A replacement as a game writes one (recomp_lookup_manual's): it does the
 * function's work on the globals and pops the frame. Each variant breaks
 * one thing. */
static int s_variant;
static int repl(void)
{
    uint32_t a = grd(g_esp + 4), b = grd(g_esp + 8), out = grd(g_esp + 12);
    if (s_variant == 8)
        return 0;                                   /* declines */
    if (s_variant == 9) { gwr(out, 7); return 0; }  /* declines after a store the body overwrites */
    if (s_variant == 11) { g_mxcsr ^= 0x6000u; return 0; }  /* declines after changing the rounding */
    g_eax = a + b + (s_variant == 1);               /* 1: a wrong result */
    gwr(out, a + b);
    g_esp += s_variant == 2 ? 12u : 16u;            /* 2: ret 8, not ret 12 */
    if (s_variant == 3) gwr(out + 4u, 1);           /* 3: a dword it should not write */
    if (s_variant == 10) mem()[out + 5u] = 1;       /* 10: one byte, not a whole dword */
    if (s_variant == 4) { g_fp_top = (g_fp_top - 1) & 7; g_fp_stack[g_fp_top] = 1.0; }  /* 4: x87 push left */
    if (s_variant == 5) g_ebx = 0;                  /* 5: a callee-saved register */
    if (s_variant == 6) g_df = 1;                   /* 6: the direction flag */
    if (s_variant == 7) rc_effect("a kernel call"); /* 7: an external effect */
    return 1;
}

static void inputs(void)
{
    memset(s_win, 0, WIN);
    g_ebx = 0xB0B0u; g_esi = 0x5151u; g_edi = 0xD1D1u; g_ebp = 0xEBEBu;
    g_ecx = 0; g_edx = 0; g_eax = 0; g_df = 0; g_fp_top = 0;
    g_esp = STACK - 16u;
    wr(g_esp, 0x0001DEADu);
    wr(g_esp + 4u, 40);
    wr(g_esp + 8u, 2);
    wr(g_esp + 12u, OUT);
}

static rc_case mk(const char *name)
{
    rc_case c;
    memset(&c, 0, sizeof c);
    c.name = name;
    c.original = SUB_add3;
    c.replacement = repl;
    c.ignore = RC_ECX | RC_EDX;      /* scratch the original leaves; eax is the result */
    c.expect = RC_TAKEN;
    c.effects = RC_EFFECTS_NONE;
    return c;
}

int main(void)
{
    static const struct { const char *name; unsigned want; } k[12] = {
        { "add3: the correct replacement", 0 },
        { "add3: a wrong result in eax", RC_EAX },
        { "add3: the frame popped as ret 8", RC_ESP },
        { "add3: a byte written past the result", RC_MEM },
        { "add3: the x87 stack left one deeper", RC_X87 },
        { "add3: ebx changed", RC_EBX },
        { "add3: the direction flag left set", RC_FLAGS },
        { "add3: an external effect, class none", RC_DIFF_EFFECT },
        { "add3: declined, the case expects it taken", RC_DIFF_EXPECT },
        { "add3: declined after a store", RC_DIFF_DECLINE | RC_DIFF_EXPECT },
        { "add3: one stray byte", RC_MEM },
        { "add3: declined after changing mxcsr", RC_DIFF_DECLINE | RC_DIFF_EXPECT },
    };
    int i, wrong = 0, checks = 0, r;
    rc_case c;
    rc_range ranges[2];
    uint8_t *w;

    s_win = (uint8_t *)calloc(1, WIN);
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)s_win;
    rc_window(s_win, 0, WIN);
    for (i = 0; i < 12; i++) {
        s_variant = i;
        inputs();
        c = mk(k[i].name);
        rc_run(&c);
        checks++;
        if (rc_last_diff() != k[i].want) {
            wrong++;
            printf("GATE WRONG: %s: found 0x%X, want 0x%X\n", k[i].name, rc_last_diff(), k[i].want);
        }
        /* the state after a case is the original's, ignored registers too */
        if (i == 0 && g_ecx != OUT) {
            wrong++;
            printf("GATE WRONG: after a case ecx is 0x%08X, the original's is 0x%08X\n", g_ecx, OUT);
        }
    }
    if (rd(OUT) != 42u) {
        wrong++;
        printf("GATE WRONG: the state after a case is not the original's\n");
    }

    /* Record one call, then replay it. */
    inputs();
    ranges[0] = (rc_range){ g_esp, 16u };
    ranges[1] = (rc_range){ OUT, 4u };
    if (rc_capture_write("add3.rcap", "add3", ranges, 2) ||
        rc_capture_write("add3-short.rcap", "add3", ranges, 1)) {
        printf("GATE WRONG: cannot write a capture\n");
        return 1;
    }
    s_variant = 0;
    c = mk("replay: add3, the correct replacement");
    r = rc_replay("add3.rcap", &c, WIN, &w);
    checks++;
    if (r != 0 || !w || grd(OUT) != 42u) { wrong++; printf("GATE WRONG: replay of a good call: %d\n", r); }
    s_variant = 1;
    c = mk("replay: add3, a wrong result");
    r = rc_replay("add3.rcap", &c, WIN, NULL);
    checks++;
    if (r != 1) { wrong++; printf("GATE WRONG: replay of a wrong replacement: %d\n", r); }
    s_variant = 0;
    c = mk("replay: add3, the capture without the result's page");
    r = rc_replay("add3-short.rcap", &c, WIN, NULL);
    checks++;
    if (r != 2) { wrong++; printf("GATE WRONG: replay past the capture: %d, want invalid\n", r); }
    c = mk("replay: not a capture");
    r = rc_replay("gate-missing.rcap", &c, WIN, NULL);
    checks++;
    if (r != 2) { wrong++; printf("GATE WRONG: a missing capture: %d\n", r); }

    printf("gate: %d checks, %d wrong\n", checks, wrong);
    return wrong ? 1 : 0;
}

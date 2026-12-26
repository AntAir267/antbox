/*
 * The replacement check for the API fast path's D3D handlers
 * (src/kernel/xbox_api_d3d.c, xdk/api_fast.toml), XDK 4361: each handler
 * against the lifted stand-in of the function it replaces
 * (api_d3d_4361.S), from the same inputs, through rc.h.
 *
 * Effects class "external", modelled: a handler queues a record of the
 * methods instead of writing them (nv2a_pb_api.h). The queue is stubbed
 * here; normalise() writes each record's words where its marker went and
 * moves the push pointer past them, which is what the walker makes of a
 * record (nv2a_api_marker), so the result compares with the original's
 * methods word for word. Every other byte of the 4 MB window, and every
 * register but the stdcall scratch ones (the handlers' notes: eax is not
 * reproduced), must match.
 *
 * After the cases, check mode (RECOMP_DEBUG=api_fast_check=1) on the
 * handlers that run the body themselves: their own live comparison must
 * call each body's result what it predicted.
 *
 * Built and run by test_api_d3d.py (standins.h and standin_sigs.h are
 * generated there).
 */
#define RECOMP_GENERATED_CODE
#define RECOMP_REG_LOCALS
#include "recomp_types.h"
#include "rc.h"
#include "nv2a_pb_api.h"
#include "standins.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIN    0x00400000u
#define PDEV   0x00030000u   /* D3D_pDevice */
#define DIRTY  0x00030010u
#define TEXF   0x00030020u
#define RS     0x00031000u
#define DEV    0x00100000u
#define PUSH   0x00200000u
#define THR    0x00280000u
#define OBJ    0x00300000u
#define STACK  0x003F0000u
#define RET_VA 0x0001DEADu

int xbox_api_SetVertexShaderConstant_4361(uint32_t d3d_pdevice);
int xbox_api_LoadVertexShader_4361(uint32_t self);
int xbox_api_SetPixelShader_4361(uint32_t self);
int xbox_api_SetTexture_4361(uint32_t self);

static uint8_t *s_win;
static uint32_t rd(uint32_t va) { uint32_t v; memcpy(&v, s_win + va, 4); return v; }
static void wr(uint32_t va, uint32_t v) { memcpy(s_win + va, &v, 4); }

/* ---- the fast path's queue, stubbed ------------------------------------ */

volatile int g_recomp_api_fast = 0;     /* the hooks in the lifted stand-ins stay inert */
static int s_check, s_full, s_bad_saved;
static uint64_t s_state[3], s_fallback;

unsigned nv2a_api_fast_mask(void) { return NV2A_API_ALL; }
int nv2a_api_check(void) { return s_check; }
void nv2a_api_note_state(int r) { s_state[r + 1]++; }
void nv2a_api_note_fallback(void) { s_fallback++; }

typedef struct { uint32_t mark, n; uint32_t w[1100]; } Rec;
static Rec s_rec[2];
static int s_nrec;

static void rec_reset(void) { s_nrec = 0; }

int nv2a_api_queue_vsconst(uint32_t mark, uint32_t slot, const uint32_t *w, uint32_t n,
                           uint32_t words_saved)
{
    Rec *r;
    uint32_t left = n;
    if (s_full || s_nrec >= 2)
        return 0;
    rc_effect("a push-buffer record");
    r = &s_rec[s_nrec++];
    r->mark = mark;
    r->n = 0;
    r->w[r->n++] = 0x00041EA4u;          /* CONSTANT_LOAD = slot (nv2a_pb_api.c check_vsconst) */
    r->w[r->n++] = slot;
    if (!n)
        r->w[r->n++] = 0x00000B80u;
    while (left) {
        uint32_t run = left < 32u ? left : 32u;
        r->w[r->n++] = (run << 18) | 0x0B80u;
        memcpy(&r->w[r->n], w, run * 4u);
        r->n += run;
        w += run;
        left -= run;
    }
    if (words_saved + 1u != r->n) {
        printf("    vsconst: the record says %u words, its methods are %u\n", words_saved + 1u, r->n);
        s_bad_saved++;
    }
    return 1;
}

int nv2a_api_queue_push(uint32_t mark, unsigned op, const uint32_t *a, uint32_t na,
                        const uint32_t *b, uint32_t nb)
{
    Rec *r;
    (void)op;
    if (s_full || s_nrec >= 2 || na + nb > 1100u)
        return 0;
    rc_effect("a push-buffer record");
    r = &s_rec[s_nrec++];
    r->mark = mark;
    memcpy(r->w, a, na * 4u);
    if (nb)
        memcpy(r->w + na, b, nb * 4u);
    r->n = na + nb;
    return 1;
}

/* What the walker makes of the records: their methods where the markers
 * are, the push pointer past them. First what the handler must have left
 * for that: one marker word at the record's place, the push pointer just
 * past it (else the case fails). */
static int normalise(void)
{
    int i, bad = 0;
    for (i = 0; i < s_nrec; i++) {
        uint32_t k;
        if (rd(s_rec[i].mark) != NV2A_API_MARK) {
            printf("    no marker at 0x%08X\n", s_rec[i].mark);
            bad = 1;
        }
        if (i == s_nrec - 1 && rd(rd(PDEV)) != s_rec[i].mark + 4u) {
            printf("    the push pointer is 0x%08X, not past the marker at 0x%08X\n",
                   rd(rd(PDEV)), s_rec[i].mark);
            bad = 1;
        }
        for (k = 1; k < s_rec[i].n; k++)
            if (rd(s_rec[i].mark + 4u * k) != rc_input32(s_rec[i].mark + 4u * k)) {
                printf("    the replacement wrote 0x%08X after its marker (+%u)\n",
                       rd(s_rec[i].mark + 4u * k), 4u * k);
                bad = 1;
                break;
            }
        for (k = 0; k < s_rec[i].n; k++)
            wr(s_rec[i].mark + 4u * k, s_rec[i].w[k]);
        wr(rd(PDEV), s_rec[i].mark + 4u * s_rec[i].n);
    }
    if (!s_nrec) {
        printf("    taken, but no record queued\n");
        bad = 1;
    }
    return bad;
}

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t va)
{
    if (va == SA_svc) return SUB_svc;
    if (va == SA_lvs) return SUB_lvs;
    if (va == SA_ps) return SUB_ps;
    if (va == SA_tex) return SUB_tex;
    return 0;
}

/* ---- inputs ------------------------------------------------------------- */

static uint32_t pat(uint32_t va) { return (va * 0x9E3779B1u) ^ 0x5A5A0000u; }

static void fill(uint32_t va, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i += 4u)
        wr(va + i, pat(va + i));
}

/* The window as every case starts: the code, a device full of pattern
 * (so a stray or missing store shows), room in the push buffer. */
static void base(void)
{
    memset(s_win, 0, WIN);
    memcpy(s_win + STANDIN_BASE, k_standin_code, sizeof k_standin_code);
    fill(DEV, 0x2400u);
    fill(PUSH, 0x4000u);
    fill(RS, 0x200u);
    fill(OBJ, 0x8000u);
    wr(PDEV, DEV);
    wr(DIRTY, 0x00000012u);
    wr(TEXF, 0x11223344u);
    wr(DEV + 0u, PUSH + 0x100u);
    wr(DEV + 4u, THR);
    wr(DEV + 8u, 0u);
    g_eax = 0xAAAA0001u; g_ecx = 0xCCCC0002u; g_edx = 0xDDDD0003u;
    g_ebx = 0xB0B0B0B0u; g_esi = 0x51515151u; g_edi = 0xD1D1D1D1u; g_ebp = 0xEBEBEBEBu;
    g_esp = STACK;
    g_df = 0;
    g_fp_top = 0;
}

/* stdcall frame: the arguments, then the return address at [esp]. */
static void frame(uint32_t a0, uint32_t a1, uint32_t a2, int n)
{
    uint32_t args[3] = { a0, a1, a2 };
    int i;
    for (i = n - 1; i >= 0; i--) { g_esp -= 4u; wr(g_esp, args[i]); }
    g_esp -= 4u;
    wr(g_esp, RET_VA);
}

/* ---- the cases ---------------------------------------------------------- */

static int repl_svc(void) { return xbox_api_SetVertexShaderConstant_4361(PDEV); }
static int repl_lvs(void) { return xbox_api_LoadVertexShader_4361(SA_lvs); }
static int repl_ps(void) { return xbox_api_SetPixelShader_4361(SA_ps); }
static int repl_tex(void) { return xbox_api_SetTexture_4361(SA_tex); }

#define RELOC (STANDIN_BASE + 0x8000u)   /* a copy of SetPixelShader, one byte changed */
static int repl_ps_other(void) { return xbox_api_SetPixelShader_4361(RELOC + (SA_ps - STANDIN_BASE)); }

static void run(const char *name, void (*orig)(void), int (*repl)(void), int expect)
{
    rc_case c;
    memset(&c, 0, sizeof c);
    c.name = name;
    c.original = orig;
    c.replacement = repl;
    c.reset = rec_reset;
    c.normalise = normalise;
    /* eax: the handlers' notes ("Not reproduced: eax"); ecx and edx: stdcall
     * scratch, which no caller of these void functions reads [guess: the
     * ABI, not checked per call site]. */
    c.ignore = RC_SCRATCH;
    c.expect = expect;
    c.effects = RC_EFFECTS_MODELLED;
    rc_run(&c);
}

static void svc_cases(void)
{
    base(); frame(0, OBJ, 0, 3);
    run("SetVertexShaderConstant: no constants", SUB_svc, repl_svc, RC_TAKEN);
    base(); frame(3, OBJ, 1, 3);
    run("SetVertexShaderConstant: one", SUB_svc, repl_svc, RC_TAKEN);
    base(); frame((uint32_t)-96, OBJ + 0x40u, 10, 3);
    run("SetVertexShaderConstant: ten at register -96 (two runs)", SUB_svc, repl_svc, RC_TAKEN);
    base(); frame(10, OBJ, 32, 3);
    run("SetVertexShaderConstant: 32 (four runs)", SUB_svc, repl_svc, RC_TAKEN);
    base(); wr(DEV + 8u, 0x10u); frame(7, OBJ, 5, 3);
    run("SetVertexShaderConstant: flags 0x10 (no shadow copy)", SUB_svc, repl_svc, RC_TAKEN);
    base(); wr(DEV, THR - 4u); frame(0, OBJ, 2, 3);
    run("SetVertexShaderConstant: no room (declines)", SUB_svc, repl_svc, RC_DECLINED);
    base(); frame(0, OBJ, 193, 3);
    run("SetVertexShaderConstant: 193 constants (declines)", SUB_svc, repl_svc, RC_DECLINED);
    base(); s_full = 1; frame(0, OBJ, 2, 3);
    run("SetVertexShaderConstant: queue full (declines)", SUB_svc, repl_svc, RC_DECLINED);
    s_full = 0;
}

#define VS (OBJ + 0x1000u)
/* A program: a count-1 header (the constant slot), SET_TRANSFORM_PROGRAM,
 * a constant run, the zero header. bad: a constant run first. */
static void vs_program(int bad)
{
    uint32_t p = VS + 0x114u, n = 0, i;
#define W(v) do { wr(p, (v)); p += 4u; n++; } while (0)
    if (bad) { W(0x00080B80u); W(1); W(2); }
    W(0x00041EA0u); W(5);
    W(0x00100B00u); for (i = 0; i < 4; i++) W(0x0B000000u + i);
    W(0x000C0B80u); for (i = 0; i < 3; i++) W(0xC0000000u + i);
#undef W
    wr(p, 0);
    wr(VS + 0xCu, n);
}

static void lvs_cases(void)
{
    base(); vs_program(0); frame(VS + 1u, 2, 0, 2);
    run("LoadVertexShader: program and constants", SUB_lvs, repl_lvs, RC_TAKEN);
    base(); vs_program(0); wr(DEV + 8u, 0x10u); frame(VS + 1u, 9, 0, 2);
    run("LoadVertexShader: flags 0x10 (no shadow copy)", SUB_lvs, repl_lvs, RC_TAKEN);
    base(); vs_program(0); wr(DEV, THR + 0x200u - 4u * 13u); frame(VS + 1u, 2, 0, 2);
    run("LoadVertexShader: no room (declines)", SUB_lvs, repl_lvs, RC_DECLINED);
    base(); vs_program(1); frame(VS + 1u, 0x40, 0, 2);
    run("LoadVertexShader: constants before their slot (declines)", SUB_lvs, repl_lvs, RC_DECLINED);
}

#define PSH (OBJ + 0x2000u)
#define DEF (OBJ + 0x3000u)
static void ps_base(int v374)
{
    base();
    wr(PSH + 8u, DEF);
    if (!v374) { wr(DEF + 0x20u, 0); wr(DEF + 0x24u, 0); }
    wr(DEV + 0x370u, OBJ + 0x2800u);   /* a shader before */
}

static void ps_cases(void)
{
    ps_base(1); frame(PSH, 0, 0, 1);
    run("SetPixelShader: with the texture-factor pair", SUB_ps, repl_ps, RC_TAKEN);
    ps_base(0); frame(PSH, 0, 0, 1);
    run("SetPixelShader: without it", SUB_ps, repl_ps, RC_TAKEN);
    ps_base(1); wr(DEV + 8u, 0x10u); frame(PSH, 0, 0, 1);
    run("SetPixelShader: flags 0x10 (no shadow copy)", SUB_ps, repl_ps, RC_TAKEN);
    ps_base(1); frame(0, 0, 0, 1);
    run("SetPixelShader: no shader (declines)", SUB_ps, repl_ps, RC_DECLINED);
    ps_base(1); wr(DEV + 0x370u, 0); frame(PSH, 0, 0, 1);
    run("SetPixelShader: none before (declines)", SUB_ps, repl_ps, RC_DECLINED);
    ps_base(1); wr(DEV, THR); frame(PSH, 0, 0, 1);
    run("SetPixelShader: no room (declines)", SUB_ps, repl_ps, RC_DECLINED);
    ps_base(1);
    memcpy(s_win + RELOC, k_standin_code, sizeof k_standin_code);
    s_win[RELOC + (SA_ps - STANDIN_BASE)] ^= 0x01u;   /* its first byte: never an operand */
    frame(PSH, 0, 0, 1);
    run("SetPixelShader: other code (a byte changed: declines)", SUB_ps, repl_ps_other, RC_DECLINED);
}

#define T1 (OBJ + 0x4000u)
#define T2 (OBJ + 0x4100u)
static void tex_base(void)
{
    uint32_t s;
    base();
    for (s = 0; s < 4; s++)
        wr(DEV + 0xA78u + 4u * s, 0);
    wr(T1, 0x00080001u); wr(T1 + 4u, 0x01230000u); wr(T1 + 0xCu, 0x0001A5F6u); wr(T1 + 0x10u, 0);
    wr(T2, 0x00100002u); wr(T2 + 4u, 0x04560000u); wr(T2 + 0xCu, 0x00012904u);
    wr(T2 + 0x10u, 0x3F0FF27Fu);      /* linear: pitch byte 0x3F, 0x280 x 0x0F0 */
}

static void tex_cases(void)
{
    tex_base(); frame(0, T1, 0, 2);
    run("SetTexture: stage 0, none before, a new format", SUB_tex, repl_tex, RC_TAKEN);
    tex_base(); wr(DEV + 0xA78u + 4u, T1); wr(DEV + 0xCu + 4u, 0x00012904u & 0xF4u); frame(1, T2, 0, 2);
    run("SetTexture: stage 1, linear, same format bits", SUB_tex, repl_tex, RC_TAKEN);
    tex_base(); wr(DEV + 0xA78u + 8u, T2); frame(2, 0, 0, 2);
    run("SetTexture: stage 2, cleared", SUB_tex, repl_tex, RC_TAKEN);
    tex_base(); wr(DEV + 0xA78u + 12u, T2); frame(3, T2, 0, 2);
    run("SetTexture: stage 3, the same texture again", SUB_tex, repl_tex, RC_TAKEN);
    tex_base(); wr(T2, 0x00080000u); wr(DEV + 0xA78u, T2); frame(0, T1, 0, 2);
    run("SetTexture: the old one's last reference (declines)", SUB_tex, repl_tex, RC_DECLINED);
    tex_base(); wr(DEV, THR + 8u); frame(0, T1, 0, 2);
    run("SetTexture: no room (declines)", SUB_tex, repl_tex, RC_DECLINED);
}

/* Check mode: the handler queues, writes its marker, runs the body after it
 * and compares the body's stores with its own prediction. */
static int check_mode(void)
{
    struct { const char *name; void (*setup)(void); int (*repl)(void); } k[3];
    int i, bad = 0;
    s_check = 1;
    for (i = 0; i < 3; i++) {
        uint64_t ok0 = s_state[2], bad0 = s_state[0], skip0 = s_state[1];
        int took;
        rec_reset();
        if (i == 0) { base(); vs_program(0); frame(VS + 1u, 2, 0, 2); took = repl_lvs(); }
        else if (i == 1) { ps_base(1); frame(PSH, 0, 0, 1); took = repl_ps(); }
        else { tex_base(); frame(0, T1, 0, 2); took = repl_tex(); }
        if (!took || s_state[2] != ok0 + 1 || s_state[0] != bad0 || s_state[1] != skip0 ||
            g_esp != STACK) {
            bad++;
            printf("  check mode %d: FAIL (took %d, ok %llu, bad %llu, skipped %llu, esp 0x%08X)\n",
                   i, took, (unsigned long long)(s_state[2] - ok0),
                   (unsigned long long)(s_state[0] - bad0),
                   (unsigned long long)(s_state[1] - skip0), g_esp);
        } else
            printf("  check mode %d: PASS (the handler's own comparison agrees)\n", i);
    }
    (void)k;
    s_check = 0;
    return bad;
}

int main(void)
{
    int bad;
    s_win = (uint8_t *)calloc(1, WIN);
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)s_win;
    rc_window(s_win, 0, WIN);
    svc_cases();
    lvs_cases();
    ps_cases();
    tex_cases();
    bad = check_mode();
    if (s_bad_saved)
        printf("  vsconst words-saved mismatches: %d\n", s_bad_saved);
    printf("check-mode failures: %d\n", bad + s_bad_saved);
    return rc_summary("api_d3d_4361") | (bad || s_bad_saved);
}

/*
 * rc.c - the replacement check's harness (rc.h).
 */
/* The runtime's declarations (the MMX file is declared for generated code
 * only); no register macros: this is hand-written C. */
#define RECOMP_GENERATED_CODE
#define RECOMP_REG_LOCALS
#include "recomp_types.h"
#include "rc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#define RC_POSIX 1
#endif

static uint8_t *s_base;
static uint32_t s_lo, s_hi;
static int s_runs, s_failed, s_invalid;
static unsigned s_last;
static int s_in_repl, s_effects, s_effects_allowed;
static const char *s_effect_what;

/* Replay: the pages of the window that hold captured bytes (others are
 * PROT_NONE). NULL outside a replay: every page counts. */
static uint8_t *s_readable;
#define RC_PAGE 4096u

void rc_window(uint8_t *base, uint32_t lo, uint32_t hi)
{
    free(s_readable);               /* a retained replay window's coverage */
    s_readable = NULL;
    s_base = base;
    s_lo = lo;
    s_hi = hi;
}

void rc_effect(const char *what)
{
    if (s_in_repl) {
        s_effects++;
        if (!s_effect_what)
            s_effect_what = what;
    }
}

void rc_regs_get(rc_regs *r)
{
    memset(r, 0, sizeof *r);
    r->eax = g_eax; r->ecx = g_ecx; r->edx = g_edx; r->ebx = g_ebx;
    r->esp = g_esp; r->ebp = g_ebp; r->esi = g_esi; r->edi = g_edi;
    r->eflags = g_eflags;
    r->fs_base = g_fs_base;
    r->seh_ebp = g_seh_ebp;
    r->eh_target = g_eh_target;
    r->df = g_df;
    memcpy(r->fp, g_fp_stack, sizeof r->fp);
    r->fp_top = g_fp_top;
    r->fp_cw = g_fp_control_word;
    r->fp_cc = g_fp_cc;
    r->fp_cmp = g_fp_cmp;
    r->mxcsr = g_mxcsr;
    memcpy(r->xmm[0], &g_xmm0, 16); memcpy(r->xmm[1], &g_xmm1, 16);
    memcpy(r->xmm[2], &g_xmm2, 16); memcpy(r->xmm[3], &g_xmm3, 16);
    memcpy(r->xmm[4], &g_xmm4, 16); memcpy(r->xmm[5], &g_xmm5, 16);
    memcpy(r->xmm[6], &g_xmm6, 16); memcpy(r->xmm[7], &g_xmm7, 16);
    memcpy(r->mm[0], &g_mm0, 8); memcpy(r->mm[1], &g_mm1, 8);
    memcpy(r->mm[2], &g_mm2, 8); memcpy(r->mm[3], &g_mm3, 8);
    memcpy(r->mm[4], &g_mm4, 8); memcpy(r->mm[5], &g_mm5, 8);
    memcpy(r->mm[6], &g_mm6, 8); memcpy(r->mm[7], &g_mm7, 8);
}

void rc_regs_set(const rc_regs *r)
{
    g_eax = r->eax; g_ecx = r->ecx; g_edx = r->edx; g_ebx = r->ebx;
    g_esp = r->esp; g_ebp = r->ebp; g_esi = r->esi; g_edi = r->edi;
    g_eflags = r->eflags;
    g_fs_base = r->fs_base;
    g_seh_ebp = r->seh_ebp;
    g_eh_target = r->eh_target;
    g_df = r->df;
    memcpy(g_fp_stack, r->fp, sizeof r->fp);
    g_fp_top = r->fp_top;
    g_fp_control_word = r->fp_cw;
    g_fp_cc = r->fp_cc;
    g_fp_cmp = r->fp_cmp;
    g_mxcsr = r->mxcsr;
    memcpy(&g_xmm0, r->xmm[0], 16); memcpy(&g_xmm1, r->xmm[1], 16);
    memcpy(&g_xmm2, r->xmm[2], 16); memcpy(&g_xmm3, r->xmm[3], 16);
    memcpy(&g_xmm4, r->xmm[4], 16); memcpy(&g_xmm5, r->xmm[5], 16);
    memcpy(&g_xmm6, r->xmm[6], 16); memcpy(&g_xmm7, r->xmm[7], 16);
    memcpy(&g_mm0, r->mm[0], 8); memcpy(&g_mm1, r->mm[1], 8);
    memcpy(&g_mm2, r->mm[2], 8); memcpy(&g_mm3, r->mm[3], 8);
    memcpy(&g_mm4, r->mm[4], 8); memcpy(&g_mm5, r->mm[5], 8);
    memcpy(&g_mm6, r->mm[6], 8); memcpy(&g_mm7, r->mm[7], 8);
}

/* The window's bytes, page by page (a replay's unmapped pages skipped). */
static int page_ok(uint32_t va)
{
    return !s_readable || s_readable[(va - s_lo) / RC_PAGE];
}

static void mem_save(uint8_t *dst)
{
    uint32_t va;
    for (va = s_lo; va < s_hi; va += RC_PAGE) {
        uint32_t n = s_hi - va < RC_PAGE ? s_hi - va : RC_PAGE;
        if (page_ok(va))
            memcpy(dst + (va - s_lo), s_base + va, n);
    }
}

static void mem_load(const uint8_t *src)
{
    uint32_t va;
    for (va = s_lo; va < s_hi; va += RC_PAGE) {
        uint32_t n = s_hi - va < RC_PAGE ? s_hi - va : RC_PAGE;
        if (page_ok(va))
            memcpy(s_base + va, src + (va - s_lo), n);
    }
}

static const char *const k_reg_names[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };

/* The general registers in RC_EAX..RC_EDI order. */
static void gprs(const rc_regs *r, uint32_t out[8])
{
    out[0] = r->eax; out[1] = r->ecx; out[2] = r->edx; out[3] = r->ebx;
    out[4] = r->esp; out[5] = r->ebp; out[6] = r->esi; out[7] = r->edi;
}

/* Byte by byte, mem_a against the live window: every byte but the unmapped
 * pages of a replay and the dead stack. */
static unsigned mem_diff(const rc_regs *in, const uint8_t *mem_in, const uint8_t *mem_a,
                         const char *a_name, int show, uint32_t dead)
{
    uint32_t va, shown = 0, count = 0;
    /* The stack below the caller's esp (the return address at in->esp) is
     * dead once the function returns: the original's pushes and locals
     * there are not results. */
    uint32_t dead_hi = dead ? in->esp : 0, dead_lo = in->esp > dead ? in->esp - dead : 0;
    const uint8_t *live = s_base + s_lo;

    for (va = s_lo; va < s_hi; va++) {
        uint32_t off = va - s_lo;
        if ((va & (RC_PAGE - 1u)) == 0 && !page_ok(va)) {
            va += RC_PAGE - 1u;
            continue;
        }
        if (va >= dead_lo && va < dead_hi)
            continue;
        if (mem_a[off] != live[off]) {
            count++;
            if (show && shown++ < 8)
                printf("    [0x%08X]: %s 0x%02X, replacement 0x%02X (in 0x%02X)\n", va,
                       a_name, mem_a[off], live[off], mem_in[off]);
        }
    }
    if (show && count > 8)
        printf("    ... %u differing bytes in all\n", count);
    return count;
}

static unsigned compare(const rc_case *c, const rc_regs *in, const rc_regs *a, const rc_regs *b,
                        const uint8_t *mem_in, const uint8_t *mem_a)
{
    unsigned diff = 0, i;
    uint32_t ia[8], ra[8], rb[8];

    gprs(in, ia); gprs(a, ra); gprs(b, rb);
    for (i = 0; i < 8; i++)
        if (!(c->ignore & (1u << i)) && ra[i] != rb[i]) {
            diff |= 1u << i;
            printf("    %s: original 0x%08X, replacement 0x%08X (in 0x%08X)\n",
                   k_reg_names[i], ra[i], rb[i], ia[i]);
        }
    if (!(c->ignore & RC_FLAGS) && (a->eflags != b->eflags || a->df != b->df)) {
        diff |= RC_FLAGS;
        printf("    eflags/df: original 0x%08X/%d, replacement 0x%08X/%d\n",
               a->eflags, a->df, b->eflags, b->df);
    }
    if (!(c->ignore & RC_X87) &&
        (memcmp(a->fp, b->fp, sizeof a->fp) || a->fp_top != b->fp_top || a->fp_cw != b->fp_cw ||
         a->fp_cc != b->fp_cc || a->fp_cmp != b->fp_cmp)) {
        diff |= RC_X87;
        printf("    x87: original top %d cw 0x%04X, replacement top %d cw 0x%04X%s\n",
               a->fp_top, a->fp_cw, b->fp_top, b->fp_cw,
               memcmp(a->fp, b->fp, sizeof a->fp) ? " (stack values differ)" : "");
    }
    if (!(c->ignore & RC_SSE) && (memcmp(a->xmm, b->xmm, sizeof a->xmm) || a->mxcsr != b->mxcsr)) {
        diff |= RC_SSE;
        printf("    sse: the xmm registers or mxcsr differ\n");
    }
    if (!(c->ignore & RC_MMX) && memcmp(a->mm, b->mm, sizeof a->mm)) {
        diff |= RC_MMX;
        printf("    mmx: the mm registers differ\n");
    }
    /* g_seh_ebp is restored but not compared: lifted code writes it as
     * scratch before tail calls. */
    if (!(c->ignore & RC_ENV) && (a->fs_base != b->fs_base || a->eh_target != b->eh_target)) {
        diff |= RC_ENV;
        printf("    fs base / eh target: original 0x%08X/0x%08X, replacement 0x%08X/0x%08X\n",
               a->fs_base, a->eh_target, b->fs_base, b->eh_target);
    }
    if (!(c->ignore & RC_MEM) && mem_diff(in, mem_in, mem_a, "original", 1,
                                              c->dead_stack ? c->dead_stack : RC_DEAD_STACK))
        diff |= RC_MEM;
    return diff;
}

/* The snapshots, kept between cases (a replay's fault leaves no leak). */
static uint8_t *s_mem_in, *s_mem_a;
static size_t s_mem_cap;

int rc_run(const rc_case *c)
{
    rc_regs in, a, b;
    size_t span = (size_t)(s_hi - s_lo);
    unsigned diff = 0;
    int taken;

    if (span > s_mem_cap) {
        free(s_mem_in);
        free(s_mem_a);
        s_mem_in = (uint8_t *)malloc(span);
        s_mem_a = (uint8_t *)malloc(span);
        s_mem_cap = s_mem_in && s_mem_a ? span : 0;
    }
    if (!s_mem_cap || !s_base) {
        printf("  %-60s FAIL (no window)\n", c->name);
        s_runs++;
        s_failed++;
        s_last = ~0u;
        return 1;
    }
    rc_regs_get(&in);
    mem_save(s_mem_in);

    if (c->reset) c->reset();
    c->original();
    rc_regs_get(&a);
    mem_save(s_mem_a);

    rc_regs_set(&in);
    mem_load(s_mem_in);
    if (c->reset) c->reset();
    s_effects = 0;
    s_effect_what = NULL;
    s_effects_allowed = c->effects;
    s_in_repl = 1;
    taken = c->replacement();
    s_in_repl = 0;
    if (!taken) {
        /* A decline changes nothing and has no effect: then the body runs,
         * as the hook lets it. */
        rc_regs d;
        rc_regs_get(&d);
        if (memcmp(&d, &in, sizeof d) || mem_diff(&in, s_mem_in, s_mem_in, "input", 1, 0) ||
            s_effects) {
            diff |= RC_DIFF_DECLINE;
            printf("    the replacement declined but changed the state or had an effect\n");
        }
        rc_regs_set(&in);
        mem_load(s_mem_in);
        c->original();
    } else if (c->normalise && c->normalise()) {
        diff |= RC_DIFF_NORMALISE;
        printf("    the replacement's modelled effect is not in the form its model needs\n");
    }
    rc_regs_get(&b);

    diff |= compare(c, &in, &a, &b, s_mem_in, s_mem_a);
    if (c->expect != RC_ANY && taken != c->expect) {
        diff |= RC_DIFF_EXPECT;
        printf("    the replacement %s; the case expects it %s\n",
               taken ? "took the call" : "declined", c->expect ? "taken" : "declined");
    }
    if (s_effects && s_effects_allowed == RC_EFFECTS_NONE) {
        diff |= RC_DIFF_EFFECT;
        printf("    the replacement had %d external effect(s) (first: %s); its class allows none\n",
               s_effects, s_effect_what ? s_effect_what : "?");
    }
    /* Leave the original's after-state, as rc.h promises. */
    rc_regs_set(&a);
    mem_load(s_mem_a);
    s_runs++;
    s_last = diff;
    if (diff)
        s_failed++;
    printf("  %-60s %s%s\n", c->name, diff ? "FAIL" : "PASS",
           taken ? "" : " (declined: the original ran)");
    return diff ? 1 : 0;
}

uint32_t rc_input32(uint32_t va)
{
    uint32_t v = 0;
    if (s_mem_in && va >= s_lo && va + 4u <= s_hi)
        memcpy(&v, s_mem_in + (va - s_lo), 4);
    return v;
}

int rc_failures(void) { return s_failed; }
unsigned rc_last_diff(void) { return s_last; }

int rc_summary(const char *suite)
{
    printf("%s: %d cases, %d failed\n", suite, s_runs, s_failed);
    if (s_invalid)
        printf("%s: %d replays invalid (a page outside the capture)\n", suite, s_invalid);
    return s_failed ? 1 : 0;
}

/* ---- captures ----------------------------------------------------------- */

static int put(FILE *f, const void *p, size_t n) { return fwrite(p, 1, n, f) == n ? 0 : -1; }
static int put32(FILE *f, uint32_t v) { return put(f, &v, 4); }

int rc_capture_write(const char *path, const char *name, const rc_range *ranges, uint32_t n)
{
    FILE *f;
    rc_regs r;
    uint32_t i, len = (uint32_t)strlen(name);
    int bad = 0;

    if ((s_lo | s_hi) & (RC_PAGE - 1u))
        return -1;                  /* whole pages only: a window on page bounds */
    for (i = 0; i < n; i++)
        if (!ranges[i].n || ranges[i].va < s_lo || (uint64_t)ranges[i].va + ranges[i].n > s_hi)
            return -1;
    f = fopen(path, "wb");
    if (!f)
        return -1;
    rc_regs_get(&r);
    bad |= put(f, "RCAP", 4);
    bad |= put32(f, 1);
    bad |= put32(f, len);
    bad |= put(f, name, len);
    bad |= put(f, &r, sizeof r);
    bad |= put32(f, n);
    for (i = 0; i < n && !bad; i++) {
        /* whole pages: a replay must not invent the bytes around a range */
        uint32_t lo = ranges[i].va & ~(RC_PAGE - 1u);
        uint64_t hi = ((uint64_t)ranges[i].va + ranges[i].n + RC_PAGE - 1u) & ~(uint64_t)(RC_PAGE - 1u);
        bad |= put32(f, lo);
        bad |= put32(f, (uint32_t)(hi - lo));
        bad |= put(f, s_base + lo, (size_t)(hi - lo));
    }
    if (fclose(f))
        bad = -1;
    return bad ? -1 : 0;
}

#ifdef RC_POSIX
static sigjmp_buf s_fault_jb;
static volatile uintptr_t s_fault_addr;
static volatile int s_fault_armed;
static uint8_t *volatile s_fault_win;
static volatile size_t s_fault_size;
static struct sigaction s_old_segv, s_old_bus;

/* Only a touch of an unmapped page of the replay window is an invalid
 * sample. Anything else is a real crash: the old handler comes back and the
 * faulting instruction runs again under it. */
static void on_fault(int sig, siginfo_t *si, void *uc)
{
    uintptr_t a = (uintptr_t)si->si_addr, w = (uintptr_t)s_fault_win;
    (void)uc;
    if (s_fault_armed && si->si_code > 0 && a >= w && a < w + s_fault_size &&
        !s_readable[(a - w) / RC_PAGE]) {
        s_fault_addr = a;
        siglongjmp(s_fault_jb, 1);
    }
    sigaction(SIGSEGV, &s_old_segv, NULL);
    sigaction(SIGBUS, &s_old_bus, NULL);
    if (si->si_code <= 0)
        raise(sig);                 /* sent, not a fault: deliver it as it would have been */
}

static int get(FILE *f, void *p, size_t n) { return fread(p, 1, n, f) == n ? 0 : -1; }

int rc_replay(const char *path, const rc_case *c, uint32_t size, uint8_t **window_out)
{
    FILE *f = fopen(path, "rb");
    char magic[4], name[256];
    uint32_t ver, len, nr, i;
    rc_regs r;
    uint8_t *win;
    uint8_t *readable;
    uint32_t npages = (size + RC_PAGE - 1u) / RC_PAGE;
    struct sigaction sa;
    volatile int result;
    uint8_t *old_base = s_base;
    uint32_t old_lo = s_lo, old_hi = s_hi;
    ptrdiff_t old_off = g_xbox_mem_offset;

    if (window_out)
        *window_out = NULL;
    if (!f)
        return 2;
    if (get(f, magic, 4) || memcmp(magic, "RCAP", 4) || get(f, &ver, 4) || ver != 1 ||
        get(f, &len, 4) || len >= sizeof name || get(f, name, len) || get(f, &r, sizeof r) ||
        get(f, &nr, 4)) {
        fclose(f);
        printf("  %-60s INVALID (not a capture: %s)\n", c->name, path);
        s_invalid++;
        return 2;
    }
    name[len] = 0;
    win = (uint8_t *)mmap(NULL, (size_t)npages * RC_PAGE, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    readable = (uint8_t *)calloc(npages, 1);
    if (win == MAP_FAILED || !readable) {
        fclose(f);
        free(readable);
        return 2;
    }
    for (i = 0; i < nr; i++) {
        uint32_t va, n, p;
        if (get(f, &va, 4) || get(f, &n, 4) || (uint64_t)va + n > size ||
            ((va | n) & (RC_PAGE - 1u))) {
            fclose(f);
            munmap(win, (size_t)npages * RC_PAGE);
            free(readable);
            printf("  %-60s INVALID (a range outside the window or not whole pages)\n", c->name);
            s_invalid++;
            return 2;
        }
        for (p = va / RC_PAGE; n && p <= (va + n - 1u) / RC_PAGE; p++)
            if (!readable[p]) {
                mprotect(win + (size_t)p * RC_PAGE, RC_PAGE, PROT_READ | PROT_WRITE);
                readable[p] = 1;
            }
        if (n && get(f, win + va, n)) {
            fclose(f);
            munmap(win, (size_t)npages * RC_PAGE);
            free(readable);
            s_invalid++;
            return 2;
        }
    }
    fclose(f);

    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)win;
    rc_window(win, 0, npages * RC_PAGE);
    s_readable = readable;
    rc_regs_set(&r);

    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    s_fault_win = win;
    s_fault_size = (size_t)npages * RC_PAGE;
    sigaction(SIGSEGV, &sa, &s_old_segv);
    sigaction(SIGBUS, &sa, &s_old_bus);
    if (sigsetjmp(s_fault_jb, 1) == 0) {
        s_fault_armed = 1;
        result = rc_run(c);
        s_fault_armed = 0;
    } else {
        uintptr_t a = s_fault_addr;
        s_fault_armed = 0;
        s_in_repl = 0;
        printf("  %-60s INVALID (touched guest 0x%08X, outside the capture of %s)\n",
               c->name, (unsigned)(a - (uintptr_t)win), name);
        s_invalid++;
        result = 2;
    }
    sigaction(SIGSEGV, &s_old_segv, NULL);
    sigaction(SIGBUS, &s_old_bus, NULL);
    s_fault_win = NULL;
    if (window_out) {
        /* the caller's now: the window stays the harness's, its coverage
         * with it, until the next rc_window or rc_replay */
        *window_out = win;
    } else {
        s_readable = NULL;
        free(readable);
        rc_window(old_base, old_lo, old_hi);
        g_xbox_mem_offset = old_off;
        munmap(win, (size_t)npages * RC_PAGE);
    }
    return result;
}
#else
int rc_replay(const char *path, const rc_case *c, uint32_t size, uint8_t **window_out)
{
    (void)path; (void)size;
    if (window_out)
        *window_out = NULL;
    printf("  %-60s INVALID (replay needs POSIX)\n", c->name);
    s_invalid++;
    return 2;
}
#endif

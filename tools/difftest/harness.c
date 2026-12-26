/* difftest harness: runs lifted snippets (dt_funcs.c, generated) from
 * register/memory states Python wrote, and writes back what they left.
 *
 *   harness STATES JOBS OUT
 *
 * STATES: u32 nwin; nwin x (u32 addr, u32 size); u32 nstates; then per state
 *         a STATE_SIZE register image followed by every window's bytes.
 * JOBS:   u32 njobs; njobs x (u32 fn, u32 state).
 * OUT:    per job: u32 status, u32 unimpl, STATE_SIZE image, u32 nchanges,
 *         nchanges x (u32 addr, u8 value), u32 npages, npages x u32 addr.
 *
 * Guest memory is a 4 GiB PROT_NONE reservation (g_xbox_mem_offset points at
 * it) with the windows made read/write. Any other page the code touches is
 * mapped zero-filled on its first fault and recorded, the same thing the
 * Unicorn side does with an unmapped-memory hook, so a wrong address shows up
 * as a different set of pages rather than a crash. SIGFPE (a lifted div by
 * zero or an overflowing quotient) ends the job as a fault, as #DE ends the
 * reference run. The image layout is machine.py's STATE_* offsets. MIT. */
#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xmmintrin.h>
#define RECOMP_GENERATED_CODE   /* for the MMX file */
#include "recomp_types.h"

typedef void (*dt_fn)(void);
extern dt_fn const dt_table[];
extern const unsigned dt_count;

/* ---- the guest registers and runtime globals the lifted code names ---- */
RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp;
RECOMP_TLS uint32_t g_seh_ebp, g_fs_base, g_eflags = 2, g_eh_target;
RECOMP_TLS int g_df;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top;
RECOMP_TLS uint16_t g_fp_control_word = 0x027F;
RECOMP_TLS int g_fp_cmp;
RECOMP_TLS uint16_t g_fp_cc;
RECOMP_TLS uint32_t g_mxcsr = 0x1F80;
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3, g_xmm4, g_xmm5, g_xmm6, g_xmm7;
RECOMP_TLS RecompMmx g_mm0, g_mm1, g_mm2, g_mm3, g_mm4, g_mm5, g_mm6, g_mm7;
RECOMP_TLS uint32_t g_icall_ring[ICALL_TRACE_SIZE];
RECOMP_TLS uint64_t g_icall_ring_count;
volatile uint32_t g_icall_trace[ICALL_TRACE_SIZE];
volatile uint32_t g_icall_trace_idx;
volatile uint64_t g_icall_count;
volatile uint64_t g_icall_guard_hits, g_icall_guard_misses;
ptrdiff_t g_xbox_mem_offset;
int g_force_return;
uint32_t g_xbox_code_lo, g_xbox_code_hi;
volatile int g_xbox_spin_sleep, g_xbox_irq_pending, g_xbox_pb_armed;
volatile int32_t g_xbox_guest_cpu_preempt, g_xbox_guest_cpu_ready;

static unsigned s_unimpl;
static sigjmp_buf s_fault;

void recomp_unimpl(const char *text, uint32_t va) { (void)text; (void)va; s_unimpl++; }
void recomp_debug_service(uint32_t s, uint32_t a) { (void)s; (void)a; }
void xbox_Cpuid(uint32_t leaf, uint32_t sub, uint32_t out[4])
{
    (void)sub;
    /* The runtime's answer for leaf 0/1 is a Pentium III; Unicorn reports
     * its own CPU, so cpuid's outputs are masked by the form. */
    out[0] = leaf ? 0x683u : 2u; out[1] = 0; out[2] = 0; out[3] = 0;
}
uint64_t xbox_ReadTimeStampCounter(void) { return 0; }
void xbox_SpinWait(uint32_t va) { (void)va; }
void xbox_CpuPreempt(uint32_t va) { (void)va; }
void xbox_CpuPoll(uint32_t va, uint32_t addr) { (void)va; (void)addr; }
uint32_t xbox_PortIn(uint32_t p, int w) { (void)p; (void)w; return 0; }
void xbox_PortOut(uint32_t p, uint32_t v, int w) { (void)p; (void)v; (void)w; }
uint32_t xbox_MmioLoad(uint32_t va, int size)
{
    uint32_t v = 0;
    memcpy(&v, (void *)XBOX_PTR(va), (size_t)size);
    return v;
}
void xbox_MmioStore(uint32_t va, uint32_t v, int size) { memcpy((void *)XBOX_PTR(va), &v, (size_t)size); }
void recomp_icall_trace_publish(void) {}
void recomp_icall_fail_log(uint32_t va) { (void)va; s_unimpl++; }
void recomp_icall_not_code_log(uint32_t va) { (void)va; s_unimpl++; }
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return 0; }
recomp_func_t recomp_lookup_kernel(uint32_t va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return 0; }
void recomp_trace_enter(const char *n, uint32_t va) { (void)n; (void)va; }
void recomp_trace_exit(const char *n, uint32_t va) { (void)n; (void)va; }
void recomp_trace_esp(const char *n, const char *t) { (void)n; (void)t; }
void recomp_plain_mem_guard_hit(const char *f, uint32_t a) { (void)f; (void)a; }
void recomp_regs_mismatch(const char *r, const char *f, int l, uint32_t a, uint32_t b)
{ (void)r; (void)f; (void)l; (void)a; (void)b; s_unimpl++; }
void recomp_ebp_changed(const char *f, int l, uint32_t a, uint32_t b)
{ (void)f; (void)l; (void)a; (void)b; }
jmp_buf *recomp_setjmp_slot(uint32_t va) { static jmp_buf b; (void)va; return &b; }
int recomp_guest_longjmp(uint32_t va, uint32_t v) { (void)va; (void)v; s_unimpl++; return 0; }
jmp_buf *recomp_eh_anchor(uint32_t va) { static jmp_buf b; (void)va; return &b; }
int recomp_eh_continue(uint32_t t, uint32_t f) { (void)t; (void)f; s_unimpl++; return 0; }
void recomp_eh_lost(uint32_t t) { (void)t; s_unimpl++; }
int recomp_patch_on(const char *k, const char *w, int m) { (void)k; (void)w; (void)m; return 0; }
double recomp_patch_var(const char *n) { (void)n; return 0; }
void recomp_patch_mark(const char *n) { (void)n; }

/* ---- guest memory ---- */
#define STATE_SIZE 304
#define MAX_WIN 16
#define MAX_PAGES 64
static uint8_t *s_base;
static uint32_t s_nwin, s_win_addr[MAX_WIN], s_win_size[MAX_WIN];
static uint32_t s_pages[MAX_PAGES];
static uint64_t s_off[MAX_PAGES];
static volatile unsigned s_npages;

static int in_window(uint32_t page)
{
    for (unsigned i = 0; i < s_nwin; i++)
        if (page + 0x1000u > s_win_addr[i] && page < s_win_addr[i] + s_win_size[i])
            return 1;
    return 0;
}

static void on_segv(int sig, siginfo_t *si, void *ctx)
{
    (void)sig; (void)ctx;
    uint8_t *a = (uint8_t *)si->si_addr;
    /* The 64 KiB past 4 GiB take an access that starts below 4 GiB and runs
     * over it; x86 wraps such an access to address 0, so those pages are
     * reported at their address mod 2^32, as Unicorn reports them. */
    if (a >= s_base && a < s_base + 0x100000000ull + 0x10000 && s_npages < MAX_PAGES) {
        uint64_t off = (uint64_t)(a - s_base) & ~(uint64_t)0xFFF;
        uint32_t page = (uint32_t)off;
        if (!in_window(page) &&
            mprotect(s_base + off, 0x1000, PROT_READ | PROT_WRITE) == 0) {
            s_off[s_npages] = off;
            s_pages[s_npages++] = page;
            return;
        }
    }
    siglongjmp(s_fault, 2);
}

static void on_fpe(int sig) { (void)sig; siglongjmp(s_fault, 1); }
static void on_ill(int sig) { (void)sig; siglongjmp(s_fault, 3); }
/* A job that runs past its alarm (a loop on data that never ends it, which
 * the reference stops at its instruction budget) ends with status 4. */
static void on_alarm(int sig) { (void)sig; siglongjmp(s_fault, 4); }

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len ? *len : 1);
    if (fread(p, 1, *len, f) != *len) { perror(path); exit(2); }
    fclose(f);
    return p;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static void load_state(const uint8_t *s)
{
    const uint32_t *r = (const uint32_t *)0;
    (void)r;
    g_eax = rd32(s + 0); g_ecx = rd32(s + 4); g_edx = rd32(s + 8); g_ebx = rd32(s + 12);
    g_esp = rd32(s + 16); g_ebp = rd32(s + 20); g_esi = rd32(s + 24); g_edi = rd32(s + 28);
    g_seh_ebp = g_ebp;
    uint32_t efl = rd32(s + 32);
    g_eflags = (efl & RECOMP_EFL_WRITABLE) | 2u;
    g_df = (int)((efl >> 10) & 1u);
    g_mxcsr = rd32(s + 36);
    uint16_t fcw, fsw;
    memcpy(&fcw, s + 40, 2); memcpy(&fsw, s + 42, 2);
    g_fp_control_word = fcw;
    recomp_fp_status_load(fsw);
    memcpy(g_fp_stack, s + 48, 64);
    for (unsigned i = 0; i < 8; i++)
        memcpy(recomp_xmm_reg(i), s + 112 + 16 * i, 16);
    RecompMmx *mm[8] = {&g_mm0, &g_mm1, &g_mm2, &g_mm3, &g_mm4, &g_mm5, &g_mm6, &g_mm7};
    for (unsigned i = 0; i < 8; i++)
        memcpy(mm[i], s + 240 + 8 * i, 8);
}

static void save_state(uint8_t *s)
{
    uint32_t r[8] = {g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi};
    memcpy(s, r, 32);
    uint32_t efl = (g_eflags & ~0x400u) | (g_df ? 0x400u : 0u);
    memcpy(s + 32, &efl, 4);
    memcpy(s + 36, &g_mxcsr, 4);
    uint16_t fcw = g_fp_control_word, fsw = recomp_fp_status_word();
    memcpy(s + 40, &fcw, 2); memcpy(s + 42, &fsw, 2);
    memset(s + 44, 0, 4);
    memcpy(s + 48, g_fp_stack, 64);
    for (unsigned i = 0; i < 8; i++)
        memcpy(s + 112 + 16 * i, recomp_xmm_reg(i), 16);
    RecompMmx *mm[8] = {&g_mm0, &g_mm1, &g_mm2, &g_mm3, &g_mm4, &g_mm5, &g_mm6, &g_mm7};
    for (unsigned i = 0; i < 8; i++)
        memcpy(s + 240 + 8 * i, mm[i], 8);
}

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: harness STATES JOBS OUT\n"); return 2; }
    size_t slen, jlen;
    uint8_t *sb = read_file(argv[1], &slen), *jb = read_file(argv[2], &jlen);
    s_nwin = rd32(sb);
    if (s_nwin > MAX_WIN) { fprintf(stderr, "too many windows\n"); return 2; }
    size_t off = 4, winbytes = 0;
    for (unsigned i = 0; i < s_nwin; i++) {
        s_win_addr[i] = rd32(sb + off); s_win_size[i] = rd32(sb + off + 4);
        winbytes += s_win_size[i]; off += 8;
    }
    uint32_t nstates = rd32(sb + off); off += 4;
    const uint8_t *states = sb + off;
    size_t rec = STATE_SIZE + winbytes;
    if (off + rec * nstates > slen) { fprintf(stderr, "short states file\n"); return 2; }

    s_base = mmap(NULL, 0x100000000ull + 0x10000, PROT_NONE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (s_base == MAP_FAILED) { perror("mmap"); return 2; }
    g_xbox_mem_offset = (ptrdiff_t)s_base;
    for (unsigned i = 0; i < s_nwin; i++) {
        uint32_t lo = s_win_addr[i] & ~0xFFFu;
        uint32_t hi = (s_win_addr[i] + s_win_size[i] + 0xFFFu) & ~0xFFFu;
        if (mprotect(s_base + lo, hi - lo, PROT_READ | PROT_WRITE)) { perror("mprotect"); return 2; }
    }
    uint8_t *snapshot = malloc(winbytes ? winbytes : 1);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    signal(SIGFPE, on_fpe);
    signal(SIGILL, on_ill);
    signal(SIGTRAP, on_ill);
    signal(SIGALRM, on_alarm);

    FILE *out = fopen(argv[3], "wb");
    if (!out) { perror(argv[3]); return 2; }
    uint32_t njobs = rd32(jb);
    unsigned host_csr = _mm_getcsr();
    for (uint32_t j = 0; j < njobs; j++) {
        uint32_t fn = rd32(jb + 4 + 8 * j), st = rd32(jb + 8 + 8 * j);
        if (fn >= dt_count || st >= nstates) { fprintf(stderr, "bad job\n"); return 2; }
        const uint8_t *s = states + rec * st;
        size_t w = STATE_SIZE;
        for (unsigned i = 0; i < s_nwin; i++) {
            memcpy(s_base + s_win_addr[i], s + w, s_win_size[i]);
            w += s_win_size[i];
        }
        load_state(s);
        s_unimpl = 0;
        s_npages = 0;
        uint32_t status = (uint32_t)sigsetjmp(s_fault, 1);
        if (status == 0) {
            alarm(2);
            dt_table[fn]();
        }
        alarm(0);
        _mm_setcsr(host_csr);
        uint8_t img[STATE_SIZE];
        save_state(img);
        fwrite(&status, 4, 1, out);
        fwrite(&s_unimpl, 4, 1, out);
        fwrite(img, 1, STATE_SIZE, out);
        /* changes: windows against their input, extra pages against zero */
        uint32_t nch = 0;
        long at = ftell(out);
        fwrite(&nch, 4, 1, out);
        w = STATE_SIZE;
        for (unsigned i = 0; i < s_nwin; i++) {
            const uint8_t *was = s + w, *now = s_base + s_win_addr[i];
            for (uint32_t k = 0; k < s_win_size[i]; k++)
                if (was[k] != now[k]) {
                    uint32_t a = s_win_addr[i] + k;
                    fwrite(&a, 4, 1, out); fwrite(&now[k], 1, 1, out); nch++;
                }
            w += s_win_size[i];
        }
        unsigned np = s_npages;
        for (unsigned p = 0; p < np; p++) {
            uint8_t *pg = s_base + s_off[p];
            for (uint32_t k = 0; k < 0x1000; k++)
                if (pg[k]) {
                    uint32_t a = s_pages[p] + k;
                    fwrite(&a, 4, 1, out); fwrite(&pg[k], 1, 1, out); nch++;
                }
            memset(pg, 0, 0x1000);
            mprotect(pg, 0x1000, PROT_NONE);
        }
        long end = ftell(out);
        fseek(out, at, SEEK_SET);
        fwrite(&nch, 4, 1, out);
        fseek(out, end, SEEK_SET);
        fwrite(&np, 4, 1, out);
        fwrite(s_pages, 4, np, out);
    }
    fclose(out);
    (void)snapshot;
    return 0;
}

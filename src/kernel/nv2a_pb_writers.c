/*
 * nv2a_pb_writers.c - RECOMP_TRACE=pb_writers=<prefix>: which guest function
 * wrote each push-buffer method the executor runs. See nv2a_pb_writers.h.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE             /* REG_RIP, dladdr, dl_iterate_phdr */
#endif
#include "nv2a_pb_writers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_env.h"
#include "kernel.h"            /* XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE */
#include "nv2a_pb_split.h"     /* nv2a_split_class */

int nv2a_pbw = -1;

int nv2a_pbw_class(uint32_t subch, uint32_t m)
{
    switch (nv2a_split_class(subch, m)) {
    case PBS_BEGIN: case PBS_INDEX: case PBS_INLINE: case PBS_IMM:
        return PBW_DRAW;
    case PBS_XCONST:
        return PBW_VCONST;
    case PBS_XPROG: case PBS_COMB:
        return PBW_SHADER;
    case PBS_XFF:
        return PBW_XFORM;
    case PBS_TEX: {
        /* SET_TEXTURE_*, 0x40 a stage: +0x00 OFFSET, +0x04 FORMAT,
         * +0x10 CONTROL1 (pitch), +0x1C IMAGE_RECT, +0x20 PALETTE bind a
         * texture; ADDRESS, CONTROL0, FILTER, BORDER_COLOR and the bump-env
         * words are the stage's state. */
        uint32_t r = (m - 0x1B00u) & 0x3Fu;
        return (r == 0x00 || r == 0x04 || r == 0x10 || r == 0x1C || r == 0x20)
               ? PBW_TEX : PBW_TSTATE;
    }
    case PBS_VFMT:
        return PBW_VBUF;
    case PBS_SURF: case PBS_CLEAR:
        return PBW_SURF;
    case PBS_STATE:
        return PBW_RSTATE;
    default:
        return PBW_SYNC;
    }
}

const char *nv2a_pbw_class_name(int cls)
{
    static const char *const n[PBW_NCLASS] = {
        "draw", "vconst", "shader", "xform", "rstate", "tstate", "tex",
        "vbuf", "surf", "sync"
    };
    return cls >= 0 && cls < PBW_NCLASS ? n[cls] : "?";
}

#if defined(__linux__) && defined(__x86_64__)

#include <dlfcn.h>
#include <elf.h>
#include <execinfo.h>
#include <fcntl.h>
#include <link.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

#include "xbox_memory_layout.h"   /* xbox_MemoryViews */

#define PBW_PAGE    4096u
#define PBW_WINDOW  XBOX_CONTIG_SIZE
#define PBW_PAGES   (PBW_WINDOW / PBW_PAGE)
#define PBW_W       8192u               /* writer slots (power of two) */
#define PBW_REACH   16u                 /* dwords a trapped store is credited with */
#define PBW_MAXVIEW 4

/* ---- recompiled functions: host range -> guest va ---- */
typedef struct { uintptr_t lo, hi; uint32_t va; } PbwSym;
static PbwSym  *s_sym;
static size_t   s_nsym, s_capsym;
static uintptr_t s_sym_lo = UINTPTR_MAX, s_sym_hi;

static void sym_add(uintptr_t host, size_t size, uint32_t va)
{
    if (s_nsym == s_capsym) {
        size_t c = s_capsym ? s_capsym * 2 : 4096;
        PbwSym *n = (PbwSym *)realloc(s_sym, c * sizeof *n);
        if (!n)
            return;
        s_sym = n;
        s_capsym = c;
    }
    s_sym[s_nsym].lo = host;
    s_sym[s_nsym].hi = host + size;
    s_sym[s_nsym].va = va;
    s_nsym++;
    if (host < s_sym_lo) s_sym_lo = host;
    if (host + size > s_sym_hi) s_sym_hi = host + size;
}

static int sym_cmp(const void *a, const void *b)
{
    const PbwSym *x = (const PbwSym *)a, *y = (const PbwSym *)b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}

/* The guest va of the recompiled function holding host pc, or 0. Called
 * from the fault handler: a binary search over a sorted array, no locks. */
static uint32_t sym_va(uintptr_t pc)
{
    size_t lo = 0, hi = s_nsym;
    if (pc < s_sym_lo || pc >= s_sym_hi)
        return 0;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (s_sym[mid].hi <= pc)
            lo = mid + 1;
        else if (s_sym[mid].lo > pc)
            hi = mid;
        else
            return s_sym[mid].va;
    }
    return 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* "sub_XXXXXXXX" exactly: its guest va, or 0. */
static uint32_t sub_name_va(const char *s)
{
    uint32_t v = 0;
    int i;
    if (strncmp(s, "sub_", 4) != 0)
        return 0;
    for (i = 4; i < 12; i++) {
        int h = hexval(s[i]);
        if (h < 0)
            return 0;
        v = (v << 4) | (uint32_t)h;
    }
    return s[12] == '\0' ? v : 0;
}

static int bias_cb(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    *(uintptr_t *)data = (uintptr_t)info->dlpi_addr;
    return 1;                        /* the first object is the program */
}

/* The executable's .symtab: every sub_XXXXXXXX function with its size. */
static void syms_load(void)
{
    struct stat st;
    uintptr_t bias = 0;
    const uint8_t *f;
    const Elf64_Ehdr *eh;
    const Elf64_Shdr *sh;
    int fd, i;

    fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0)
        return;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr)) {
        close(fd);
        return;
    }
    f = (const uint8_t *)mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (f == MAP_FAILED)
        return;
    eh = (const Elf64_Ehdr *)f;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64
            || eh->e_shoff == 0 || eh->e_shoff + (uint64_t)eh->e_shnum * sizeof *sh
               > (uint64_t)st.st_size) {
        munmap((void *)f, (size_t)st.st_size);
        return;
    }
    if (eh->e_type == ET_DYN)
        dl_iterate_phdr(bias_cb, &bias);
    sh = (const Elf64_Shdr *)(f + eh->e_shoff);
    for (i = 0; i < eh->e_shnum; i++) {
        const Elf64_Sym *sym;
        const char *str;
        size_t n, k;
        if (sh[i].sh_type != SHT_SYMTAB || sh[i].sh_link >= eh->e_shnum)
            continue;
        if (sh[i].sh_offset + sh[i].sh_size > (uint64_t)st.st_size
                || sh[sh[i].sh_link].sh_offset + sh[sh[i].sh_link].sh_size
                   > (uint64_t)st.st_size)
            continue;
        sym = (const Elf64_Sym *)(f + sh[i].sh_offset);
        str = (const char *)(f + sh[sh[i].sh_link].sh_offset);
        n = sh[i].sh_size / sizeof *sym;
        for (k = 0; k < n; k++) {
            uint32_t va;
            if (ELF64_ST_TYPE(sym[k].st_info) != STT_FUNC || !sym[k].st_size
                    || sym[k].st_name >= sh[sh[i].sh_link].sh_size)
                continue;
            va = sub_name_va(str + sym[k].st_name);
            if (va)
                sym_add(bias + sym[k].st_value, sym[k].st_size, va);
        }
    }
    munmap((void *)f, (size_t)st.st_size);
}

/* ---- writers ---- */
static uint32_t s_wva[PBW_W];           /* slot -> guest va, 0: free */
/* [writer id][class][kind][0 headers, 1 parameter words] */
static uint64_t s_cnt[PBW_W + 2][PBW_NCLASS][PBW_NKIND][2];

static uint32_t writer_id(uint32_t va)
{
    uint32_t i = (va * 2654435761u) & (PBW_W - 1), n;
    for (n = 0; n < PBW_W; n++, i = (i + 1) & (PBW_W - 1)) {
        uint32_t cur = __atomic_load_n(&s_wva[i], __ATOMIC_ACQUIRE);
        if (cur == va)
            return i + 2;
        if (cur == 0) {
            uint32_t z = 0;
            if (__atomic_compare_exchange_n(&s_wva[i], &z, va, 0,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
                    || z == va)
                return i + 2;
        }
    }
    return PBW_HOST;                    /* table full: counted as host */
}

static uint32_t writer_va(uint32_t id)
{
    return id >= 2 ? s_wva[id - 2] : id;
}

/* ---- the window, its views, the shadow ---- */
static uint8_t  *s_view[PBW_MAXVIEW];
static size_t    s_view_size[PBW_MAXVIEW];
static int       s_nview;
static uint16_t *s_shadow;              /* per dword: writer id, bit 15 read since */
static uint8_t   s_prot[PBW_PAGES];     /* 1: tracked (read-only between stores) */
static uint32_t  s_pages;
static uint64_t  s_faults, s_helper, s_hostw;
static uint32_t  s_from, s_flip;
static int       s_counting;
static char      s_path[1024];

/* A few host PCs that wrote with no recompiled function on the stack. */
#define PBW_HOSTPC 16
static uintptr_t s_hostpc[PBW_HOSTPC];
static uint64_t  s_hostpc_n[PBW_HOSTPC];

static __thread uint32_t t_step[2];     /* pages (+1) open for this thread's step */

static struct sigaction s_prev_segv, s_prev_trap;

/* The window offset of host address a, if it is in one of the views. */
static int view_off(uintptr_t a, uint32_t *off)
{
    int i;
    for (i = 0; i < s_nview; i++) {
        uintptr_t b = (uintptr_t)s_view[i];
        if (a >= b && a - b < s_view_size[i]) {
            *off = (uint32_t)(a - b);
            return 1;
        }
    }
    return 0;
}

static void page_prot(uint32_t pg, int prot)
{
    int i;
    for (i = 0; i < s_nview; i++)
        if ((size_t)(pg + 1) * PBW_PAGE <= s_view_size[i])
            mprotect(s_view[i] + (size_t)pg * PBW_PAGE, PBW_PAGE, prot);
}

static void chain(const struct sigaction *prev, int sig, siginfo_t *si, void *ucv)
{
    if (prev->sa_flags & SA_SIGINFO) {
        if (prev->sa_sigaction) {
            prev->sa_sigaction(sig, si, ucv);
            return;
        }
    } else if (prev->sa_handler != SIG_DFL && prev->sa_handler != SIG_IGN) {
        prev->sa_handler(sig);
        return;
    }
    signal(sig, SIG_DFL);               /* returning re-raises and dies by it */
}

static uint32_t writer_of(const ucontext_t *uc)
{
    uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    uint32_t va = sym_va(pc);
    void *bt[48];
    int n, i;

    if (va)
        return writer_id(va);
    /* A helper (memcpy, a runtime routine): the first recompiled function
     * on the host stack is the guest code that asked for the store. */
    n = backtrace(bt, 48);
    for (i = 0; i < n; i++) {
        va = sym_va((uintptr_t)bt[i]);
        if (va) {
            __atomic_add_fetch(&s_helper, 1, __ATOMIC_RELAXED);
            return writer_id(va);
        }
    }
    __atomic_add_fetch(&s_hostw, 1, __ATOMIC_RELAXED);
    for (i = 0; i < PBW_HOSTPC; i++) {
        uintptr_t z = 0;
        if (s_hostpc[i] == pc
                || __atomic_compare_exchange_n(&s_hostpc[i], &z, pc, 0,
                                               __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
                || z == pc) {
            __atomic_add_fetch(&s_hostpc_n[i], 1, __ATOMIC_RELAXED);
            break;
        }
    }
    return PBW_HOST;
}

static void on_segv(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    uint32_t off, pg, w, i, lo, hi;

    if (!view_off((uintptr_t)si->si_addr, &off) || !s_prot[off / PBW_PAGE]) {
        chain(&s_prev_segv, sig, si, ucv);
        return;
    }
    pg = off / PBW_PAGE;
    w = writer_of(uc);
    lo = off / 4u;
    hi = lo + PBW_REACH;
    if (hi > (pg + 1) * (PBW_PAGE / 4u))
        hi = (pg + 1) * (PBW_PAGE / 4u);
    for (i = lo; i < hi; i++)
        s_shadow[i] = (uint16_t)w;      /* written: the read-since bit clears */
    page_prot(pg, PROT_READ | PROT_WRITE);
    if (!t_step[0])
        t_step[0] = pg + 1;
    else
        t_step[1] = pg + 1;             /* a store across two tracked pages */
    uc->uc_mcontext.gregs[REG_EFL] |= 0x100;    /* TF: trap after the store */
    __atomic_add_fetch(&s_faults, 1, __ATOMIC_RELAXED);
}

static void on_trap(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    if (!t_step[0]) {
        chain(&s_prev_trap, sig, si, ucv);
        return;
    }
    uc->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x100;
    page_prot(t_step[0] - 1, PROT_READ);
    if (t_step[1])
        page_prot(t_step[1] - 1, PROT_READ);
    t_step[0] = t_step[1] = 0;
}

static int install(void)
{
    struct sigaction sa;
    void *bt[2];

    s_shadow = (uint16_t *)mmap(NULL, (PBW_WINDOW / 4u) * sizeof(uint16_t),
                                PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (s_shadow == MAP_FAILED) {
        s_shadow = NULL;
        return 0;
    }
    backtrace(bt, 2);                   /* loads the unwinder outside a handler */
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &s_prev_segv) != 0)
        return 0;
    sa.sa_sigaction = on_trap;
    if (sigaction(SIGTRAP, &sa, &s_prev_trap) != 0)
        return 0;
    return 1;
}

static void set_path(const char *prefix)
{
    char exe[512];
    const char *base = "program";
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n > 0) {
        exe[n] = '\0';
        base = strrchr(exe, '/') ? strrchr(exe, '/') + 1 : exe;
    }
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);   /* a relaunch keeps the pid */
        snprintf(s_path, sizeof s_path, "%s.%s.%ld%03ld.csv", prefix, base,
                 (long)ts.tv_sec, ts.tv_nsec / 1000000L);
    }
}

void nv2a_pbw_init(void)
{
    const char *v, *from;
    xbox_mem_view views[40];
    int n, i;

    if (nv2a_pbw >= 0)
        return;
    v = recomp_env(RENV_PB_WRITERS);
    if (!v) {
        nv2a_pbw = 0;
        return;
    }
    nv2a_pbw = 0;
    from = recomp_env(RENV_PB_WRITERS_FROM);
    s_from = from && *from ? (uint32_t)strtoul(from, NULL, 0) : 0;
    s_counting = s_from == 0;
    n = xbox_MemoryViews(views, 40);
    for (i = 0; i < n && s_nview < PBW_MAXVIEW; i++) {
        if (views[i].space != 1)
            continue;
        fprintf(stderr, "[PBW] view %p guest 0x%08X, %zu bytes\n",
                views[i].host, views[i].guest, views[i].size);
        s_view[s_nview] = (uint8_t *)views[i].host;
        s_view_size[s_nview] = views[i].size < PBW_WINDOW ? views[i].size : PBW_WINDOW;
        s_nview++;
    }
    syms_load();
    if (s_nsym)
        qsort(s_sym, s_nsym, sizeof *s_sym, sym_cmp);
    if (!s_nview || !s_nsym || !install()) {
        fprintf(stderr, "[PBW] pb_writers off: %d views, %zu recompiled functions"
                " in the symbol table\n", s_nview, s_nsym);
        return;
    }
    set_path(strcmp(v, "1") == 0 ? "pb_writers" : v);
    atexit(nv2a_pbw_report);
    nv2a_pbw = 1;
    fprintf(stderr, "[PBW] pb_writers: %zu recompiled functions, %d views of the"
            " contiguous window; counting from flip %u; report %s\n",
            s_nsym, s_nview, s_from, s_path);
}

void nv2a_pbw_header(uint32_t va, uint32_t subch, uint32_t method,
                     uint32_t count, int in_call)
{
    uint32_t off = va - XBOX_CONTIG_BASE, pg, w, kind;
    uint16_t s;
    int cls;

    if (off >= PBW_WINDOW)
        return;
    pg = off / PBW_PAGE;
    if (!in_call && !s_prot[pg]) {
        s_prot[pg] = 1;
        s_pages++;
        page_prot(pg, PROT_READ);
    }
    s = s_shadow[off / 4u];
    s_shadow[off / 4u] = (uint16_t)(s | 0x8000u);
    if (!s_counting)
        return;
    w = s & 0x7FFFu;
    kind = in_call ? PBW_INCALL : (s & 0x8000u) || w == PBW_UNTRACKED ? PBW_REREAD : PBW_FRESH;
    cls = nv2a_pbw_class(subch, method);
    s_cnt[w][cls][kind][0]++;
    s_cnt[w][cls][kind][1] += count;
}

void nv2a_pbw_flip(uint32_t flip)
{
    s_flip = flip;
    if (!s_counting && flip >= s_from)
        s_counting = 1;
    if (flip && flip % 60u == 0)
        nv2a_pbw_report();
}

void nv2a_pbw_report(void)
{
    static const char *const kind[PBW_NKIND] = { "fresh", "reread", "incall" };
    char tmp[1040];
    FILE *f;
    uint32_t w;
    int c, k, i;

    if (nv2a_pbw <= 0 || !s_path[0])
        return;
    snprintf(tmp, sizeof tmp, "%s.tmp", s_path);
    f = fopen(tmp, "w");
    if (!f)
        return;
    fprintf(f, "# pb_writers flip=%u from=%u faults=%llu helper=%llu host=%llu pages=%u\n",
            s_flip, s_from, (unsigned long long)s_faults,
            (unsigned long long)s_helper, (unsigned long long)s_hostw, s_pages);
    for (i = 0; i < PBW_HOSTPC; i++) {
        Dl_info di;
        if (!s_hostpc[i])
            continue;
        if (dladdr((void *)s_hostpc[i], &di) && di.dli_sname)
            fprintf(f, "# hostpc %s+0x%lx %llu\n", di.dli_sname,
                    (unsigned long)(s_hostpc[i] - (uintptr_t)di.dli_saddr),
                    (unsigned long long)s_hostpc_n[i]);
        else
            fprintf(f, "# hostpc %p %llu\n", (void *)s_hostpc[i],
                    (unsigned long long)s_hostpc_n[i]);
    }
    fprintf(f, "writer,kind,class,headers,words\n");
    for (w = 0; w < PBW_W + 2; w++) {
        uint32_t va;
        if (w >= 2 && !s_wva[w - 2])
            continue;
        va = writer_va(w);
        for (c = 0; c < PBW_NCLASS; c++)
            for (k = 0; k < PBW_NKIND; k++) {
                if (!s_cnt[w][c][k][0])
                    continue;
                if (w == PBW_UNTRACKED)
                    fprintf(f, "untracked,");
                else if (w == PBW_HOST)
                    fprintf(f, "host,");
                else
                    fprintf(f, "0x%08X,", va);
                fprintf(f, "%s,%s,%llu,%llu\n", kind[k], nv2a_pbw_class_name(c),
                        (unsigned long long)s_cnt[w][c][k][0],
                        (unsigned long long)s_cnt[w][c][k][1]);
            }
    }
    fclose(f);
    rename(tmp, s_path);
}

/* ---- tests ---- */
void nv2a_pbw_test_sym(uintptr_t host, size_t size, uint32_t va)
{
    sym_add(host, size, va);
}

int nv2a_pbw_test_start(void *const *views, int nviews, size_t size, const char *prefix)
{
    int i;
    for (i = 0; i < nviews && i < PBW_MAXVIEW; i++) {
        s_view[i] = (uint8_t *)views[i];
        s_view_size[i] = size;
    }
    s_nview = i;
    syms_load();
    if (s_nsym)
        qsort(s_sym, s_nsym, sizeof *s_sym, sym_cmp);
    if (!install())
        return 0;
    snprintf(s_path, sizeof s_path, "%s", prefix ? prefix : "");
    s_counting = 1;
    nv2a_pbw = 1;
    return 1;
}

uint32_t nv2a_pbw_test_writer(uint32_t off)
{
    return writer_va(s_shadow[off / 4u] & 0x7FFFu);
}

uint64_t nv2a_pbw_test_count(uint32_t writer, int cls, int kind, int what)
{
    uint32_t w;
    if (writer <= PBW_HOST)
        return s_cnt[writer][cls][kind][what];
    for (w = 0; w < PBW_W; w++)
        if (s_wva[w] == writer)
            return s_cnt[w + 2][cls][kind][what];
    return 0;
}

uint64_t nv2a_pbw_test_faults(void) { return s_faults; }

#else /* not Linux x86-64 */

void nv2a_pbw_init(void)
{
    if (nv2a_pbw >= 0)
        return;
    nv2a_pbw = 0;
    if (recomp_env(RENV_PB_WRITERS))
        fprintf(stderr, "[PBW] pb_writers: Linux x86-64 only\n");
}
void nv2a_pbw_header(uint32_t va, uint32_t subch, uint32_t method,
                     uint32_t count, int in_call)
{
    (void)va; (void)subch; (void)method; (void)count; (void)in_call;
}
void nv2a_pbw_flip(uint32_t flip) { (void)flip; }
void nv2a_pbw_report(void) {}
void nv2a_pbw_test_sym(uintptr_t host, size_t size, uint32_t va)
{
    (void)host; (void)size; (void)va;
}
int nv2a_pbw_test_start(void *const *views, int nviews, size_t size, const char *prefix)
{
    (void)views; (void)nviews; (void)size; (void)prefix;
    return 0;
}
uint32_t nv2a_pbw_test_writer(uint32_t off) { (void)off; return 0; }
uint64_t nv2a_pbw_test_count(uint32_t writer, int cls, int kind, int what)
{
    (void)writer; (void)cls; (void)kind; (void)what;
    return 0;
}
uint64_t nv2a_pbw_test_faults(void) { return 0; }

#endif

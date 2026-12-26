/*
 * Kernel memory and file bridges, through the path a title takes.
 *
 * Three bridges that were wrong in ways nothing caught:
 *
 *   NtFreeVirtualMemory (199)   passed a guest VA to the host as a PVOID * and
 *                               called VirtualFree on what it read there; it
 *                               failed every call (51,215 in 4 min in one title).
 *   MmFreeContiguousMemory (171) handed window addresses to the general heap,
 *                               which never matched them; the window was a
 *                               bump allocator and ran out at ~119 s.
 *   NtSetInformationFile (226)  had no FileRenameInformation, so a title that
 *                               writes x.tmp and renames it to x.dat could
 *                               never open x.dat.
 *
 * Each is driven by ordinal through recomp_lookup_kernel, as in
 * tests/kernel_bridge, but against a real guest window from
 * xbox_MemoryLayoutInit so the contiguous window at 0x80000000 exists.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

typedef void (*recomp_func_t)(void);
static void worker_returns(void);
static void worker_terminates(void);
/* Two guest "start routines" for the thread-object checks. */
recomp_func_t recomp_lookup(uint32_t va)
{
    return va == 0x00010000u ? worker_returns
         : va == 0x00020000u ? worker_terminates : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp, g_ecx;
extern ptrdiff_t g_xbox_mem_offset;
extern uint32_t xbox_HeapInUseBytes(void);

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

#define G32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define G16(va) (*(volatile uint16_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define G8(va)  (*(volatile uint8_t  *)((uintptr_t)(va) + g_xbox_mem_offset))
#define GP(va)  ((uint8_t *)((uintptr_t)(va) + g_xbox_mem_offset))

enum { ORD_MMALLOC = 165, ORD_MMALLOCEX = 166, ORD_MMFREE = 171,
       ORD_MMQUERYSIZE = 180, ORD_NTALLOC = 184, ORD_NTCLOSE = 187,
       ORD_NTCREATE = 190, ORD_NTFREE = 199, ORD_NTSETINFO = 226,
       ORD_KEWAIT = 159, ORD_NTDUP = 197, ORD_NTWAIT = 233, ORD_OBREF = 246,
       ORD_OBDEREF = 250, ORD_PSCREATE = 255, ORD_PSTERM = 258,
       ORD_NTWRITE = 236, ORD_NTQUERYINFO = 211, ORD_NTPROTECT = 204,
       ORD_MMPROTECT = 182 };
static const uint32_t ORDS[] = { ORD_MMALLOC, ORD_MMALLOCEX, ORD_MMFREE,
    ORD_MMQUERYSIZE, ORD_NTALLOC, ORD_NTCLOSE, ORD_NTCREATE, ORD_NTFREE,
    ORD_NTSETINFO, ORD_KEWAIT, ORD_NTDUP, ORD_NTWAIT, ORD_OBREF, ORD_OBDEREF,
    ORD_PSCREATE, ORD_PSTERM, ORD_NTWRITE, ORD_NTQUERYINFO, ORD_NTPROTECT, ORD_MMPROTECT };
#define NORDS (sizeof ORDS / sizeof ORDS[0])

static uint32_t g_thunks, g_stack, g_scratch;
static volatile int g_worker_go;

/* stdcall: return address, then the arguments. */
static uint32_t call(uint32_t ordinal, int argc, const uint32_t *argv)
{
    unsigned i;
    recomp_func_t fn = NULL;

    for (i = 0; i < NORDS; i++)
        if (ORDS[i] == ordinal)
            fn = recomp_lookup_kernel(G32(g_thunks + 4 * i));
    if (!fn) {
        printf("  ordinal %u did not resolve\n", ordinal);
        failures++;
        return 0xFFFFFFFFu;
    }
    G32(g_stack) = 0xBEEF0001u;
    for (i = 0; i < (unsigned)argc; i++)
        G32(g_stack + 4 + 4 * i) = argv[i];
    g_esp = g_stack;
    g_eax = 0xDEADBEEFu;
    fn();
    return g_eax;
}
#define CALL(ord, ...) call((ord), \
    (int)(sizeof((uint32_t[]){__VA_ARGS__}) / 4), (uint32_t[]){__VA_ARGS__})

static recomp_func_t lookup_ord(uint32_t ordinal)
{
    unsigned i;

    for (i = 0; i < NORDS; i++)
        if (ORDS[i] == ordinal)
            return recomp_lookup_kernel(G32(g_thunks + 4 * i));
    return NULL;
}

/* Runs on the worker's own thread and stack (g_esp is thread-local). */
static void worker_returns(void)
{
    g_eax = 7;
}

static void worker_terminates(void)
{
    recomp_func_t term = lookup_ord(ORD_PSTERM);

    while (!g_worker_go)
        usleep(1000);
    g_esp -= 8;
    G32(g_esp) = 0;              /* return address */
    G32(g_esp + 4) = 0x1234u;    /* ExitStatus */
    term();                      /* does not return */
}

static unsigned char *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    unsigned char *b;
    long len;

    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    rewind(f);
    b = malloc((size_t)len);
    if (b && fread(b, 1, (size_t)len, f) != (size_t)len) { free(b); b = NULL; }
    fclose(f);
    *n = (size_t)len;
    return b;
}

/* ---- NtAllocateVirtualMemory / NtFreeVirtualMemory -------------------- */
static void test_virtual_memory(void)
{
    char d[160];
    uint32_t pbase = g_scratch, psize = g_scratch + 4, base, st, i;
    int intact = 1, zeroed = 1;

    printf("NtFreeVirtualMemory\n");
    G32(pbase) = 0;
    G32(psize) = 0x10000;
    st = CALL(ORD_NTALLOC, pbase, 0, psize, 0x3000 /* RESERVE|COMMIT */, 4);
    base = G32(pbase);
    check(st == 0 && base, "allocate 64 KB", NULL);
    memset(GP(base), 0xAB, 0x10000);

    /* Decommit one page in the middle, unaligned base, as RtlHeap does. */
    G32(pbase) = base + 0x1010;
    G32(psize) = 0x10;
    st = CALL(ORD_NTFREE, pbase, psize, 0x4000 /* MEM_DECOMMIT */);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0, "MEM_DECOMMIT succeeds (guest pointers read as guest)", d);
    snprintf(d, sizeof d, "base 0x%08X size 0x%X", G32(pbase), G32(psize));
    check(G32(pbase) == base + 0x1000 && G32(psize) == 0x1000,
          "rounded base and size written back to the guest", d);
    for (i = 0; i < 0x1000; i++) zeroed &= GP(base + 0x1000)[i] == 0;
    intact = GP(base + 0xFFF)[0] == 0xAB && GP(base + 0x2000)[0] == 0xAB;
    check(zeroed, "decommitted page reads back as zero", NULL);
    check(intact, "neighbouring pages untouched", NULL);

    /* Release: size must be 0; the whole block goes back to the heap. */
    G32(pbase) = base;
    G32(psize) = 0x1000;
    st = CALL(ORD_NTFREE, pbase, psize, 0x8000);
    check(st != 0, "MEM_RELEASE with a nonzero size is refused", NULL);
    G32(psize) = 0;
    st = CALL(ORD_NTFREE, pbase, psize, 0x8000 /* MEM_RELEASE */);
    snprintf(d, sizeof d, "status 0x%08X size 0x%X", st, G32(psize));
    check(st == 0 && G32(psize) == 0x10000, "MEM_RELEASE frees the region", d);
    G32(pbase) = 0;
    G32(psize) = 0x10000;
    CALL(ORD_NTALLOC, pbase, 0, psize, 0x3000, 4);
    snprintf(d, sizeof d, "got 0x%08X, released 0x%08X", G32(pbase), base);
    check(G32(pbase) == base, "released region is reused", d);

    /* A second release of the same region: NT says
     * STATUS_MEMORY_NOT_ALLOCATED, and this used to say success. */
    G32(pbase) = base;
    G32(psize) = 0;
    st = CALL(ORD_NTFREE, pbase, psize, 0x8000);
    check(st == 0, "release the reused region", NULL);
    G32(pbase) = base;
    G32(psize) = 0;
    st = CALL(ORD_NTFREE, pbase, psize, 0x8000);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0xC00000A0u, "a second MEM_RELEASE is MEMORY_NOT_ALLOCATED", d);
    check(G32(pbase) == base && G32(psize) == 0,
          "and writes nothing back", NULL);
    /* Heap space never handed out (well above the bump pointer). */
    G32(pbase) = 0x03F00000u;
    G32(psize) = 0;
    st = CALL(ORD_NTFREE, pbase, psize, 0x8000);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0xC00000A0u, "MEM_RELEASE of heap never handed out is refused", d);

    G32(pbase) = 0x00001000;
    G32(psize) = 0;
    st = CALL(ORD_NTFREE, pbase, psize, 0x8000);
    check(st == 0xC00000A0u, "free below the heap is refused, not zeroed", NULL);

    /* Kernel-chosen regions take whole 64 KB granules (L372): two 68 KB
     * reserves never share one, and each is told its page-rounded size. */
    {
        uint32_t a, b;
        G32(pbase) = 0;
        G32(psize) = 0x11000 - 0x10;        /* 68 KB less a little */
        st = CALL(ORD_NTALLOC, pbase, 0, psize, 0x3000, 4);
        a = G32(pbase);
        snprintf(d, sizeof d, "status 0x%08X size 0x%X", st, G32(psize));
        check(st == 0 && G32(psize) == 0x11000, "a 68 KB region reports its page-rounded size", d);
        G32(pbase) = 0;
        G32(psize) = 0x11000;
        st = CALL(ORD_NTALLOC, pbase, 0, psize, 0x3000, 4);
        b = G32(pbase);
        snprintf(d, sizeof d, "0x%08X and 0x%08X", a, b);
        check(st == 0 && a && b && !(a & 0xFFFF) && !(b & 0xFFFF)
                  && (a >> 16) != ((b + 0x10FFF) >> 16) && (b >> 16) != ((a + 0x10FFF) >> 16)
                  && (a + 0x20000 <= b || b + 0x20000 <= a),
              "two 68 KB regions never share a 64 KB granule", d);
        G32(pbase) = a; G32(psize) = 0; CALL(ORD_NTFREE, pbase, psize, 0x8000);
        G32(pbase) = b; G32(psize) = 0; CALL(ORD_NTFREE, pbase, psize, 0x8000);
    }
}

/* ---- protection a title left on heap pages ----------------------------- */
static uint32_t nt_alloc(uint32_t at, uint32_t size, uint32_t type, uint32_t prot)
{
    G32(g_scratch) = at;
    G32(g_scratch + 4) = size;
    return CALL(ORD_NTALLOC, g_scratch, 0, g_scratch + 4, type, prot) ? 0 : G32(g_scratch);
}

static uint32_t nt_free(uint32_t at, uint32_t size, uint32_t type)
{
    G32(g_scratch) = at;
    G32(g_scratch + 4) = size;
    return CALL(ORD_NTFREE, g_scratch, g_scratch + 4, type);
}

static uint32_t nt_protect(uint32_t at, uint32_t size, uint32_t prot)
{
    G32(g_scratch) = at;
    G32(g_scratch + 4) = size;
    return CALL(ORD_NTPROTECT, g_scratch, g_scratch + 4, prot, g_scratch + 8);
}

/* 1 when the host lets this page be written: the kernel copies into it. */
static int writable(uint32_t va)
{
    int p[2], ok;
    char c = 0x5A;

    if (pipe(p) != 0 || write(p[1], &c, 1) != 1)
        exit(2);
    ok = read(p[0], GP(va), 1) == 1;
    close(p[0]);
    close(p[1]);
    return ok;
}

/* Without the fix the runtime itself faults here, and the test with it. */
static void test_protected_heap(void)
{
    char d[160];
    uint32_t a, b, i, zeroed = 1;

    printf("heap pages a title protected\n");
    a = nt_alloc(0, 0x10000, 0x3000, 4);
    memset(GP(a), 0xAB, 0x10000);
    check(nt_protect(a, 0x10000, 0x02) == 0 && !writable(a + 0x8000),
          "NtProtectVirtualMemory makes the block read-only", NULL);
    nt_free(a, 0, 0x8000);
    b = nt_alloc(0, 0x10000, 0x3000, 4);
    snprintf(d, sizeof d, "0x%08X, was 0x%08X", b, a);
    check(b == a && writable(b) && writable(b + 0xF000),
          "freed and allocated again, it is writable", d);

    nt_protect(b + 0x2000, 0x1000, 0x01);
    check(!writable(b + 0x2000), "one page no-access", NULL);
    check(nt_free(b + 0x1000, 0x3000, 0x4000) == 0, "decommit over it", NULL);
    for (i = 0x1000; i < 0x4000; i++) zeroed &= G8(b + i) == 0;
    check(zeroed && writable(b + 0x2000), "is zeroed", NULL);

    CALL(ORD_MMPROTECT, b + 0x4000, 0x2000, 0x02);
    check(!writable(b + 0x5000), "MmSetAddressProtect read-only", NULL);
    check(nt_alloc(b + 0x4000, 0x1000, 0x1000 /* COMMIT */, 4) == b + 0x4000
              && writable(b + 0x4000), "a read/write commit makes it writable", NULL);
    check(!writable(b + 0x5000), "and not the page after it", NULL);
    check(nt_alloc(b + 0x5000, 0x1000, 0x1000, 2) && !writable(b + 0x5000),
          "a read-only commit leaves it read-only", NULL);
    check(nt_alloc(b + 0x8000, 0x1000, 0x1000, 2) && writable(b + 0x8000),
          "a page never protected keeps its access whatever the commit asks", NULL);
    CALL(ORD_MMPROTECT, b + 0x5000, 0x1000, 4);
    check(writable(b + 0x5000), "MmSetAddressProtect read/write gives it back", NULL);
    nt_free(b, 0, 0x8000);
}

/* ---- contiguous arena -------------------------------------------------- */
/* A range exactly one block wide names the pages (XPhysicalAlloc at an
 * address). */
static void test_pinned(void)
{
    char d[160];
    uint32_t a, b, c, phys, i, same = 1, zeroed = 1, used;

    printf("pinned contiguous blocks\n");
    a = CALL(ORD_MMALLOC, 0x20000);
    phys = a - XBOX_CONTIG_BASE;
    memset(GP(a), 0xAB, 0x20000);
    b = CALL(ORD_MMALLOCEX, 0x10000, phys, phys + 0xFFFF, 0, 4);
    for (i = 0; i < 0x20000; i++) same &= GP(a)[i] == 0xAB;
    snprintf(d, sizeof d, "got 0x%08X", b);
    check(b == 0, "a pin over a live block is refused", d);
    check(same, "and leaves its data alone", NULL);

    used = xbox_ContiguousInUseBytes();
    b = CALL(ORD_MMALLOCEX, 0x10000, 0x03FFF000, 0x03FFF000 + 0xFFFF, 0, 4);
    check(b == 0 && xbox_ContiguousInUseBytes() == used,
          "a pin past the end of the window is refused", NULL);

    /* Free pages, dirtied by their last owner. */
    b = CALL(ORD_MMALLOCEX, 0x10000, 0x02000000, 0x0200FFFF, 0, 4);
    check(b == XBOX_CONTIG_BASE + 0x02000000u, "a pin on free pages gets its address", NULL);
    if (b) memset(GP(b), 0xCD, 0x10000);
    CALL(ORD_MMFREE, b);
    c = CALL(ORD_MMALLOCEX, 0x10000, 0x02000000, 0x0200FFFF, 0, 4);
    for (i = 0; c && i < 0x10000; i++) zeroed &= GP(c)[i] == 0;
    check(c == b && zeroed, "freed, the same pin works again, zeroed", NULL);

    /* A page to spare: the first place is taken, the second is not. */
    b = CALL(ORD_MMALLOCEX, 0x10000, 0x0200F000, 0x0201FFFF, 0, 4);
    snprintf(d, sizeof d, "got 0x%08X", b);
    check(b == XBOX_CONTIG_BASE + 0x02010000u,
          "a range a page wider falls back to its other place", d);
    CALL(ORD_MMFREE, b);

    recomp_env_set(RENV_CONTIG_PIN_SHARED, "1");
    b = CALL(ORD_MMALLOCEX, 0x10000, phys, phys + 0xFFFF, 0, 4);
    check(b == a, "contig_pin_shared=1 shares the pages, as before", NULL);
    recomp_env_set(RENV_CONTIG_PIN_SHARED, NULL);
    CALL(ORD_MMFREE, c);
    CALL(ORD_MMFREE, a);
}

static void test_contiguous(void)
{
    char d[160];
    uint32_t a, b, c, e, big, i, ok = 1;

    printf("contiguous arena\n");
    a = CALL(ORD_MMALLOC, 0x2000);
    b = CALL(ORD_MMALLOC, 0x1000);
    snprintf(d, sizeof d, "a=0x%08X b=0x%08X", a, b);
    check(a >= XBOX_CONTIG_BASE && b >= XBOX_CONTIG_BASE && a != b,
          "allocations come from the window", d);
    snprintf(d, sizeof d, "got %u", CALL(ORD_MMQUERYSIZE, a));
    check(CALL(ORD_MMQUERYSIZE, a) == 0x2000,
          "MmQueryAllocationSize answers for a contiguous block", d);
    check(CALL(ORD_MMQUERYSIZE, a + 0x1800) == 0x800,
          "MmQueryAllocationSize on an interior address", NULL);
    CALL(ORD_MMFREE, a);
    check(CALL(ORD_MMQUERYSIZE, a) == 0, "freed block reports size 0", NULL);
    c = CALL(ORD_MMALLOC, 0x1000);
    snprintf(d, sizeof d, "c=0x%08X a=0x%08X", c, a);
    check(c == a, "freed pages are reused", d);

    /* MmAllocateContiguousMemoryEx: range and alignment honoured. */
    e = CALL(ORD_MMALLOCEX, 0x3000, 0x01000000, 0x01FFFFFF, 0x10000, 4);
    snprintf(d, sizeof d, "e=0x%08X", e);
    check(e && (e - XBOX_CONTIG_BASE) >= 0x01000000
            && (e - XBOX_CONTIG_BASE) + 0x3000 - 1 <= 0x01FFFFFF
            && (e & 0xFFFF) == 0,
          "Ex honours lowest/highest and alignment", d);
    check(CALL(ORD_MMALLOCEX, 0x1000, 0x5000000, 0x4000000, 0, 4) == 0,
          "Ex with highest < lowest fails", NULL);
    CALL(ORD_MMFREE, e);
    CALL(ORD_MMFREE, b);
    CALL(ORD_MMFREE, c);

    /* Churn: 40 MB allocated and freed eight times would exhaust a bump
     * allocator over a 64 MB window on the second pass. */
    for (i = 0; i < 8 && ok; i++) {
        big = CALL(ORD_MMALLOC, 40u << 20);
        ok = big != 0;
        if (ok) CALL(ORD_MMFREE, big);
    }
    check(ok, "allocate/free 40 MB eight times without exhausting", NULL);
    snprintf(d, sizeof d, "%u bytes still in use",
             xbox_ContiguousInUseBytes());
    check(xbox_ContiguousInUseBytes() == 0, "everything freed is released", d);
}

/* ---- FileRenameInformation -------------------------------------------- */
static uint32_t put_str(uint32_t at, const char *s)
{
    /* ANSI_STRING at `at`, text right after it. */
    uint16_t n = (uint16_t)strlen(s);
    memcpy(GP(at + 8), s, n + 1);
    G16(at) = n;
    G16(at + 2) = (uint16_t)(n + 1);
    G32(at + 4) = at + 8;
    return at;
}

static uint32_t create(const char *path)
{
    uint32_t oa = g_scratch + 0x100, str = g_scratch + 0x200;
    uint32_t ph = g_scratch + 0x10, ios = g_scratch + 0x18, st;

    put_str(str, path);
    G32(oa) = 0; G32(oa + 4) = str; G32(oa + 8) = 0x40;
    st = CALL(ORD_NTCREATE, ph, 0xC0110000u /* R|W|DELETE|SYNC */, oa, ios, 0,
              0x80, 0, 5 /* OVERWRITE_IF */, 0x60);
    return st ? 0 : G32(ph);
}

static uint32_t rename_to(uint32_t h, const char *name, int replace)
{
    uint32_t info = g_scratch + 0x400, ios = g_scratch + 0x18;
    uint16_t n = (uint16_t)strlen(name);

    memset(GP(info), 0, 16);
    G8(info) = (uint8_t)replace;
    G32(info + 4) = 0;
    G16(info + 8) = n;
    G16(info + 10) = (uint16_t)(n + 1);
    G32(info + 12) = info + 16;
    memcpy(GP(info + 16), name, n + 1);
    return CALL(ORD_NTSETINFO, h, ios, info, 16, 10);
}

static int exists(const char *dir, const char *name)
{
    char p[512];
    struct stat st;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return stat(p, &st) == 0;
}

static void test_rename(const char *cache)
{
    char d[160];
    uint32_t h, h2, st;

    printf("NtSetInformationFile(FileRenameInformation)\n");
    h = create("z:\\a.tmp");
    check(h != 0 && exists(cache, "a.tmp"), "create z:\\a.tmp", NULL);
    st = rename_to(h, "z:\\a.dat", 0);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0, "rename to a full path succeeds", d);
    check(exists(cache, "a.dat") && !exists(cache, "a.tmp"),
          "a.tmp became a.dat on the host", NULL);
    CALL(ORD_NTCLOSE, h);

    h2 = create("z:\\b.tmp");
    st = rename_to(h2, "z:\\a.dat", 0);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0xC0000035u, "existing target without ReplaceIfExists collides", d);
    st = rename_to(h2, "z:\\a.dat", 1);
    check(st == 0 && !exists(cache, "b.tmp"), "ReplaceIfExists replaces", NULL);
    st = rename_to(h2, "c.dat", 0);
    check(st == 0 && exists(cache, "c.dat") && !exists(cache, "a.dat"),
          "bare name renames within the same directory", NULL);
    CALL(ORD_NTCLOSE, h2);
}

/* ---- FATX overwrite: regrowing after an overwrite keeps the data ------ */
static uint32_t set_eof(uint32_t h, uint32_t size)
{
    uint32_t info = g_scratch + 0x400, ios = g_scratch + 0x18;
    G32(info) = size; G32(info + 4) = 0;
    return CALL(ORD_NTSETINFO, h, ios, info, 8, 20 /* EndOfFile */);
}

static long host_file(const char *dir, const char *name, unsigned char *buf,
                      size_t cap)
{
    char p[512];
    FILE *f;
    long n;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    f = fopen(p, "rb");
    if (!f) return -1;
    n = (long)fread(buf, 1, cap, f);
    fclose(f);
    return n;
}

static void test_overwrite(const char *cache)
{
    unsigned char got[2048];
    uint32_t h, i, buf = g_scratch + 0x800, ios = g_scratch + 0x18;
    long n;
    int same = 1;

    printf("FATX overwrite (the texture-cache copy)\n");
    for (i = 0; i < 1024; i++) G8(buf + i) = (uint8_t)(i * 7 + 1);
    h = create("z:\\o.tmp");
    set_eof(h, 1024);
    CALL(ORD_NTWRITE, h, 0, 0, 0, ios, buf, 1024, 0);
    CALL(ORD_NTCLOSE, h);

    /* second CREATE_ALWAYS, then trim to the true size; XAPI SetEndOfFile
     * queries the position first */
    h = create("z:\\o.tmp");
    CALL(ORD_NTQUERYINFO, h, ios, g_scratch + 0x400, 8, 14 /* Position */);
    set_eof(h, 700);
    CALL(ORD_NTCLOSE, h);
    n = host_file(cache, "o.tmp", got, sizeof got);
    for (i = 0; n == 700 && i < 700; i++)
        if (got[i] != (unsigned char)(i * 7 + 1)) same = 0;
    check(n == 700, "overwrite + end-of-file trims to 700 bytes", NULL);
    check(n == 700 && same, "the bytes below the new end survive", NULL);

    /* an overwrite followed by a write is a plain truncate */
    h = create("z:\\o.tmp");
    CALL(ORD_NTWRITE, h, 0, 0, 0, ios, buf, 4, 0);
    CALL(ORD_NTCLOSE, h);
    check(host_file(cache, "o.tmp", got, sizeof got) == 4,
          "overwrite + 4-byte write leaves 4 bytes", NULL);

    /* an overwrite that is just closed leaves an empty file */
    h = create("z:\\o.tmp");
    CALL(ORD_NTCLOSE, h);
    check(host_file(cache, "o.tmp", got, sizeof got) == 0,
          "overwrite + close leaves 0 bytes", NULL);
}

/* ---- thread handles lead to guest thread objects -------------------- */
static uint32_t spawn(uint32_t routine, uint32_t handle_va)
{
    G32(handle_va) = 0;
    /* ThreadHandle, ExtraSize, KStack, Tls, ThreadId, ctx1, ctx2,
     * CreateSuspended, DebugStack, StartRoutine */
    CALL(ORD_PSCREATE, handle_va, 0, 0, 0, 0, 0, 0, 0, 0, routine);
    return G32(handle_va);
}

static uint32_t obref(uint32_t h)
{
    G32(g_scratch + 0x200) = 0xCCCCCCCCu;
    CALL(ORD_OBREF, h, 0, g_scratch + 0x200);
    return G32(g_scratch + 0x200);
}

static void obderef(uint32_t obj)
{
    recomp_func_t fn = lookup_ord(ORD_OBDEREF);

    g_ecx = obj;
    if (fn) fn();
}

static void test_threads(void)
{
    char d[160];
    uint32_t h, h2, dup, obj, obj2, st, zero = g_scratch + 0x300;

    printf("Thread objects\n");
    xbox_SetThreadMode(XBOX_THREAD_MODE_SPAWN);
    G32(zero) = 0; G32(zero + 4) = 0;   /* a zero relative timeout */

    h = spawn(0x00020000u, g_scratch + 0x100);
    check(h != 0, "PsCreateSystemThreadEx writes a handle", NULL);
    obj = obref(h);
    snprintf(d, sizeof d, "object 0x%08X", obj);
    check(obj != 0 && obj != 0xCCCCCCCCu && G8(obj) == 6,
          "ObReferenceObjectByHandle returns a guest thread object", d);
    check(obj && G32(obj + 4) == 0 && G32(obj + 0x120) == 0x103,
          "a running thread is not signalled (STILL_ACTIVE)", NULL);
    st = CALL(ORD_NTWAIT, h, 0, zero);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0x102, "NtWaitForSingleObject times out while it runs", d);

    g_worker_go = 1;
    st = CALL(ORD_NTWAIT, h, 0, 0);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0, "NtWaitForSingleObject returns once it terminates", d);
    st = CALL(ORD_KEWAIT, obj, 0, 0, 0, 0);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0, "KeWaitForSingleObject on the object is satisfied", d);
    snprintf(d, sizeof d, "signal %u exit 0x%08X", G32(obj + 4), G32(obj + 0x120));
    check(G32(obj + 4) == 1 && G32(obj + 0x120) == 0x1234u,
          "PsTerminateSystemThread sets SignalState and ExitStatus", d);
    obderef(obj);
    CALL(ORD_NTCLOSE, h);

    h2 = spawn(0x00010000u, g_scratch + 0x104);
    G32(g_scratch + 0x108) = 0;
    CALL(ORD_NTDUP, h2, g_scratch + 0x108, 2);
    dup = G32(g_scratch + 0x108);
    st = CALL(ORD_NTWAIT, h2, 0, 0);
    check(st == 0, "a worker that returns can be waited on", NULL);
    obj2 = obref(dup);
    snprintf(d, sizeof d, "object 0x%08X signal %u exit 0x%08X", obj2,
             obj2 ? G32(obj2 + 4) : 0, obj2 ? G32(obj2 + 0x120) : 0);
    check(obj2 && obj2 != 0xCCCCCCCCu && G32(obj2 + 4) == 1 &&
          G32(obj2 + 0x120) == 0,
          "returning signals it with STATUS_SUCCESS (via a duplicate)", d);
    obderef(obj2);
    snprintf(d, sizeof d, "source 0x%08X duplicate 0x%08X", h2, dup);
    check(dup != 0 && dup != h2, "NtDuplicateObject gives a new token", d);
    CALL(ORD_NTCLOSE, h2);
    st = CALL(ORD_NTWAIT, dup, 0, 0);
    snprintf(d, sizeof d, "status 0x%08X", st);
    check(st == 0, "the duplicate outlives the first handle", d);
    obj2 = obref(dup);
    check(obj2 && obj2 != 0xCCCCCCCCu && G8(obj2) == 6,
          "the duplicate still leads to the thread object", NULL);
    obderef(obj2);
    CALL(ORD_NTCLOSE, dup);

    obj = obref(0xFFFFFFFEu);
    check(obj && obj != 0xCCCCCCCCu && G8(obj) == 6 && G32(obj + 4) == 0,
          "NtCurrentThread has an unsignalled object", NULL);
    obderef(obj);
}

/* ---- a worker's TIB goes back to the heap ------------------------------ */
static void run_workers(int n)
{
    int i;

    for (i = 0; i < n; i++) {
        uint32_t h = spawn(i & 1 ? 0x00020000u : 0x00010000u, g_scratch + 0x100);
        CALL(ORD_NTWAIT, h, 0, 0);
        CALL(ORD_NTCLOSE, h);
    }
}

static void test_worker_memory(void)
{
    char d[160];
    uint32_t used, big, after, again;

    printf("memory of ended workers\n");
    g_worker_go = 1;
    run_workers(10);
    used = xbox_HeapInUseBytes();
    run_workers(1000);
    after = xbox_HeapInUseBytes();
    snprintf(d, sizeof d, "%u bytes, then %u", used, after);
    check(after == used, "a thousand workers leave the heap as ten did", d);

    big = xbox_HeapAlloc(4u << 20, 4096);
    xbox_HeapAlloc(0x1000, 4096);            /* keeps it apart from the rest */
    xbox_HeapFree(big);
    run_workers(20);
    again = xbox_HeapAlloc(4u << 20, 4096);
    snprintf(d, sizeof d, "0x%08X, then 0x%08X", big, again);
    check(big && again == big, "and a big freed block can be had again", d);
    xbox_HeapFree(again);
}

int main(int argc, char **argv)
{
    char tmpl[] = "/tmp/kmembridgeXXXXXX", cache[256], cmd[300];
    size_t n = 0;
    unsigned char *xbe;
    unsigned i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!mkdtemp(tmpl)) return 2;
    setenv("XDG_DATA_HOME", tmpl, 1);
    snprintf(cache, sizeof cache, "%s/xboxrecomp/Cache", tmpl);
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", cache);
    if (system(cmd) != 0) return 2;

    xbe = load(argc > 1 ? argv[1] : "tools/conformance/test.xbe", &n);
    if (!xbe || !xbox_MemoryLayoutInit(xbe, n)) {
        printf("cannot map guest memory (run tools/conformance/mkxbe.py)\n");
        return 2;
    }

    g_thunks  = xbox_HeapAlloc(0x1000, 4096);
    g_stack   = xbox_HeapAlloc(0x1000, 4096);
    g_scratch = xbox_HeapAlloc(0x1000, 4096);
    for (i = 0; i < NORDS; i++)
        G32(g_thunks + 4 * i) = 0x80000000u | ORDS[i];
    G32(g_thunks + 4 * NORDS) = 0;
    xbox_kernel_set_thunk_address(g_thunks, NORDS + 1);
    xbox_kernel_bridge_init();

    test_virtual_memory();
    test_protected_heap();
    test_contiguous();
    test_pinned();
    test_rename(cache);
    test_overwrite(cache);
    test_threads();
    test_worker_memory();

    snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmpl);
    (void)system(cmd);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

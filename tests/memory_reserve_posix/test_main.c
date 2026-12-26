/*
 * NtAllocate / NtFree / NtQueryVirtualMemory above RAM, by ordinal as a title
 * calls them, against a real guest window.
 *
 *   table       xbox_SetMapSize(128 MB) and xbox_SetReservationTable(1)
 *   trace <MB>  that map (64: none asked for) without the table: prints every
 *               answer, for comparison with what the tree before it printed
 *   lock        that map without the table: a commit above RAM while a stopped
 *               thread holds the heap lock (the table's notice must not wait)
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;
/* Weak, so that this builds on the tree before the table too. */
extern void xbox_SetReservationTable(int on) __attribute__((weak));

#define G32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define G8(va)  (*(volatile uint8_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define MB 0x100000u
enum { ALLOC = 184, FREE = 199, QUERY = 217 };
enum { COMMIT = 0x1000, RESERVE = 0x2000, DECOMMIT = 0x4000, RELEASE = 0x8000 };
#define ST_CONFLICT 0xC0000018u

static const uint32_t ORDS[] = { ALLOC, FREE, QUERY };
static uint32_t g_thunks, g_stack, g_arg, g_mbi;
static uint32_t base, size;             /* the last call's in/out pair */
static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) {
        printf("    base 0x%08X size 0x%X\n", base, size);
        failures++;
    }
}

static uint32_t call(uint32_t ord, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e)
{
    int i;

    G32(g_stack) = 0xBEEF0001u;
    G32(g_stack + 4) = a; G32(g_stack + 8) = b; G32(g_stack + 12) = c;
    G32(g_stack + 16) = d; G32(g_stack + 20) = e;
    g_esp = g_stack;
    for (i = 0; ORDS[i] != ord;) i++;
    recomp_lookup_kernel(G32(g_thunks + 4 * i))();
    return g_eax;
}
static uint32_t prot = 4;
static uint32_t nt_alloc(uint32_t b, uint32_t s, uint32_t type)
{
    uint32_t st;
    G32(g_arg) = b; G32(g_arg + 4) = s;
    st = call(ALLOC, g_arg, 0, g_arg + 4, type, prot);
    base = G32(g_arg); size = G32(g_arg + 4);
    return st;
}
static uint32_t nt_free(uint32_t b, uint32_t s, uint32_t type)
{
    uint32_t st;
    G32(g_arg) = b; G32(g_arg + 4) = s;
    st = call(FREE, g_arg, g_arg + 4, type, 0, 0);
    base = G32(g_arg); size = G32(g_arg + 4);
    return st;
}
static uint32_t nt_query(uint32_t va)
{
    memset((void *)&G8(g_mbi), 0xEE, 28);
    return call(QUERY, va, g_mbi, 0, 0, 0);
}
#define M(i) G32(g_mbi + 4 * (i))       /* 1 AllocationBase 3 RegionSize 4 State */
static int mbi(uint32_t va, uint32_t ab, uint32_t region, uint32_t state)
{
    if (nt_query(va) || M(0) != (va & ~0xFFFu) || M(1) != ab || M(3) != region || M(4) != state) {
        printf("    query 0x%08X: 0x%08X base 0x%08X size 0x%X state 0x%X\n", va, g_eax, M(1), M(3), M(4));
        return 0;
    }
    return 1;
}

static void test_table(void)
{
    const uint32_t R = 64 * MB, TOP = 128 * MB;
    uint32_t b, c, h;

    check(mbi(R, 0, 64 * MB, 0x10000), "above RAM: one free run to the end of the map");
    nt_alloc(R, 0x1000, RESERVE);
    b = xbox_ReserveAlloc(4096, 4096);
    check(b >= R + 0x10000 && mbi(b, b, 0x1000, 0x2000) && nt_alloc(b, 0x1000, RESERVE) == ST_CONFLICT,
          "xbox_ReserveAlloc places through the table");
    check(!xbox_ReserveAlloc(4096, 0x20000), "and refuses an alignment the table does not keep");
    nt_free(R, 0, RELEASE); nt_free(b, 0, RELEASE);
    check(nt_alloc(0x05001000, 0x1800, RESERVE) == 0 && base == 0x05000000 && size == 0x3000,
          "a reserve at an address is granted there, rounded as NT rounds");
    check(nt_alloc(0x05000000, 0x1000, RESERVE) == ST_CONFLICT, "the same address again conflicts");
    check(nt_alloc(0x04FF0000, 0x11000, RESERVE) == ST_CONFLICT, "so does one that runs into it");
    check(mbi(R, 0, 16 * MB, 0x10000), "the free run below it ends at it");
    check(mbi(0x05001234, 0x05000000, 0x2000, 0x2000), "reserved pages read as reserved");
    G8(0x05001000) = 0x5A;
    check(nt_alloc(0x05001010, 0x10, COMMIT) == 0 && base == 0x05001000 && size == 0x1000,
          "commit of one page inside it");
    check(G8(0x05001000) == 0, "a committed page starts as zeros");
    check(mbi(0x05000000, 0x05000000, 0x1000, 0x2000) && mbi(0x05001000, 0x05000000, 0x1000, 0x1000)
          && mbi(0x05002000, 0x05000000, 0x1000, 0x2000), "the query splits at the committed page");
    G8(0x05001000) = 0x77;
    check(nt_alloc(0x05001000, 0x1000, COMMIT) == 0 && G8(0x05001000) == 0x77,
          "committing it again keeps its contents");
    check(nt_alloc(0x05002000, 0x2000, COMMIT) == ST_CONFLICT, "a commit past the reservation's end fails");
    check(nt_alloc(0x06000000, 0x1000, COMMIT) == ST_CONFLICT, "a commit in free space fails");
    G8(0x01000000 + 0) = 0x11;
    G8(0x05001000) = 0x22;
    check(G8(0x01000000) == 0x11 && G8(0x01001000) != 0x22, "its pages are not RAM's");
    check(nt_free(0x05001000, 0x1000, DECOMMIT) == 0 && mbi(0x05000000, 0x05000000, 0x3000, 0x2000),
          "decommit turns it back to reserved");
    check(nt_alloc(0x05001000, 0x1000, COMMIT) == 0 && G8(0x05001000) == 0, "and a new commit is zeros");
    check(nt_free(0x05000000, 0x4000, DECOMMIT) == 0xC000001Au, "decommit past the end is refused");
    check(nt_free(0x05001000, 0, RELEASE) == 0xC000009Fu, "release off the base is refused");
    check(nt_free(0x05000000, 0, RELEASE) == 0 && size == 0x3000, "release");
    check(nt_free(0x05000000, 0, RELEASE) == 0xC00000A0u, "a second release: not allocated");
    check(mbi(R, 0, 64 * MB, 0x10000), "the free runs are one again");
    check(nt_alloc(0x05001000, 0x1000, RESERVE | COMMIT) == 0 && base == 0x05000000
          && mbi(base, base, 0x2000, 0x1000), "reserve and commit at once commits all it returns");
    nt_free(base, 0, RELEASE);
    prot = 1;
    nt_alloc(0x05000000, 0x2000, RESERVE);
    prot = 4; nt_alloc(0x05000000, 0x1000, COMMIT);
    prot = 2; nt_alloc(0x05001000, 0x1000, COMMIT);
    prot = 4;
    check(mbi(0x05000000, 0x05000000, 0x1000, 0x1000) && M(2) == 1 && M(5) == 4
          && mbi(0x05001000, 0x05000000, 0x1000, 0x1000) && M(5) == 2, "each page reports its commit's protection");
    nt_free(0x05000000, 0, RELEASE);

    /* A 6 MB run, and above it a 2 MB one: first fit would take the 6. */
    check(!nt_alloc(0x06000000, 4 * MB, RESERVE) && !nt_alloc(0x06A00000, 4 * MB, RESERVE)
          && !nt_alloc(0x06E00000, 2 * MB, RESERVE) && !nt_alloc(0x07000000, 16 * MB, RESERVE),
          "four reservations, one run of 6 MB between them");
    check(!nt_free(0x06E00000, 0, RELEASE), "release a 2 MB one above it");
    check(nt_alloc(0, 90 * MB, RESERVE) == 0xC0000017u, "too big for any run: refused, never cut down");
    /* Fill the heap's RAM so that small reserves go to the table. */
    while (!nt_alloc(0, 1 * MB, RESERVE | COMMIT) && base < 67 * MB) {}
    check(nt_query(R) == 0 && M(4) == 0x1000 && M(1) <= R && M(1) + MB > R - 1 && M(3) <= MB,
          "the heap grows on above RAM; its blocks read as allocations");
    h = R + M(3);
    {
        uint32_t f = h;                      /* the block after it: freed, its neighbour not */
        check(!nt_query(f + MB) && M(1) == f + MB && !nt_free(f, 0, RELEASE)
              && !nt_query(f) && M(3) == MB && !nt_query(f + MB) && M(1) == f + MB,
              "a freed heap block's region stops at the next live one");
        nt_alloc(0, 1 * MB, RESERVE | COMMIT);
    }
    check(nt_alloc(0x06000000 - 1 * MB, 1 * MB, RESERVE) == 0, "one just under the first");
    for (c = 0; !nt_alloc(0, 1 * MB, RESERVE | COMMIT);) c = base + size;
    check(c && c <= 0x05F00000, "the heap stops at the lowest reservation");
    nt_alloc(0x05F00000, 0x1000, COMMIT);
    G8(0x05F00000) = 0x33; G8(c - 1) = 0x44;
    check(nt_free(c - 0x1000, 0x05F00000 - c + 0x2000, DECOMMIT) == 0xC000001Au
          && G8(0x05F00000) == 0x33 && G8(c - 1) == 0x44 && mbi(0x05F00000, 0x05F00000, 0x1000, 0x1000),
          "a decommit from the heap into a reservation is refused whole");
    check(nt_free(c - 0x1000, 0x1000, DECOMMIT) == 0 && G8(c - 1) == 0, "one that stops at the heap's end is not");
    if (c < 0x05F00000) { nt_alloc(0, 0x05F00000 - c, RESERVE | COMMIT); c = base + size; }
    check(c == 0x05F00000, "a heap block that ends where the reservation starts");
    check(nt_free(c - 0xFFF, 0, DECOMMIT) == 0 && base == c - 0x1000 && size == 0x1000 && G8(0x05F00000) == 0x33,
          "a decommit of the rest of it, off a page boundary, stops there too");
    check(nt_alloc(c - 0x1000, 0x3000, COMMIT) == ST_CONFLICT && mbi(0x05F01000, 0x05F00000, 0xFF000, 0x2000),
          "a commit from the heap into the reservation is refused");
    check(nt_alloc(0, 1 * MB, RESERVE) == 0 && base == 0x06E00000, "the smallest run that fits is used again");
    check(nt_alloc(0, 1 * MB, RESERVE) == 0 && base == 0x06F00000, "then the rest of it");
    check(nt_free(0x06E00000, 0, RELEASE) == 0 && nt_free(0x06F00000, 0, RELEASE) == 0
          && nt_alloc(0, 2 * MB, RESERVE) == 0 && base == 0x06E00000, "two released neighbours serve one of both sizes");
    check(nt_alloc(h - 0x10000, 0x1000, RESERVE) == ST_CONFLICT, "a reserve over the heap conflicts");

    b = nt_query(TOP);
    check(b == 0 && M(4) == 0x2000, "past the map: not offered as free");
    check(nt_alloc(TOP, 0x1000, RESERVE) == ST_CONFLICT, "nor granted");
    check(nt_query(0x7FFE0000) == 0xC000000Du, "past user space: invalid parameter");
    check(nt_query(0x00100000) == 0 && M(4) == 0x1000, "RAM answers as it did");
}

/* A map that runs past the title's address space: the table stops there. */
static void test_table_2gb(void)
{
    check(xbox_ReservationTableOn(), "2 GB map: the table is on");
    check(nt_alloc(0x05000000, 0x1000, RESERVE) == 0 && base == 0x05000000, "a reserve goes where it was asked");
    check(nt_alloc(0x7FFD0000, 0x20000, RESERVE) == ST_CONFLICT, "none past user space");
    check(nt_alloc(0x7FFD0000, 0x10000, RESERVE) == 0 && base == 0x7FFD0000, "one up to its end");
    check(nt_free(0x7FFD0000, 0, RELEASE) == 0
          && mbi(0x05010000, 0, 0x7FFE0000u - 0x05010000u, 0x10000), "the last free run ends there too");
    nt_free(0x05000000, 0, RELEASE);
    base = xbox_HeapAlloc(0x10000, 0x10000);
    base = xbox_HeapAlloc(0x7FFD0000u - 0x10000u - base, 0x10000);
    check(base && nt_alloc(0, 0x20000, RESERVE) == 0xC0000017u, "nor does the heap grow past it");
    check(nt_alloc(0, 0x10000, RESERVE) == 0 && base == 0x7FFD0000, "it grows up to it");
}

static volatile sig_atomic_t s_parked, s_go;
static void park(int sig) { (void)sig; s_parked = 1; while (!s_go) usleep(100); s_parked = 0; }
static void *hog(void *p) { (void)p; for (;;) xbox_HeapBlockSize(0x7F000000u); }
static volatile int s_probe;
static void *probe(void *p) { (void)p; xbox_HeapBlockSize(0x7F000000u); s_probe = 1; return NULL; }
static void stuck(int sig)
{
    static const char m[] = "  the commit waited for the heap lock: FAIL\n";
    (void)sig; (void)!write(1, m, sizeof m - 1); _exit(1);
}

static void test_lock(void)
{
    pthread_t h, p;
    int i, held = 0;

    for (i = 0; i < 50000; i++) xbox_HeapAlloc(16, 16);     /* a long walk under the lock */
    signal(SIGUSR1, park);
    signal(SIGALRM, stuck);
    pthread_create(&h, NULL, hog, NULL);
    for (i = 0; i < 200 && !held; i++) {
        usleep(1000);
        s_go = s_probe = 0;
        pthread_kill(h, SIGUSR1);
        while (!s_parked) usleep(100);
        pthread_create(&p, NULL, probe, NULL);
        usleep(100000);
        held = !s_probe;                     /* parked inside the lock */
        if (!held) { pthread_join(p, NULL); s_go = 1; while (s_parked) usleep(100); }
    }
    check(held, "a thread is stopped inside the heap lock");
    alarm(5);
    check(nt_alloc(0x04000000, 0x1000, COMMIT) == 0, "a commit above RAM does not wait for it");
    check(nt_free(0x04000000, 0x1000, DECOMMIT) == 0, "nor does a decommit");
    printf("%d failure(s)\n", failures);
    _exit(failures ? 1 : 0);
}

static void show(const char *what, uint32_t st) { printf("%s: %08X base %08X size %X\n", what, st, base, size); }
static void show_q(uint32_t va)
{
    uint32_t st = nt_query(va);
    int i;
    printf("query %08X: %08X", va, st);
    for (i = 0; i < 7; i++) printf(" %X", M(i));
    putchar('\n');
}

/* Every kind of request, below and above RAM, up to a full heap. */
static void trace(void)
{
    static const uint32_t at[] = { 0, 0x00100000, 0x03FFF000, 0x04000000, 0x05001234, 0x07FFF000,
                                   0x08000000, 0x7FFE0000, 0x80001000 };
    unsigned i;
    int n;

    for (i = 0; i < sizeof at / sizeof *at; i++) show_q(at[i]);
    show("reserve", nt_alloc(0, 0x11000, RESERVE));
    show("both", nt_alloc(0, 0x11000, RESERVE | COMMIT));
    show("commit", nt_alloc(base + 0x1000, 0x1000, COMMIT));
    show("fixed above RAM", nt_alloc(0x05000000, 0x3000, RESERVE));
    show("fixed past the map", nt_alloc(0x09000000, 0x3000, RESERVE | COMMIT));
    show("commit above RAM", nt_alloc(0x06000000, 0x1000, COMMIT));
    show("release above RAM", nt_free(0x06000000, 0, RELEASE));
    show("decommit above RAM", nt_free(0x06000000, 0x1000, DECOMMIT));
    show("release past the map", nt_free(0x09000000, 0, RELEASE));
    show("16 MB", nt_alloc(0, 16 * MB, RESERVE));
    show("release it", nt_free(base, 0, RELEASE));
    show("16 MB again", nt_alloc(0, 16 * MB, RESERVE));
    for (n = 0; n < 200 && !nt_alloc(0, 1 * MB, RESERVE | COMMIT); n++) show("1 MB", 0);
    show("full", nt_alloc(0, 1 * MB, RESERVE | COMMIT));
    show("reserve 32 MB, full", nt_alloc(0, 32 * MB, RESERVE));
    show("release it", nt_free(base, 0, RELEASE));
    show("reserve 200 MB, full", nt_alloc(0, 200 * MB, RESERVE));
    for (i = 0; i < sizeof at / sizeof *at; i++) show_q(at[i]);
}

int main(int argc, char **argv)
{
    int table = argc > 2 && !strcmp(argv[2], "table"), i;
    long mb = argc > 3 ? atol(argv[3]) : 128;
    static unsigned char xbe[1 << 20];
    size_t n;
    FILE *f = fopen(argc > 1 ? argv[1] : "", "rb");

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!f || !(n = fread(xbe, 1, sizeof xbe, f))) return 2;
    fclose(f);
    if (mb > 64)
        xbox_SetMapSize((size_t)mb << 20);
    if (table) {
        if (!xbox_SetReservationTable) { printf("no reservation table\n"); return 1; }
        xbox_SetReservationTable(1);
    }
    if (!xbox_MemoryLayoutInit(xbe, n)) return 2;
    g_thunks = xbox_HeapAlloc(0x1000, 4096);
    g_stack = xbox_HeapAlloc(0x1000, 4096);
    g_arg = xbox_HeapAlloc(0x1000, 4096);
    g_mbi = g_arg + 0x100;
    for (i = 0; i < 3; i++)
        G32(g_thunks + 4 * i) = 0x80000000u | ORDS[i];
    G32(g_thunks + 12) = 0;
    xbox_kernel_set_thunk_address(g_thunks, 4);
    xbox_kernel_bridge_init();
    if (argc > 2 && !strcmp(argv[2], "lock")) test_lock();
    if (table && mb > 1024) test_table_2gb(); else if (table) test_table(); else trace();
    if (table) printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

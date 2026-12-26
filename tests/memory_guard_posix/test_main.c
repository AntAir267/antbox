/*
 * The 4 GB past the guest window (xbox_memory_layout.c, sweep L394).
 *
 * Lifted code forms base + a 32-bit guest address + a displacement in
 * 64-bit arithmetic, so an access just past 0xFFFFFFFF lands outside the
 * window. Before, nothing held that range: the host could map anything
 * there and such a store went into it silently. Now the range is a
 * PROT_NONE reservation: nothing else can be mapped there, and a touch
 * faults. Probed with MAP_FIXED_NOREPLACE, which fails (EEXIST) on a range
 * already mapped -- reserved included -- and maps a free one.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern ptrdiff_t g_xbox_mem_offset;
static int failures;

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

/* 1 if [a, a + 64 KB) is held (MAP_FIXED_NOREPLACE refuses it). */
static int held(uintptr_t a)
{
    void *p = mmap((void *)a, 0x10000, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS
                   | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED)
        return errno == EEXIST;
    munmap(p, 0x10000);
    return 0;          /* free (or an old kernel placed it elsewhere) */
}

int main(int argc, char **argv)
{
    size_t n = 0;
    unsigned char *xbe;
    uintptr_t base, top;
    static const uint64_t past[] = { 0, 0x10000, 0x7FFF0000ull, 0xFFFF0000ull };
    unsigned i;

    setvbuf(stdout, NULL, _IONBF, 0);
    recomp_env_set(RENV_AC97_READY, NULL);
    xbe = load(argc > 1 ? argv[1] : "tools/conformance/test.xbe", &n);
    if (!xbe || n < 0x1000) { fprintf(stderr, "cannot read the test XBE\n"); return 2; }
    if (!xbox_MemoryLayoutInit(xbe, n)) { fprintf(stderr, "memory layout failed\n"); return 2; }

    base = (uintptr_t)g_xbox_mem_offset;
    top = base + 0x100000000ull;
    printf("guest window 0x%016llx..0x%016llx\n",
           (unsigned long long)base, (unsigned long long)top);
    for (i = 0; i < sizeof past / sizeof past[0]; i++) {
        char what[96];
        int h = held(top + past[i]);
        snprintf(what, sizeof what, "window end + 0x%llX is held, not free",
                 (unsigned long long)past[i]);
        printf("  %-62s %s\n", what, h ? "PASS" : "FAIL");
        failures += !h;
    }
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

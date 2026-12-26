/*
 * A TIB for every thread of an image with no TLS (xbox_memory_layout.c
 * xbox_AllocThreadTib).
 *
 * Before: with no TLS directory xbox_AllocThreadTib returned 0, and every
 * worker, DPC and device thread ran on the main thread's TIB -- one SEH
 * chain head (fs:[0]), one KTHREAD (fs:[0x28]), one IRQL byte (fs:[0x24])
 * for all of them (Xrecomp b96d636a). tools/conformance/test.xbe has no TLS.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern ptrdiff_t g_xbox_mem_offset;
#define G32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))

static int failures;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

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

static volatile uint32_t s_tib[2];

static DWORD WINAPI take_tib(LPVOID p)
{
    s_tib[(uintptr_t)p] = xbox_AllocThreadTib();
    return 0;
}

int main(int argc, char **argv)
{
    size_t n = 0;
    unsigned char *xbe;
    char detail[160];
    int k;

    setvbuf(stdout, NULL, _IONBF, 0);
    recomp_env_set(RENV_AC97_READY, NULL);
    xbe = load(argc > 1 ? argv[1] : "tools/conformance/test.xbe", &n);
    if (!xbe || n < 0x1000) { fprintf(stderr, "cannot read the test XBE\n"); return 2; }
    check(*(uint32_t *)(xbe + 0x12C) == 0, "the test XBE has no TLS directory", NULL);
    if (!xbox_MemoryLayoutInit(xbe, n)) { fprintf(stderr, "memory layout failed\n"); return 2; }
    xbox_kernel_bridge_init();

    for (k = 0; k < 2; k++) {
        HANDLE t = CreateThread(NULL, 0, take_tib, (LPVOID)(uintptr_t)k, 0, NULL);
        WaitForSingleObject(t, 5000);
        CloseHandle(t);
    }
    snprintf(detail, sizeof detail, "TIBs 0x%08X 0x%08X, main 0x%08X",
             s_tib[0], s_tib[1], XBOX_TIB_MAIN);
    check(s_tib[0] && s_tib[1] && s_tib[0] != s_tib[1]
              && s_tib[0] != XBOX_TIB_MAIN && s_tib[1] != XBOX_TIB_MAIN,
          "two threads get two TIBs of their own, not the main one", detail);
    if (s_tib[0] && s_tib[1]) {
        uint32_t a = s_tib[0], b = s_tib[1], mk = G32(XBOX_TIB_MAIN + 0x28);
        check(G32(a) == 0xFFFFFFFFu && G32(b) == 0xFFFFFFFFu,
              "each starts its own SEH chain (fs:[0] = -1)", NULL);
        check(G32(a + 0x18) == a && G32(b + 0x18) == b, "NtTib.Self names the TIB", NULL);
        snprintf(detail, sizeof detail, "kthreads 0x%08X 0x%08X, main 0x%08X",
                 G32(a + 0x28), G32(b + 0x28), mk);
        check(G32(a + 0x28) && G32(b + 0x28) && G32(a + 0x28) != G32(b + 0x28)
                  && G32(a + 0x28) != mk && G32(b + 0x28) != mk,
              "each has its own KTHREAD at fs:[0x28]", detail);
        check(*(volatile uint8_t *)((uintptr_t)(a + 0x24) + g_xbox_mem_offset) == 0,
              "and starts at PASSIVE_LEVEL", NULL);
    }
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

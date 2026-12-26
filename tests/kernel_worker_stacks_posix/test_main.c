/*
 * Guest worker threads past the eighth, and with no guest memory left.
 *
 * Worker stacks came from a pool of eight. Past it PsCreateSystemThreadEx ran
 * the worker inline, on its creator: a worker that waits for work never
 * returned, and a creator that waits for its worker waited on itself
 * (MisterAlex95/Xrecomp 000d640a and 6a043021, Fable's front end;
 * GenryTheFox0/OGlue 3d3d9aec, Shadow's loader; MIT). On the console a
 * thread's stack is taken from the same RAM as everything else, and with
 * none left the create fails (STATUS_INSUFFICIENT_RESOURCES) and nothing
 * runs.
 *
 *   1. Twelve live workers, each waiting until released: every create
 *      returns at once with STATUS_SUCCESS and every worker runs on a
 *      thread of its own.
 *   2. The guest heap used up: the create fails with
 *      STATUS_INSUFFICIENT_RESOURCES and the worker does not run.
 *   3. A stack is given back when its worker ends (the same twelve
 *      creates again succeed after the heap is freed). With
 *      RECOMP_HEAP_SPLIT=1: without it a freed block is reused whole, and
 *      the few big blocks 2 held would each go to one 512 KB stack.
 *
 * The XBE is tools/conformance/test.xbe with a TLS directory patched in, as
 * tests/kernel_thread_identity_posix does.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
extern RECOMP_TLS uint32_t g_esp, g_eax, g_fs_base;
extern ptrdiff_t g_xbox_mem_offset;
extern recomp_func_t recomp_lookup_kernel(uint32_t);

#define BASE       0x00010000u
#define TLS_DIR    (BASE + 0x800)
#define TLS_DATA   (BASE + 0x900)
#define TLS_INDEX  (BASE + 0x940)
#define THUNKS     (BASE + 0xA00)
#define HANDLES    (BASE + 0xC00)      /* one dword per create */
#define MAIN_FN_VA 0x00011000u
#define WORK_FN_VA 0x00011100u

#define G32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))

static int failures;
static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static DWORD s_creator;
static HANDLE s_gate;
static volatile uint32_t s_obj, s_tls;    /* a worker's thread object, its TlsData */
static volatile LONG s_started, s_inline, s_finished;

static void main_routine(void) { }

/* A worker that waits for work: until s_gate. Run inline on its creator it
 * would wait for ever; it notes that and returns at once instead. */
static void worker_routine(void)
{
    InterlockedIncrement(&s_started);
    if (GetCurrentThreadId() == s_creator) {
        InterlockedIncrement(&s_inline);
        return;
    }
    s_obj = G32(g_fs_base + 0x28);
    s_tls = G32(s_obj + 0x28);
    WaitForSingleObject(s_gate, 10000);
    InterlockedIncrement(&s_finished);
}

recomp_func_t recomp_lookup(unsigned int va);
recomp_func_t recomp_lookup(unsigned int va)
{
    return va == MAIN_FN_VA ? main_routine : va == WORK_FN_VA ? worker_routine : NULL;
}
recomp_func_t recomp_lookup_manual(unsigned int va);
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return NULL; }

/* PsCreateSystemThreadEx(&Handle, 0, KernelStackSize, 0, NULL, ctx1, ctx2,
 * FALSE, FALSE, routine). Returns the status. */
static uint32_t create(uint32_t routine, uint32_t handle_va)
{
    recomp_func_t fn = recomp_lookup_kernel(G32(THUNKS));
    uint32_t stack = XBOX_STACK_TOP - 0x1000;
    const uint32_t args[10] = { handle_va, 0, 16 * 1024, 0, 0, 1, 2, 0, 0, routine };
    int i;

    if (!fn) { printf("  import not resolved\n"); exit(3); }
    g_esp = stack;
    G32(g_esp) = 0xBEEF0001u;
    for (i = 0; i < 10; i++)
        G32(g_esp + 4u + 4u * (uint32_t)i) = args[i];
    g_eax = 0xDEADBEEFu;
    fn();
    return g_eax;
}

static int wait_for(volatile LONG *v, LONG want, int ms)
{
    while (*v < want && ms-- > 0)
        Sleep(1);
    return *v >= want;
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
    if (!b || fread(b, 1, (size_t)len, f) != (size_t)len) { fclose(f); free(b); return NULL; }
    fclose(f);
    *n = (size_t)len;
    return b;
}

static void put32(unsigned char *b, uint32_t off, uint32_t v) { memcpy(b + off, &v, 4); }

/* Twelve waiting workers. */
static void twelve(const char *round)
{
    char what[96], detail[128];
    int i, bad = 0;
    LONG s0 = s_started, f0 = s_finished, i0 = s_inline;

    ResetEvent(s_gate);
    for (i = 0; i < 12; i++)
        if (create(WORK_FN_VA, HANDLES + 4u * (uint32_t)i) != 0)
            bad++;
    snprintf(detail, sizeof detail, "%d of 12 failed", bad);
    snprintf(what, sizeof what, "%s: twelve creates return STATUS_SUCCESS", round);
    check(bad == 0, what, detail);
    wait_for(&s_started, s0 + 12, 3000);
    snprintf(detail, sizeof detail, "%ld started, %ld of them inline",
             (long)(s_started - s0), (long)(s_inline - i0));
    snprintf(what, sizeof what, "%s: all twelve run, none on its creator", round);
    check(s_started - s0 == 12 && s_inline == i0, what, detail);
    SetEvent(s_gate);
    wait_for(&s_finished, f0 + (s_started - s0) - (s_inline - i0), 3000);
    /* Each worker gives its stack back as it returns. */
    Sleep(100);
    /* The handles are still open, so the objects live on. */
    snprintf(detail, sizeof detail, "0x%08X, now 0x%08X", s_tls, G32(s_obj + 0x28));
    snprintf(what, sizeof what, "%s: an ended thread's TlsData is cleared", round);
    check(s_tls && !G32(s_obj + 0x28), what, detail);
}

int main(int argc, char **argv)
{
    size_t n = 0;
    unsigned char *xbe;
    static uint32_t held[4096];
    int nheld = 0;
    uint32_t sz, st;
    char detail[128];

    setvbuf(stdout, NULL, _IONBF, 0);
    recomp_env_set(RENV_AC97_READY, NULL);
    recomp_env_set(RENV_HEAP_SPLIT, "1");
    xbe = load(argc > 1 ? argv[1] : "tools/conformance/test.xbe", &n);
    if (!xbe || n < 0x1000) { fprintf(stderr, "cannot read the test XBE\n"); return 2; }

    put32(xbe, 0x12C, TLS_DIR);
    put32(xbe, TLS_DIR - BASE + 0x00, TLS_DATA);
    put32(xbe, TLS_DIR - BASE + 0x04, TLS_DATA + 32);
    put32(xbe, TLS_DIR - BASE + 0x08, TLS_INDEX);
    put32(xbe, TLS_DIR - BASE + 0x0C, 0);
    put32(xbe, TLS_DIR - BASE + 0x10, 16);
    put32(xbe, THUNKS - BASE + 0x00, 0x80000000u | 255);   /* PsCreateSystemThreadEx */
    put32(xbe, THUNKS - BASE + 0x04, 0);

    if (!xbox_MemoryLayoutInit(xbe, n)) { fprintf(stderr, "memory layout failed\n"); return 2; }
    xbox_kernel_set_thunk_address(THUNKS, 1);
    xbox_kernel_bridge_init();
    s_creator = GetCurrentThreadId();
    s_gate = CreateEventW(NULL, TRUE, FALSE, NULL);

    /* The first create is the title's main thread, run here. */
    create(MAIN_FN_VA, HANDLES);

    printf("worker stacks\n");
    twelve("1");

    /* 2: the guest heap used up, from the largest piece down. */
    for (sz = 16u << 20; sz >= 4096u; sz >>= 1) {
        uint32_t p;
        while (nheld < 4096 && (p = xbox_HeapAlloc(sz, 16)) != 0)
            held[nheld++] = p;
    }
    {
        LONG s0 = s_started;
        st = create(WORK_FN_VA, HANDLES);
        snprintf(detail, sizeof detail, "status 0x%08X (%d blocks held)", st, nheld);
        check(st == 0xC000009Au,
              "2. no guest memory: STATUS_INSUFFICIENT_RESOURCES", detail);
        Sleep(50);
        check(s_started == s0, "2. ...and the worker does not run", NULL);
    }
    while (nheld > 0)
        xbox_HeapFree(held[--nheld]);

    twelve("3. after the heap is back");

    printf("kernel_worker_stacks_posix: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}

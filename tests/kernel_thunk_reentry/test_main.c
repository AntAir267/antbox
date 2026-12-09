/*
 * A kernel call's bridge under RECOMP_DEBUG=cpu=one when a DPC runs at its entry
 * (kernel_bridge.c kernel_thunk_dispatch, kernel_cpu.c xbox_CpuRelease).
 *
 * The thunk names the call by a per-thread slot that every kernel call sets.
 * Under one the CPU's owner runs due DPCs at a kernel call's entry, on its
 * own thread, and a DPC's own kernel call sets that slot again. The outer
 * call must still run its own bridge: here KeRaiseIrqlToDpcLevel, entered
 * with a DPC queued whose routine calls KeQueryPerformanceCounter. Run the
 * wrong bridge and the raise never happens; with different argument sizes
 * the caller's stack pointer moves (DOAX read its caller's frame 12 bytes
 * off and crashed at boot).
 *
 * From rtaranu/xboxrecomp 847b2963 (MIT; NOTICE), adapted: the switch is
 * set through recomp_env, and the first thread joins the CPU itself (here
 * the main guest thread joins at its start, not in the bridge's init).
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>

#define DPC_ROUTINE_VA 0x00001000u
typedef void (*recomp_func_t)(void);
static void dpc_routine(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    return xbox_va == DPC_ROUTINE_VA ? dpc_routine : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

#define MEM32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))

#define GUEST_MEM  (16u * 1024 * 1024)
#define THUNK_VA   0x00010000u
#define KDPC_VA    0x00030000u

enum { K_QPC, K_RAISE_DPC, K_LOWER, K_COUNT };
static const uint32_t k_ordinals[K_COUNT] = {
    126,    /* KeQueryPerformanceCounter */
    129,    /* KeRaiseIrqlToDpcLevel */
    161,    /* KfLowerIrql, fastcall */
};

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        failures++;
}

/* A kernel call the way generated code makes one: the return address
 * pushed, ECX for the fastcall one, through the thunk. Returns the stack
 * pointer's error. */
static int32_t kcall(int k, uint32_t ecx)
{
    uint32_t esp0 = g_esp;
    recomp_func_t fn = recomp_lookup_kernel(MEM32(THUNK_VA + 4u * (uint32_t)k));

    g_esp -= 4;
    MEM32(g_esp) = 0xBEEF0000u | (uint32_t)k;
    g_ecx = ecx;
    fn();
    {
        int32_t off = (int32_t)(g_esp - esp0);
        g_esp = esp0;
        return off;
    }
}

static volatile int s_in_raise, s_dpc_runs, s_dpc_in_raise;
static int32_t s_dpc_call_off;

static void dpc_routine(void)
{
    s_dpc_runs++;
    s_dpc_in_raise = s_in_raise;
    s_dpc_call_off = kcall(K_QPC, 0);
    g_esp += 20;                        /* ret 16, and the dummy return */
}

int main(void)
{
    uint8_t *mem;
    int slot, i, irql;
    int32_t off;
    uint32_t old;

    setvbuf(stdout, NULL, _IONBF, 0);
    recomp_env_set(RENV_CPU, "one");
    g_fs_base = 0;
    mem = VirtualAlloc(NULL, GUEST_MEM, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    MEM32(KDPC_VA + 12) = DPC_ROUTINE_VA;      /* DeferredRoutine */
    MEM32(KDPC_VA + 16) = 0xC0FFEEu;           /* DeferredContext */
    for (i = 0; i < K_COUNT; i++)
        MEM32(THUNK_VA + 4u * (uint32_t)i) = 0x80000000u | k_ordinals[i];

    xbox_CpuReloadConfig();
    xbox_IrqReloadConfig();
    xbox_kernel_set_thunk_address(THUNK_VA, K_COUNT);
    xbox_kernel_bridge_init();
    xbox_CpuJoin();                     /* this thread: the title's first */
    slot = xbox_worker_stack_alloc();
    g_esp = XBOX_WORKER_STACK_TOP(slot);

    printf("kernel_thunk_reentry:\n");
    check(xbox_CpuOne() && xbox_CpuHeld(),
          "cpu=one: the first thread owns the CPU");
    check(xbox_IrqlCurrent() == 0, "it starts at PASSIVE_LEVEL");

    /* Queued at PASSIVE outside a call: it runs at the next call's entry. */
    xbox_DpcQueue(KDPC_VA, 1, 2);
    s_in_raise = 1;
    off = kcall(K_RAISE_DPC, 0);
    old = g_eax;
    s_in_raise = 0;
    irql = xbox_IrqlCurrent();
    printf("    dpc runs %d (in the raise: %d), raise left esp %+d, the DPC's"
           " call %+d, IRQL %d, old %u\n", s_dpc_runs, s_dpc_in_raise,
           (int)off, (int)s_dpc_call_off, irql, (unsigned)old);
    check(s_dpc_runs == 1 && s_dpc_in_raise,
          "the DPC ran at KeRaiseIrqlToDpcLevel's entry");
    check(s_dpc_call_off == 0, "the DPC's own kernel call kept its stack");
    check(off == 0, "KeRaiseIrqlToDpcLevel kept the caller's stack");
    check(irql == 2 && old == 0,
          "KeRaiseIrqlToDpcLevel ran its own bridge: DISPATCH_LEVEL, old 0");

    off = kcall(K_LOWER, (uint32_t)old);
    check(off == 0 && xbox_IrqlCurrent() == 0, "KfLowerIrql back to PASSIVE_LEVEL");

    xbox_worker_stack_free(slot);
    xbox_CpuPart();
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}

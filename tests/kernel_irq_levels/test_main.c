/*
 * Interrupt vectors and levels, as the console gives them, under
 * RECOMP_DEBUG=cpu=one (kernel_bridge.c; rtaranu/xboxrecomp 626d08bb, MIT;
 * NOTICE), and as before without it.
 *
 *  - off: HalGetInterruptVector(3) answers vector 3 and IRQL 3, and
 *    KeInitializeInterrupt keeps the vector as given (the default model);
 *  - on: it answers vector 0x33 and IRQL 23 (the console's answer for bus
 *    level 3, rtaranu's reading), KeInitializeInterrupt keeps the bus level
 *    and the IRQL, KeConnectInterrupt files the routine by bus level, so
 *    the device models find it, and KeSynchronizeExecution runs the routine
 *    at that IRQL.
 * Through the kernel thunk, as generated code calls it.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>

#define SYNC_ROUTINE_VA 0x00001000u
typedef void (*recomp_func_t)(void);
static void sync_routine(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    return xbox_va == SYNC_ROUTINE_VA ? sync_routine : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

#define MEM8(va)  (*(volatile uint8_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define MEM32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))

#define GUEST_MEM  (16u * 1024 * 1024)
#define THUNK_VA   0x00010000u
#define IRQL_VA    0x00020000u
#define KINT_A     0x00030000u      /* initialized with the feature off */
#define KINT_B     0x00030100u      /* ... and on */

enum { K_VECTOR, K_INIT, K_CONNECT, K_SYNC, K_COUNT };
static const uint32_t k_ordinals[K_COUNT] = {
    44,     /* HalGetInterruptVector */
    109,    /* KeInitializeInterrupt */
    98,     /* KeConnectInterrupt */
    153,    /* KeSynchronizeExecution */
};

static int failures;

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok)
        failures++;
}

/* A stdcall kernel call through the thunk: the arguments pushed right to
 * left, then the return address. Returns the stack pointer's error. */
static int32_t kcall(int k, int n, const uint32_t *args)
{
    uint32_t esp0 = g_esp;
    recomp_func_t fn = recomp_lookup_kernel(MEM32(THUNK_VA + 4u * (uint32_t)k));
    int i;

    for (i = n - 1; i >= 0; i--) {
        g_esp -= 4;
        MEM32(g_esp) = args[i];
    }
    g_esp -= 4;
    MEM32(g_esp) = 0xBEEF0000u | (uint32_t)k;
    fn();
    {
        int32_t off = (int32_t)(g_esp - esp0);
        g_esp = esp0;
        return off;
    }
}

static int s_sync_irql = -1;

/* BOOLEAN SynchronizeRoutine(PVOID Context), stdcall: ret 4. */
static void sync_routine(void)
{
    s_sync_irql = xbox_IrqlCurrent();
    g_eax = 1;
    g_esp += 8;
}

static void init_interrupt(uint32_t kint, uint32_t vector, uint32_t irql)
{
    uint32_t a[7] = { kint, SYNC_ROUTINE_VA, 0xC0FFEEu, vector, irql, 0, 0 };

    kcall(K_INIT, 7, a);
}

int main(void)
{
    uint8_t *mem;
    int slot, i;
    uint32_t a[3];

    setvbuf(stdout, NULL, _IONBF, 0);
    g_fs_base = 0;
    mem = VirtualAlloc(NULL, GUEST_MEM, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    for (i = 0; i < K_COUNT; i++)
        MEM32(THUNK_VA + 4u * (uint32_t)i) = 0x80000000u | k_ordinals[i];
    xbox_kernel_set_thunk_address(THUNK_VA, K_COUNT);
    xbox_kernel_bridge_init();
    slot = xbox_worker_stack_alloc();
    g_esp = XBOX_WORKER_STACK_TOP(slot);

    printf("kernel_irq_levels:\n");

    /* Off: the default model. */
    check(!xbox_CpuOne(), "the one CPU is off by default");
    a[0] = 3; a[1] = IRQL_VA;
    check(kcall(K_VECTOR, 2, a) == 0 && g_eax == 3 && MEM8(IRQL_VA) == 3,
          "off: HalGetInterruptVector(3) is vector 3, IRQL 3, as before");
    init_interrupt(KINT_A, 3, 3);
    check(MEM32(KINT_A + 8) == 3 && MEM32(KINT_A + 12) == 0,
          "off: KeInitializeInterrupt keeps the vector, writes no IRQL");
    check(xbox_InterruptIrql(KINT_A) == 16, "off: its routine runs at 16, as before");

    /* On. */
    recomp_env_set(RENV_CPU, "one");
    xbox_CpuReloadConfig();
    xbox_IrqReloadConfig();
    check(xbox_CpuOne(), "cpu=one turns it on");
    a[0] = 3; a[1] = IRQL_VA;
    check(kcall(K_VECTOR, 2, a) == 0 && g_eax == 0x33 && MEM8(IRQL_VA) == 23,
          "on: HalGetInterruptVector(3) is vector 0x33, IRQL 23");
    a[0] = 5;
    kcall(K_VECTOR, 2, a);
    check(g_eax == 0x35 && MEM8(IRQL_VA) == 21, "on: level 5 is vector 0x35, IRQL 21");
    init_interrupt(KINT_B, 0x33, 23);
    check(MEM32(KINT_B + 8) == 3 && MEM32(KINT_B + 12) == 23,
          "on: KeInitializeInterrupt keeps the bus level and the IRQL");
    a[0] = KINT_B;
    check(kcall(K_CONNECT, 1, a) == 0 && g_eax == 1
          && xbox_GetConnectedInterrupt(3) == KINT_B,
          "on: KeConnectInterrupt files it by bus level");
    check(xbox_InterruptIrql(KINT_B) == 23, "on: its routine runs at 23");
    a[0] = KINT_B; a[1] = SYNC_ROUTINE_VA; a[2] = 0xC0FFEEu;
    check(kcall(K_SYNC, 3, a) == 0 && g_eax == 1 && s_sync_irql == 23,
          "on: KeSynchronizeExecution runs the routine at its IRQL");
    check(xbox_IrqlCurrent() == 0, "and puts the level back");

    xbox_worker_stack_free(slot);
    printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}

/*
 * The kernel bridge.
 *
 * A title does not call the kernel by name. Its indirect calls land on a
 * thunk table that xbox_kernel_bridge_init() has rewritten to synthetic VAs,
 * and kernel_thunk_dispatch turns each of those into a bridge_* function.
 * That is the path the runtime actually executes, and it is easy to leave
 * untested: bridge_* functions are static and read guest CPU state rather
 * than taking arguments, so they cannot be called directly.
 *
 * They are reachable all the same. recomp_lookup_kernel is not static: given
 * a buffer standing in for guest memory it selects the slot and hands back
 * the dispatcher. tests/kernel_directory uses the same seam for the directory
 * ABI; this one covers kernel memory ordinals.
 *
 * Checked here with ordinal 173, MmGetPhysicalAddress, which had two
 * implementations that disagreed -- the bridge translating through the
 * contiguous window and xbox_MmGetPhysicalAddress returning its argument
 * unchanged. The bridge now calls the latter, and that delegation is what
 * these checks pin: asserting only on xbox_MmGetPhysicalAddress leaves a
 * bridge that stops delegating entirely green.
 */
/* kernel.h brings the NT type vocabulary: <windows.h> on Windows, the
 * shim in platform/xbox_winnt.h elsewhere. Nothing below is
 * platform-specific. */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provided by the generated title; a regression harness has no title, and a
 * static archive resolves only what gets pulled in. Nothing here calls a
 * guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* The seam, plus the guest CPU state the dispatcher reads and writes. */
extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

static int failures;

static uint8_t *s_mem;
static const uint32_t PRIO_THUNK = 0x10008, IRQL_THUNK = 0x10010;

/* IRQL ordinals: 130 KeRaiseIrqlToSynchLevel and 103 KeGetCurrentIrql
 * (stdcall, no arguments), 161 KfLowerIrql and 160 KfRaiseIrql (fastcall,
 * the level in cl). Returns eax; *popped the bytes taken off the stack. */
static uint32_t irql_call(int slot, uint32_t ecx, uint32_t stack_va,
                          uint32_t *popped)
{
    recomp_func_t fn = recomp_lookup_kernel(
        *(uint32_t *)(s_mem + IRQL_THUNK + 4u * (uint32_t)slot));
    uint32_t *sp = (uint32_t *)(s_mem + stack_va);

    if (!fn) return 0xFFFFFFFFu;
    sp[0] = 0xBEEF0007u;
    sp[1] = 0xA5A5A5A5u;          /* the caller's, not an argument */
    g_ecx = ecx;
    g_esp = stack_va;
    g_eax = 0xDEADBEEFu;
    fn();
    if (popped) *popped = g_esp - stack_va;
    return g_eax;
}
enum { I_SYNCH, I_GET, I_LOWER, I_RAISE, I_SWI_REQUEST, I_SWI_CLEAR };

/* One stdcall of a priority ordinal (143: thread, increment; 124: thread),
 * on the caller's own guest stack. Returns eax; *popped gets the bytes the
 * bridge took off. */
static uint32_t prio_call(int set, uint32_t stack_va, uint32_t thread_va,
                          int32_t increment, uint32_t *popped)
{
    recomp_func_t fn = recomp_lookup_kernel(
        *(uint32_t *)(s_mem + PRIO_THUNK + (set ? 0 : 4)));
    uint32_t *sp = (uint32_t *)(s_mem + stack_va);

    if (!fn) return 0xFFFFFFFFu;
    sp[0] = 0xBEEF0005u;
    sp[1] = thread_va;
    sp[2] = (uint32_t)increment;
    g_esp = stack_va;
    g_eax = 0xDEADBEEFu;
    fn();
    if (popped) *popped = g_esp - stack_va;
    return g_eax;
}

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-58s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    const uint32_t THUNK_VA = 0x10000, STACK_VA = 0x20000;

    uint8_t *mem = VirtualAlloc(NULL, 16 * 1024 * 1024,
                                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(mem != NULL, "guest memory stand-in allocated", NULL);
    if (!mem) {
        printf("\n%d failure(s); the rest needs guest memory.\n", failures);
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;

    s_mem = mem;
    /* The imports, in the form an XBE stores them: 0x80000000 | ordinal. */
    *(uint32_t *)(mem + THUNK_VA) = 0x80000000u | 173u;
    *(uint32_t *)(mem + THUNK_VA + 4) = 0x80000000u | 197u;
    *(uint32_t *)(mem + PRIO_THUNK) = 0x80000000u | 143u;
    *(uint32_t *)(mem + PRIO_THUNK + 4) = 0x80000000u | 124u;
    *(uint32_t *)(mem + IRQL_THUNK) = 0x80000000u | 130u;
    *(uint32_t *)(mem + IRQL_THUNK + 4) = 0x80000000u | 103u;
    *(uint32_t *)(mem + IRQL_THUNK + 8) = 0x80000000u | 161u;
    *(uint32_t *)(mem + IRQL_THUNK + 12) = 0x80000000u | 160u;
    *(uint32_t *)(mem + IRQL_THUNK + 16) = 0x80000000u | 48u;
    *(uint32_t *)(mem + IRQL_THUNK + 20) = 0x80000000u | 38u;
    xbox_kernel_set_thunk_address(THUNK_VA, 10);
    xbox_kernel_bridge_init();

    /* bridge_init rewrites the entry in place to a synthetic VA. */
    recomp_func_t fn = recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA));
    check(fn != NULL, "ordinal 173 resolves to a bridge entry point",
          "the thunk entry was not rewritten to a synthetic VA");

    if (fn) {
        /* stdcall: the guest pushed a return address, then the argument. */
        uint32_t *sp = (uint32_t *)(mem + STACK_VA);
        sp[0] = 0xBEEF0001u;          /* guest return address */
        sp[1] = 0x80001000u;          /* inside the contiguous window */
        g_esp = STACK_VA;
        g_eax = 0xDEADBEEFu;
        fn();

        char detail[128];
        snprintf(detail, sizeof detail,
                 "bridge returned 0x%08X, expected 0x00001000", g_eax);
        check(g_eax == 0x00001000u,
              "ordinal 173 translates through the contiguous window", detail);

        /* And the argument must come off the guest stack. A wrong
         * stdcall_args_for_ordinal entry corrupts the caller's frame away
         * from the call, with nothing naming the ordinal. */
        snprintf(detail, sizeof detail, "esp is 0x%08X, expected 0x%08X",
                 g_esp, STACK_VA + 8);
        check(g_esp == STACK_VA + 8,
              "ordinal 173 pops its stdcall argument", detail);
    }

    /* Ordinal 197, NtDuplicateObject(Source, &Target, Options), on the
     * guest's pseudo-handles. They are 32-bit -1 (current process) and -2
     * (current thread); widened without sign extension they are no handle
     * at all, and the duplicate fails (Windows) or faults (POSIX shim). A
     * title duplicating NtCurrentThread() to keep a handle to itself is the
     * case that found this. */
    fn = recomp_lookup_kernel(*(uint32_t *)(mem + THUNK_VA + 4));
    check(fn != NULL, "ordinal 197 resolves to a bridge entry point", NULL);
    if (fn) {
        static const struct { uint32_t src; const char *what; } pseudo[] = {
            { 0xFFFFFFFEu, "NtDuplicateObject(NtCurrentThread()) succeeds" },
            { 0xFFFFFFFFu, "NtDuplicateObject(NtCurrentProcess()) succeeds" },
        };
        const uint32_t TARGET_VA = 0x30000;
        for (size_t k = 0; k < sizeof pseudo / sizeof pseudo[0]; k++) {
            uint32_t *sp = (uint32_t *)(mem + STACK_VA);
            sp[0] = 0xBEEF0002u;      /* guest return address */
            sp[1] = pseudo[k].src;    /* SourceHandle */
            sp[2] = TARGET_VA;        /* TargetHandle (out) */
            sp[3] = 0x2u;             /* DUPLICATE_SAME_ACCESS */
            *(uint32_t *)(mem + TARGET_VA) = 0;
            g_esp = STACK_VA;
            g_eax = 0xDEADBEEFu;
            fn();

            char detail[128];
            snprintf(detail, sizeof detail,
                     "status 0x%08X, target 0x%08X", g_eax,
                     *(uint32_t *)(mem + TARGET_VA));
            check(g_eax == 0 && *(uint32_t *)(mem + TARGET_VA) != 0,
                  pseudo[k].what, detail);
            snprintf(detail, sizeof detail, "esp is 0x%08X, expected 0x%08X",
                     g_esp, STACK_VA + 16);
            check(g_esp == STACK_VA + 16,
                  "ordinal 197 pops its three stdcall arguments", detail);
        }
    }

    /* KeSetBasePriorityThread (143) and KeQueryBasePriorityThread (124)
     * take a guest KTHREAD, not a host handle. The bridges used to pass the
     * guest VA on as one: Windows failed the call, and the POSIX shim took
     * the guest bytes for its own thread record and wrote the priority into
     * them. Here: an object no host thread stands behind is left alone (its
     * bytes unchanged, a query reads 0). */
    {
        enum { OBJ_VA = 0x00050000u, OBJ_WORDS = 0x100 };
        uint32_t *obj = (uint32_t *)(mem + OBJ_VA);
        uint32_t before[OBJ_WORDS], popped = 0;

        /* Shaped like a POSIX shim thread record: kind K_THREAD (3) first,
         * every other word a marker. */
        for (int i = 0; i < OBJ_WORDS; i++)
            obj[i] = i ? 7u : 3u;
        memcpy(before, obj, sizeof before);

        check(prio_call(1, STACK_VA, OBJ_VA, 2, &popped) == 0,
              "KeSetBasePriorityThread without a host thread is a no-op", NULL);
        check(popped == 12, "ordinal 143 pops its two stdcall arguments", NULL);
        check(memcmp(before, obj, sizeof before) == 0,
              "it does not write the guest object as a host thread", NULL);
        check(prio_call(0, STACK_VA, OBJ_VA, 0, &popped) == 0,
              "KeQueryBasePriorityThread without a host thread reads 0", NULL);
        check(popped == 8, "ordinal 124 pops its stdcall argument", NULL);

        /* A thread's own object reaching its host thread needs the
         * guest memory layout (thread objects live in contiguous memory):
         * tests/kernel_thread_identity_posix covers that. */
    }

    /* KeRaiseIrqlToSynchLevel (130) and KeGetCurrentIrql (103). The first
     * returned PASSIVE and raised nothing, the second always said PASSIVE.
     * On the uniprocessor Xbox kernel SYNCH_LEVEL is DISPATCH_LEVEL, so the
     * raise takes the one-CPU gate like any raise to DISPATCH, and the
     * title's KfLowerIrql(old) gives it back. */
    {
        uint32_t popped = 0, old;
        char detail[128];

        check(irql_call(I_GET, 0, STACK_VA, &popped) == 0,
              "KeGetCurrentIrql reads PASSIVE_LEVEL at start", NULL);
        check(popped == 4, "ordinal 103 pops only its return address", NULL);
        old = irql_call(I_SYNCH, 0, STACK_VA, &popped);
        check(old == 0, "KeRaiseIrqlToSynchLevel returns the old level 0", NULL);
        check(popped == 4, "ordinal 130 pops only its return address", NULL);
        snprintf(detail, sizeof detail, "level %u, depth %d, gate owner %lu",
                 irql_call(I_GET, 0, STACK_VA, NULL), xbox_IrqlRaisedCount(),
                 xbox_DispatchGateOwner());
        check(irql_call(I_GET, 0, STACK_VA, NULL) == 2,
              "KeGetCurrentIrql reads DISPATCH_LEVEL after it", detail);
        check(xbox_IrqlRaisedCount() == 1
                  && xbox_DispatchGateOwner() == (unsigned long)GetCurrentThreadId(),
              "the raise is counted and holds the one-CPU gate", detail);
        irql_call(I_LOWER, old, STACK_VA, &popped);
        check(popped == 4, "ordinal 161 (fastcall) pops only its return address", NULL);
        snprintf(detail, sizeof detail, "level %u, depth %d, gate owner %lu",
                 irql_call(I_GET, 0, STACK_VA, NULL), xbox_IrqlRaisedCount(),
                 xbox_DispatchGateOwner());
        check(irql_call(I_GET, 0, STACK_VA, NULL) == 0
                  && xbox_IrqlRaisedCount() == 0 && xbox_DispatchGateOwner() == 0,
              "KfLowerIrql(old) undoes it: passive, uncounted, gate free", detail);

        /* Above SYNCH_LEVEL (an ISR's level) the raise does not lower. */
        old = irql_call(I_RAISE, 16, STACK_VA, NULL);
        check(irql_call(I_SYNCH, 0, STACK_VA, NULL) == 16
                  && irql_call(I_GET, 0, STACK_VA, NULL) == 16,
              "at 16, KeRaiseIrqlToSynchLevel returns 16 and stays", NULL);
        irql_call(I_LOWER, 16, STACK_VA, NULL);
        irql_call(I_LOWER, old, STACK_VA, NULL);
        check(irql_call(I_GET, 0, STACK_VA, NULL) == 0
                  && xbox_IrqlRaisedCount() == 0,
              "and the lowers put it back to passive", NULL);
    }

    /* HalRequestSoftwareInterrupt (48) and HalClearSoftwareInterrupt (38)
     * are FASTCALL, the level in cl (Cxbx-Reloaded's EmuKrnlHal.cpp, the NT
     * HAL). Popped as a stdcall argument, esp came back 4 too high. */
    {
        uint32_t popped = 0;

        irql_call(I_SWI_REQUEST, 1 /* APC_LEVEL */, STACK_VA, &popped);
        check(popped == 4, "ordinal 48 (fastcall) pops only its return address", NULL);
        irql_call(I_SWI_CLEAR, 1, STACK_VA, &popped);
        check(popped == 4, "ordinal 38 (fastcall) pops only its return address", NULL);
    }

    VirtualFree(mem, 0, MEM_RELEASE);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

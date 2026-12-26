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
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

static int failures;

static uint8_t *s_mem;
static const uint32_t PRIO_THUNK = 0x10008, IRQL_THUNK = 0x10010;
/* More imports, after the IRQL ones: slot -> ordinal in main(). */
static const uint32_t MORE_THUNK = 0x10028;
enum { M_ADD_LARGE, M_CREATE_EVENT, M_SIGNAL_WAIT, M_WAIT_EX, M_CREATE_MUTANT,
       M_CREATE_SEM, M_NT2DOS, M_A2U, M_U2A, M_DOWN, M_UP,
       M_SMBUS, M_AVOPT, M_NVQUERY, M_BOOTSMC, M_MAPIO, M_COUNT };

/* One stdcall of import `slot` after MORE_THUNK with n dword arguments on
 * the guest stack at stack_va. Returns eax; *popped the bytes taken off. */
static uint32_t more_call(int slot, uint32_t stack_va, int n,
                          const uint32_t *args, uint32_t *popped)
{
    recomp_func_t fn = recomp_lookup_kernel(
        *(uint32_t *)(s_mem + MORE_THUNK + 4u * (uint32_t)slot));
    uint32_t *sp = (uint32_t *)(s_mem + stack_va);
    int i;

    if (!fn) return 0xFFFFFFFFu;
    sp[0] = 0xBEEF0009u;
    for (i = 0; i < n; i++)
        sp[1 + i] = args[i];
    sp[1 + n] = 0xA5A5A5A5u;      /* the caller's, not an argument */
    g_esp = stack_va;
    g_eax = 0xDEADBEEFu;
    fn();
    if (popped) *popped = g_esp - stack_va;
    return g_eax;
}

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
    {
        static const uint32_t more[M_COUNT] = { 19, 189, 230, 234, 192, 193, 301,
                                                  260, 308, 276, 314,
                                                  45, 2, 24, 356, 177 };
        for (int k = 0; k < M_COUNT; k++)
            *(uint32_t *)(mem + MORE_THUNK + 4u * (uint32_t)k) = 0x80000000u | more[k];
    }
    xbox_kernel_set_thunk_address(THUNK_VA, 10 + M_COUNT);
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

    /* ExInterlockedAddLargeInteger (19) takes a third argument, the
     * KSPIN_LOCK, and pops 16 bytes of arguments (nxdk xboxkrnl.h; nxdk PR
     * #782, whose author checked the pop on hardware). Popping 12 left 4
     * bytes on the caller's stack at every call. popped counts the return
     * address too. */
    {
        const uint32_t ADDEND_VA = 0x31000, LOCK_VA = 0x31010;
        uint32_t popped = 0, args[4], eax;
        char detail[128];

        *(uint32_t *)(mem + ADDEND_VA) = 0xFFFFFFF0u;
        *(uint32_t *)(mem + ADDEND_VA + 4) = 1u;
        args[0] = ADDEND_VA; args[1] = 0x20u; args[2] = 0; args[3] = LOCK_VA;
        eax = more_call(M_ADD_LARGE, STACK_VA, 4, args, &popped);
        snprintf(detail, sizeof detail, "popped %u, expected 20", popped);
        check(popped == 20, "ordinal 19 pops Addend, Increment and Lock", detail);
        check(eax == 0xFFFFFFF0u && g_edx == 1u,
              "ordinal 19 returns the previous value in edx:eax", NULL);
        check(*(uint32_t *)(mem + ADDEND_VA) == 0x10u
                  && *(uint32_t *)(mem + ADDEND_VA + 4) == 2u,
              "ordinal 19 adds with the carry into the high half", NULL);
    }

    /* NtSignalAndWaitForSingleObjectEx (230): signal one object, then wait
     * on another (SignalObjectAndWait's NT half). It was a stub returning
     * STATUS_SUCCESS: nothing was signalled and nothing was waited for. */
    {
        const uint32_t H_A = 0x32000, H_B = 0x32004, H_M = 0x32008, H_S = 0x3200C,
                       ZERO_VA = 0x32010;
        uint32_t popped = 0, args[5], st;
        char detail[128];

        *(uint32_t *)(mem + ZERO_VA) = 0;                 /* LARGE_INTEGER 0 */
        *(uint32_t *)(mem + ZERO_VA + 4) = 0;
        args[0] = H_A; args[1] = 0; args[2] = 1; args[3] = 0;   /* sync, unset */
        more_call(M_CREATE_EVENT, STACK_VA, 4, args, NULL);
        args[0] = H_B;
        more_call(M_CREATE_EVENT, STACK_VA, 4, args, NULL);

        /* Signal A, wait on B (unset): a timeout, and A is now set. */
        args[0] = *(uint32_t *)(mem + H_A); args[1] = *(uint32_t *)(mem + H_B);
        args[2] = 1; args[3] = 0; args[4] = ZERO_VA;
        st = more_call(M_SIGNAL_WAIT, STACK_VA, 5, args, &popped);
        snprintf(detail, sizeof detail, "status 0x%08X, expected 0x102", st);
        check(st == 0x102u, "ordinal 230: the wait on an unset event times out", detail);
        snprintf(detail, sizeof detail, "popped %u, expected 24", popped);
        check(popped == 24, "ordinal 230 pops its five stdcall arguments", detail);
        args[0] = *(uint32_t *)(mem + H_A); args[1] = 1; args[2] = 0; args[3] = ZERO_VA;
        st = more_call(M_WAIT_EX, STACK_VA, 4, args, NULL);
        snprintf(detail, sizeof detail, "wait on A: 0x%08X", st);
        check(st == 0, "ordinal 230 signalled the first object", detail);

        /* Signal B, wait on B: the wait takes the signal just given. */
        args[0] = *(uint32_t *)(mem + H_B); args[1] = *(uint32_t *)(mem + H_B);
        args[2] = 1; args[3] = 0; args[4] = ZERO_VA;
        st = more_call(M_SIGNAL_WAIT, STACK_VA, 5, args, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == 0, "ordinal 230: signal and wait on one event succeeds", detail);

        /* A semaphore is released by one. */
        args[0] = H_S; args[1] = 0; args[2] = 0; args[3] = 4;   /* count 0, max 4 */
        more_call(M_CREATE_SEM, STACK_VA, 4, args, NULL);
        args[0] = *(uint32_t *)(mem + H_S); args[1] = *(uint32_t *)(mem + H_S);
        args[2] = 1; args[3] = 0; args[4] = ZERO_VA;
        st = more_call(M_SIGNAL_WAIT, STACK_VA, 5, args, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == 0, "ordinal 230 releases a semaphore by one", detail);

        /* A mutant this thread does not own: STATUS_MUTANT_NOT_OWNED, and
         * no wait. Created unowned. */
        args[0] = H_M; args[1] = 0; args[2] = 0;
        more_call(M_CREATE_MUTANT, STACK_VA, 3, args, NULL);
        args[0] = *(uint32_t *)(mem + H_M); args[1] = *(uint32_t *)(mem + H_B);
        args[2] = 1; args[3] = 0; args[4] = ZERO_VA;
        st = more_call(M_SIGNAL_WAIT, STACK_VA, 5, args, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X, expected 0xC0000046", st);
        check(st == 0xC0000046u, "ordinal 230 refuses a mutant it does not own", detail);
    }

    /* RtlNtStatusToDosError (301): STATUS_CONFLICTING_ADDRESSES is
     * ERROR_INVALID_ADDRESS (487), not the generic 317 (Xrecomp fc84381e);
     * STATUS_OBJECT_TYPE_MISMATCH is ERROR_INVALID_HANDLE (6). */
    {
        uint32_t args[1] = { 0xC0000018u }, popped = 0, r;
        char detail[96];
        r = more_call(M_NT2DOS, STACK_VA, 1, args, &popped);
        snprintf(detail, sizeof detail, "returned %u", r);
        check(r == 487u && popped == 8,
              "RtlNtStatusToDosError(CONFLICTING_ADDRESSES) is 487", detail);
        args[0] = 0xC0000024u;
        r = more_call(M_NT2DOS, STACK_VA, 1, args, NULL);
        snprintf(detail, sizeof detail, "returned %u", r);
        check(r == 6u, "RtlNtStatusToDosError(OBJECT_TYPE_MISMATCH) is 6", detail);
    }

    /* Rtl string conversions with an empty source (Xrecomp ae9c7ab3): an
     * empty string, not STATUS_UNSUCCESSFUL with Length unset (and, when
     * allocating, a leaked block); a NULL Buffer is fine at Length 0. And
     * Rtl{Down,Up}caseUnicodeString in place (Xrecomp 47ceca36): no NUL past
     * a full buffer. */
    {
        const uint32_t DST = 0x33000, SRC = 0x33010, BUF = 0x33100, SBUF = 0x33200;
        uint32_t args[3], r;
        char detail[128];

        *(uint16_t *)(mem + SRC) = 0; *(uint16_t *)(mem + SRC + 2) = 0;
        *(uint32_t *)(mem + SRC + 4) = 0;                 /* empty, no buffer */
        /* The allocating forms need the guest heap, which this harness
         * (a plain 16 MB stand-in) does not have: the buffer forms only. */
        args[0] = DST; args[1] = SRC;
        *(uint16_t *)(mem + DST) = 0x7777; *(uint16_t *)(mem + DST + 2) = 4;
        *(uint32_t *)(mem + DST + 4) = BUF;
        *(uint16_t *)(mem + BUF) = 0x5555;
        args[2] = 0;
        r = more_call(M_A2U, STACK_VA, 3, args, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X, Length %u", r, *(uint16_t *)(mem + DST));
        check(r == 0 && *(uint16_t *)(mem + DST) == 0 && *(uint16_t *)(mem + BUF) == 0,
              "RtlAnsiStringToUnicodeString(empty) into a buffer: Length 0, NUL", detail);

        *(uint16_t *)(mem + DST) = 0x7777; *(uint16_t *)(mem + DST + 2) = 2;
        *(uint32_t *)(mem + DST + 4) = BUF;
        args[2] = 0;
        r = more_call(M_U2A, STACK_VA, 3, args, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X, Length %u", r, *(uint16_t *)(mem + DST));
        check(r == 0 && *(uint16_t *)(mem + DST) == 0,
              "RtlUnicodeStringToAnsiString(empty) into a buffer: Length 0", detail);

        /* "ab" in place, Length == MaximumLength == 4, a sentinel after. */
        *(uint16_t *)(mem + SBUF) = 'a'; *(uint16_t *)(mem + SBUF + 2) = 'b';
        *(uint16_t *)(mem + SBUF + 4) = 0x5A5A;
        *(uint16_t *)(mem + SRC) = 4; *(uint16_t *)(mem + SRC + 2) = 4;
        *(uint32_t *)(mem + SRC + 4) = SBUF;
        args[0] = SRC; args[1] = SRC; args[2] = 0;
        r = more_call(M_UP, STACK_VA, 3, args, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X, %04X %04X, after %04X", r,
                 *(uint16_t *)(mem + SBUF), *(uint16_t *)(mem + SBUF + 2),
                 *(uint16_t *)(mem + SBUF + 4));
        check(r == 0 && *(uint16_t *)(mem + SBUF) == 'A' && *(uint16_t *)(mem + SBUF + 2) == 'B'
                  && *(uint16_t *)(mem + SBUF + 4) == 0x5A5A,
              "RtlUpcaseUnicodeString in place: no NUL past a full buffer", detail);
        r = more_call(M_DOWN, STACK_VA, 3, args, NULL);
        check(r == 0 && *(uint16_t *)(mem + SBUF) == 'a' && *(uint16_t *)(mem + SBUF + 4) == 0x5A5A,
              "RtlDowncaseUnicodeString in place: the same", NULL);
    }

    /* HalReadSMBusValue(SMC, AV pack) answers in the SMC's numbering, the
     * same value HalBootSMCVideoMode holds (xemu smbus_xbox_smc.c; Xrecomp
     * 0b6a2c32). It answered 4, S-Video in that numbering. */
    {
        const uint32_t OUT_VA = 0x34000;
        uint32_t args[4] = { 0x20, 0x04, 0, OUT_VA }, boot;
        char detail[96];
        boot = *(uint32_t *)(mem + *(uint32_t *)(mem + MORE_THUNK + 4u * M_BOOTSMC));
        *(uint32_t *)(mem + OUT_VA) = 0xFFFFFFFFu;
        more_call(M_SMBUS, STACK_VA, 4, args, NULL);
        snprintf(detail, sizeof detail, "SMBus %u, HalBootSMCVideoMode %u",
                 *(uint32_t *)(mem + OUT_VA), boot);
        check(*(uint32_t *)(mem + OUT_VA) == boot,
              "SMBus AV pack read equals HalBootSMCVideoMode", detail);
    }

    /* AvSendTVEncoderOption in the XDK's numbering (Xrecomp daf89511):
     * option 2 enables closed captions and leaves the mode alone; 13
     * queries the mode AvSetDisplayMode set. */
    {
        const uint32_t OUT_VA = 0x34010;
        uint32_t args[4] = { 0, 2, 0x1234u, OUT_VA };
        char detail[96];
        xbox_AvSetDisplayMode(NULL, 0, 0x88070701u, 0, 640 * 4, 0);
        more_call(M_AVOPT, STACK_VA, 4, args, NULL);
        args[1] = 13; args[2] = 0;
        *(uint32_t *)(mem + OUT_VA) = 0xFFFFFFFFu;
        more_call(M_AVOPT, STACK_VA, 4, args, NULL);
        snprintf(detail, sizeof detail, "option 13 read 0x%08X", *(uint32_t *)(mem + OUT_VA));
        check(*(uint32_t *)(mem + OUT_VA) == 0x88070701u,
              "AV option 2 leaves the mode; option 13 queries it", detail);
    }

    /* ExQueryNonVolatileSetting's time-zone block in the kernel's order
     * (nxdk XC_TZ_*: 1 std name, 2 std date, 3 std bias, 4 dlt name, 5 dlt
     * date, 6 dlt bias; Xrecomp 639f4cf5). */
    {
        const uint32_t TYPE = 0x34020, VAL = 0x34030, LEN = 0x34040;
        static const uint32_t want_type[7] = { 0, 3, 3, 4, 3, 3, 4 };
        int idx, types_ok = 1, names_ok = 1, dates_ok = 1;
        char detail[128];
        for (idx = 1; idx <= 6; idx++) {
            uint32_t args[5] = { (uint32_t)idx, TYPE, VAL, 4, LEN };
            *(uint32_t *)(mem + TYPE) = 0xFFu;
            *(uint32_t *)(mem + VAL) = 0xCCCCCCCCu;
            more_call(M_NVQUERY, STACK_VA, 5, args, NULL);
            if (*(uint32_t *)(mem + TYPE) != want_type[idx])
                types_ok = 0;
            if ((idx == 1 || idx == 4) && mem[VAL] < 'A')
                names_ok = 0;                 /* a name starts with a letter */
            if ((idx == 2 || idx == 5) && *(uint32_t *)(mem + VAL) != 0)
                dates_ok = 0;
        }
        snprintf(detail, sizeof detail, "types %d, names %d, dates %d",
                 types_ok, names_ok, dates_ok);
        check(types_ok && names_ok && dates_ok,
              "XC_TZ 1-6: name, date, bias, name, date, bias", detail);
    }

    /* MmMapIoSpace (177) hands back the address that maps the physical
     * memory: device space at its own address, RAM through the contiguous
     * window. It returned a fresh heap block (L310). */
    {
        uint32_t args[3] = { 0xFD000000u, 0x1000, 0x204 }, r, popped = 0;
        char detail[96];
        r = more_call(M_MAPIO, STACK_VA, 3, args, &popped);
        snprintf(detail, sizeof detail, "returned 0x%08X", r);
        check(r == 0xFD000000u && popped == 16,
              "MmMapIoSpace(NV2A registers) is the register aperture", detail);
        args[0] = 0x00100000u;
        r = more_call(M_MAPIO, STACK_VA, 3, args, NULL);
        snprintf(detail, sizeof detail, "returned 0x%08X", r);
        check(r == 0x80100000u, "MmMapIoSpace(RAM) is its contiguous-window address",
              detail);
    }

    VirtualFree(mem, 0, MEM_RELEASE);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

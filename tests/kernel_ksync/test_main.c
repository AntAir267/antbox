/*
 * SLists, kernel queues, device queues, read-write locks and
 * KeGetCurrentThread (kernel_ksync.c, kernel_bridge.c).
 *
 * Before: InterlockedPushEntrySList dropped the node and Pop returned NULL;
 * KeInsertQueue / KeRemoveQueue did nothing (and KeRemoveQueue popped one
 * argument of its three); a device queue never went busy; the read-write
 * lock let every caller in; KeGetCurrentThread returned 0. Xrecomp 34fab66e
 * (MIT) found it.
 *
 * Checked through the thunk table, as tests/kernel_bridge does.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_fs_base;
extern ptrdiff_t g_xbox_mem_offset;

static uint8_t *mem;
static int failures;

#define G32(va) (*(volatile uint32_t *)(mem + (va)))
#define G16(va) (*(volatile uint16_t *)(mem + (va)))
#define G8(va)  (*(volatile uint8_t *)(mem + (va)))

enum {
    THUNK_VA = 0x10000,
    STACK_VA = 0x20000,            /* the main thread's; others below */
    SLIST_VA = 0x40000,            /* 8-byte aligned */
    NODES_VA = 0x41000,
    QUEUE_VA = 0x50000,
    QENT_VA  = 0x50100,
    DEVQ_VA  = 0x51000,
    DENT_VA  = 0x51100,
    RW_VA    = 0x52000,
    TIMEOUT_VA = 0x53000,
    TIB_VA   = 0x54000,
    MANY_VA  = 0x100000,           /* the threads' nodes */
};

enum { S_PUSH, S_POP, S_FLUSH, S_QINIT, S_QINS, S_QHEAD, S_QREM, S_QRUN,
       S_DINIT, S_DINS, S_DKEY, S_DREM, S_DREMKEY, S_DREMENT,
       S_RWINIT, S_RWEX, S_RWSH, S_RWREL, S_CURTHREAD, S_COUNT };
static const uint32_t ordinals[S_COUNT] = {
    58, 57, 56, 111, 117, 116, 136, 141,
    106, 115, 114, 134, 133, 135,
    18, 12, 13, 28, 104 };

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

static recomp_func_t slot_fn(int slot)
{
    return recomp_lookup_kernel(G32(THUNK_VA + 4u * (uint32_t)slot));
}

/* stdcall with n arguments on the stack at stack_va. *popped: bytes taken
 * off, return address included. */
static uint32_t call_std(int slot, uint32_t stack_va, int n, const uint32_t *a,
                         uint32_t *popped)
{
    recomp_func_t fn = slot_fn(slot);
    int i;
    if (!fn) return 0xFFFFFFFFu;
    G32(stack_va) = 0xBEEF0001u;
    for (i = 0; i < n; i++)
        G32(stack_va + 4u + 4u * (uint32_t)i) = a[i];
    g_esp = stack_va;
    g_eax = 0xDEADBEEFu;
    fn();
    if (popped) *popped = g_esp - stack_va;
    return g_eax;
}

/* fastcall: ecx, edx. */
static uint32_t call_fast(int slot, uint32_t stack_va, uint32_t ecx, uint32_t edx)
{
    recomp_func_t fn = slot_fn(slot);
    if (!fn) return 0xFFFFFFFFu;
    G32(stack_va) = 0xBEEF0002u;
    g_ecx = ecx;
    g_edx = edx;
    g_esp = stack_va;
    g_eax = 0xDEADBEEFu;
    fn();
    return g_eax;
}

static uint32_t a1(int slot, uint32_t x)
{
    return call_std(slot, STACK_VA, 1, &x, NULL);
}

static uint32_t a2(int slot, uint32_t x, uint32_t y)
{
    uint32_t a[2] = { x, y };
    return call_std(slot, STACK_VA, 2, a, NULL);
}

/* ── Threads ── */

enum { PUSHERS = 2, PER_THREAD = 20000 };

static DWORD WINAPI pusher(LPVOID p)
{
    uint32_t k = (uint32_t)(uintptr_t)p, i;
    uint32_t stack = STACK_VA - 0x2000u * (k + 1u);
    for (i = 0; i < PER_THREAD; i++) {
        uint32_t node = MANY_VA + (k * PER_THREAD + i) * 8u;
        call_fast(S_PUSH, stack, SLIST_VA, node);
        /* Pop one back now and then, so pushes and pops interleave. */
        if ((i & 7u) == 7u) {
            uint32_t got = call_fast(S_POP, stack, SLIST_VA, 0);
            if (got)
                call_fast(S_PUSH, stack, SLIST_VA, got);
        }
    }
    return 0;
}

static volatile LONG s_rw_inside, s_rw_bad;

static DWORD WINAPI rw_writer(LPVOID p)
{
    uint32_t k = (uint32_t)(uintptr_t)p, i, x = RW_VA;
    uint32_t stack = STACK_VA - 0x2000u * (k + 4u);
    for (i = 0; i < 2000; i++) {
        call_std(S_RWEX, stack, 1, &x, NULL);
        if (InterlockedIncrement(&s_rw_inside) != 1)
            InterlockedIncrement(&s_rw_bad);
        InterlockedDecrement(&s_rw_inside);
        call_std(S_RWREL, stack, 1, &x, NULL);
    }
    return 0;
}

static DWORD WINAPI q_inserter(LPVOID p)
{
    uint32_t stack = STACK_VA - 0x2000u * 8u, a[2] = { QUEUE_VA, QENT_VA + 0x40 };
    (void)p;
    Sleep(100);
    call_std(S_QINS, stack, 2, a, NULL);
    return 0;
}

int main(void)
{
    char detail[160];
    uint32_t popped, r, a[3];
    int k;

    setvbuf(stdout, NULL, _IONBF, 0);
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT,
                       PAGE_READWRITE);
    if (!mem) { printf("no guest memory\n"); return 1; }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    for (k = 0; k < S_COUNT; k++)
        G32(THUNK_VA + 4u * (uint32_t)k) = 0x80000000u | ordinals[k];
    xbox_kernel_set_thunk_address(THUNK_VA, S_COUNT);
    xbox_kernel_bridge_init();

    /* ── SList: LIFO, Depth and Sequence, Flush ── */
    G32(SLIST_VA) = 0; G32(SLIST_VA + 4) = 0;
    r = call_fast(S_PUSH, STACK_VA, SLIST_VA, NODES_VA + 0x00);
    check(r == 0, "Push onto an empty SList returns NULL", NULL);
    r = call_fast(S_PUSH, STACK_VA, SLIST_VA, NODES_VA + 0x10);
    snprintf(detail, sizeof detail, "returned 0x%08X", r);
    check(r == NODES_VA, "Push returns the old first entry", detail);
    call_fast(S_PUSH, STACK_VA, SLIST_VA, NODES_VA + 0x20);
    snprintf(detail, sizeof detail, "Next 0x%08X depth %u seq %u", G32(SLIST_VA),
             G16(SLIST_VA + 4), G16(SLIST_VA + 6));
    check(G32(SLIST_VA) == NODES_VA + 0x20 && G16(SLIST_VA + 4) == 3
              && G16(SLIST_VA + 6) == 3,
          "three pushes: the header names the last, Depth 3, Sequence 3", detail);
    check(G32(NODES_VA + 0x20) == NODES_VA + 0x10,
          "each entry's Next links the one pushed before", NULL);
    r = call_fast(S_POP, STACK_VA, SLIST_VA, 0);
    snprintf(detail, sizeof detail, "popped 0x%08X", r);
    check(r == NODES_VA + 0x20, "Pop returns the last pushed (LIFO)", detail);
    check(G16(SLIST_VA + 4) == 2 && G16(SLIST_VA + 6) == 3,
          "Pop takes one from Depth, leaves Sequence", NULL);
    r = call_fast(S_FLUSH, STACK_VA, SLIST_VA, 0);
    check(r == NODES_VA + 0x10 && G32(SLIST_VA) == 0 && G16(SLIST_VA + 4) == 0,
          "Flush returns the chain and empties the header", NULL);
    check(call_fast(S_POP, STACK_VA, SLIST_VA, 0) == 0,
          "Pop of an empty SList returns NULL", NULL);

    /* Two host threads pushing (and popping back) at once lose nothing. */
    {
        HANDLE t[PUSHERS];
        uint32_t n = 0, e;
        G32(SLIST_VA) = 0; G32(SLIST_VA + 4) = 0;
        for (k = 0; k < PUSHERS; k++)
            t[k] = CreateThread(NULL, 0, pusher, (LPVOID)(uintptr_t)k, 0, NULL);
        for (k = 0; k < PUSHERS; k++) {
            WaitForSingleObject(t[k], INFINITE);
            CloseHandle(t[k]);
        }
        for (e = G32(SLIST_VA); e && n <= PUSHERS * PER_THREAD; e = G32(e))
            n++;
        snprintf(detail, sizeof detail, "%u entries, Depth %u, expected %u",
                 n, G16(SLIST_VA + 4), PUSHERS * PER_THREAD);
        check(n == PUSHERS * PER_THREAD && G16(SLIST_VA + 4) == (uint16_t)n,
              "two threads x 20,000 pushes: every node on the list", detail);
    }

    /* ── KQUEUE ── */
    memset(mem + QUEUE_VA, 0xCC, 0x28);
    a2(S_QINIT, QUEUE_VA, 0);
    check(G8(QUEUE_VA) == 4 && G32(QUEUE_VA + 0x10) == QUEUE_VA + 0x10
              && G32(QUEUE_VA + 0x1C) == 1,
          "KeInitializeQueue: QueueObject, empty EntryListHead, Max 1", NULL);
    r = a2(S_QINS, QUEUE_VA, QENT_VA);
    check(r == 0, "KeInsertQueue into an empty queue returns 0", NULL);
    r = a2(S_QINS, QUEUE_VA, QENT_VA + 0x10);
    check(r == 1 && G32(QUEUE_VA + 4) == 2,
          "the second insert returns 1; SignalState counts 2", NULL);
    r = a2(S_QHEAD, QUEUE_VA, QENT_VA + 0x20);
    check(r == 2, "KeInsertHeadQueue returns the old count", NULL);
    G32(TIMEOUT_VA) = 0; G32(TIMEOUT_VA + 4) = 0;
    a[0] = QUEUE_VA; a[1] = 0; a[2] = TIMEOUT_VA;
    r = call_std(S_QREM, STACK_VA, 3, a, &popped);
    snprintf(detail, sizeof detail, "popped %u, expected 16", popped);
    check(popped == 16, "KeRemoveQueue pops its three arguments", detail);
    check(r == QENT_VA + 0x20, "KeRemoveQueue takes the head entry first", NULL);
    r = call_std(S_QREM, STACK_VA, 3, a, NULL);
    check(r == QENT_VA && G32(QENT_VA) == 0,
          "then the oldest tail entry, its Flink cleared", NULL);
    call_std(S_QREM, STACK_VA, 3, a, NULL);
    r = call_std(S_QREM, STACK_VA, 3, a, NULL);
    snprintf(detail, sizeof detail, "returned 0x%08X", r);
    check(r == 0x102u, "an empty queue with a zero timeout: STATUS_TIMEOUT", detail);
    {
        /* A remover blocks until another thread inserts (timeout 5 s). */
        HANDLE t = CreateThread(NULL, 0, q_inserter, NULL, 0, NULL);
        int64_t rel = -50000000LL;
        memcpy(mem + TIMEOUT_VA, &rel, 8);
        r = call_std(S_QREM, STACK_VA, 3, a, NULL);
        WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
        snprintf(detail, sizeof detail, "returned 0x%08X", r);
        check(r == QENT_VA + 0x40, "a waiting KeRemoveQueue gets another thread's insert",
              detail);
    }
    a2(S_QINS, QUEUE_VA, QENT_VA);
    a2(S_QINS, QUEUE_VA, QENT_VA + 0x10);
    r = a1(S_QRUN, QUEUE_VA);
    check(r == QENT_VA && G32(QUEUE_VA + 0x10) == QUEUE_VA + 0x10
              && G32(QUEUE_VA + 4) == 0,
          "KeRundownQueue returns the entries and empties the queue", NULL);

    /* ── KDEVICE_QUEUE ── */
    a1(S_DINIT, DEVQ_VA);
    check(G16(DEVQ_VA) == 0x14 && G8(DEVQ_VA + 3) == 0
              && G32(DEVQ_VA + 4) == DEVQ_VA + 4,
          "KeInitializeDeviceQueue: type 0x14, idle, empty list", NULL);
    r = a2(S_DINS, DEVQ_VA, DENT_VA);
    check(r == 0 && G8(DEVQ_VA + 3) == 1,
          "insert into an idle queue: FALSE, and the queue goes busy", NULL);
    r = a2(S_DINS, DEVQ_VA, DENT_VA + 0x10);
    check(r == 1 && G8(DENT_VA + 0x10 + 0xC) == 1,
          "insert into a busy queue: TRUE, the entry Inserted", NULL);
    a[0] = DEVQ_VA; a[1] = DENT_VA + 0x20; a[2] = 5;
    call_std(S_DKEY, STACK_VA, 3, a, NULL);
    a[1] = DENT_VA + 0x30; a[2] = 2;
    r = call_std(S_DKEY, STACK_VA, 3, a, &popped);
    check(r == 1 && popped == 16, "KeInsertByKeyDeviceQueue pops 3 and queues", NULL);
    r = a2(S_DREMKEY, DEVQ_VA, 3);
    check(r == DENT_VA + 0x20, "KeRemoveByKeyDeviceQueue: first key >= 3", NULL);
    r = a2(S_DREMENT, DEVQ_VA, DENT_VA + 0x10);
    check(r == 1 && a2(S_DREMENT, DEVQ_VA, DENT_VA + 0x10) == 0,
          "KeRemoveEntryDeviceQueue: TRUE once, then FALSE", NULL);
    r = a1(S_DREM, DEVQ_VA);
    check(r == DENT_VA + 0x30, "KeRemoveDeviceQueue takes the remaining entry", NULL);
    r = a1(S_DREM, DEVQ_VA);
    check(r == 0 && G8(DEVQ_VA + 3) == 0, "remove from an empty queue: NULL, idle", NULL);

    /* ── ERWLOCK ── */
    memset(mem + RW_VA, 0xCC, 0x34);
    a1(S_RWINIT, RW_VA);
    check(G32(RW_VA) == 0xFFFFFFFFu && G32(RW_VA + 0xC) == 0,
          "ExInitializeReadWriteLock: LockCount -1", NULL);
    a1(S_RWSH, RW_VA);
    a1(S_RWSH, RW_VA);
    check(G32(RW_VA) == 1 && G32(RW_VA + 0xC) == 2,
          "two shared acquires: LockCount 1, ReadersEntryCount 2", NULL);
    a1(S_RWREL, RW_VA);
    a1(S_RWREL, RW_VA);
    check(G32(RW_VA) == 0xFFFFFFFFu, "two releases free it", NULL);
    a1(S_RWEX, RW_VA);
    check(G32(RW_VA) == 0 && G32(RW_VA + 0xC) == 0,
          "an exclusive acquire: LockCount 0, no readers", NULL);
    a1(S_RWREL, RW_VA);
    {
        HANDLE t[3];
        for (k = 0; k < 3; k++)
            t[k] = CreateThread(NULL, 0, rw_writer, (LPVOID)(uintptr_t)k, 0, NULL);
        for (k = 0; k < 3; k++) {
            WaitForSingleObject(t[k], INFINITE);
            CloseHandle(t[k]);
        }
        snprintf(detail, sizeof detail, "%ld overlaps, LockCount 0x%08X",
                 (long)s_rw_bad, G32(RW_VA));
        check(s_rw_bad == 0 && G32(RW_VA) == 0xFFFFFFFFu,
              "three writers x 2,000: never two inside, free at the end", detail);
    }

    /* ── KeGetCurrentThread: the KTHREAD at fs:[0x28] ── */
    g_fs_base = TIB_VA;
    G32(TIB_VA + 0x28) = 0x00ABC000u;
    r = call_std(S_CURTHREAD, STACK_VA, 0, NULL, &popped);
    snprintf(detail, sizeof detail, "returned 0x%08X", r);
    check(r == 0x00ABC000u && popped == 4,
          "KeGetCurrentThread returns fs:[0x28]'s KTHREAD", detail);

    VirtualFree(mem, 0, MEM_RELEASE);
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

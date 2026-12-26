/*
 * Guest APCs (kernel_bridge.c, "Guest APCs").
 *
 * A user APC runs on the thread it was queued to, only when that thread is
 * in an alertable user-mode wait, and that wait then returns
 * STATUS_USER_APC (0xC0) without waiting; a kernel APC queued to the
 * calling thread runs at once. [ReactOS KiCheckAlertability, KiDeliverApc;
 * Cxbx-Reloaded TestForAlertPending, KiInsertQueueApc, ideas only.]
 *
 * Before: NtQueueApcThread and KeInsertQueueApc returned success and dropped
 * the APC; KeInitializeApc popped 6 arguments of its 7 and zeroed the KAPC;
 * a file read's completion routine ran inside NtReadFile, before it returned;
 * an alertable wait never said STATUS_USER_APC.
 *
 * Checked through the thunk table, as tests/kernel_bridge does, with the
 * "guest" routines host functions found through recomp_lookup:
 *   - NtQueueApcThread(NtCurrentThread()): nothing runs at the call, nor in a
 *     non-alertable or kernel-mode alertable delay; an alertable user-mode
 *     delay of 10 s runs both queued, in order, with their arguments, keeps
 *     the caller's registers and stack, and returns 0xC0 at once;
 *   - the same through NtWaitForSingleObjectEx;
 *   - KeInitializeApc pops 28 bytes and fills the KAPC; KeInsertQueueApc of a
 *     kernel APC runs KernelRoutine then NormalRoutine at once; a user KAPC
 *     inserted twice is refused the second time and runs at the next
 *     alertable wait;
 *   - NtReadFile with an ApcRoutine: not run when the call returns; run at
 *     the next alertable wait as ApcRoutine(ApcContext, IoStatusBlock, 0);
 *   - from another thread, an APC queued to a thread in an alertable
 *     user-mode delay of 10 s ends it early, the APC run on the waiting
 *     thread.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"   /* RECOMP_TLS */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

typedef void (*recomp_func_t)(void);

extern recomp_func_t recomp_lookup_kernel(uint32_t xbox_va);
extern RECOMP_TLS uint32_t g_eax, g_ebx, g_esi, g_esp;
extern ptrdiff_t g_xbox_mem_offset;

static uint8_t *mem;
static int failures;

#define G32(va) (*(volatile uint32_t *)(mem + (va)))
#define G8(va)  (*(volatile uint8_t *)(mem + (va)))

/* Guest layout. */
enum {
    THUNK_VA  = 0x10000,
    STACK_VA  = 0x20000,
    STACK2_VA = 0x28000,  /* the second thread's */
    NAME_VA   = 0x30000,
    ANSI_VA   = 0x30100,
    OA_VA     = 0x30200,
    IOSB_VA   = 0x30300,
    HANDLE_VA = 0x30400,
    OFFSET_VA = 0x30500,
    TIME_VA   = 0x30600,  /* LARGE_INTEGER interval */
    EVENT_VA  = 0x30680,  /* an event handle */
    HLIST_VA  = 0x30690,  /* a wait's handle array */
    KAPC_VA   = 0x30700,
    KAPC2_VA  = 0x30780,
    BUF_VA    = 0x31000,
    /* "guest" routines */
    R_USER_A  = 0x00400000,
    R_USER_B  = 0x00400010,
    R_KERNEL  = 0x00400020,
    R_NORMAL  = 0x00400030,
    R_IO      = 0x00400040,
};

enum { S_QUEUE, S_DELAY, S_WAITEX, S_INIT_APC, S_INSERT_APC, S_CREATE, S_READ,
       S_CREATE_EVENT, S_WAIT_MULTI, S_COUNT };
static const uint32_t ORDINALS[S_COUNT] = { 206, 99, 234, 105, 118, 190, 219, 189, 235 };

/* What the routines saw. */
#define LOG_MAX 16
static struct { uint32_t who, a[5]; unsigned long tid; } s_log[LOG_MAX];
static volatile int s_n;

static void record(uint32_t who, int nargs)
{
    int i = s_n;
    if (i >= LOG_MAX) return;
    s_log[i].who = who;
    for (int k = 0; k < nargs; k++)
        s_log[i].a[k] = G32(g_esp + 4u + 4u * (uint32_t)k);   /* past the return address */
    s_log[i].tid = (unsigned long)GetCurrentThreadId();
    s_n = i + 1;
    /* A routine is free to use these; the waiter's must come back. */
    g_ebx = 0x0BADBADu;
    g_esi = 0x0BADBADu;
}

static void user_a(void) { record(R_USER_A, 3); }
static void user_b(void) { record(R_USER_B, 3); }
static void normal(void) { record(R_NORMAL, 3); }
static void io_done(void) { record(R_IO, 3); }
static void kernel_rt(void)
{
    record(R_KERNEL, 5);
    /* KernelRoutine may change the normal context through its pointer. */
    G32(G32(g_esp + 12u)) = 0x77u;
}

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    switch (xbox_va) {
    case R_USER_A: return user_a;
    case R_USER_B: return user_b;
    case R_KERNEL: return kernel_rt;
    case R_NORMAL: return normal;
    case R_IO:     return io_done;
    default:       return NULL;
    }
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-66s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

/* One stdcall through the thunk table on the stack at stack_va; returns
 * eax, *popped the bytes taken off. */
static uint32_t call_at(uint32_t stack_va, int slot, const uint32_t *args, int n, uint32_t *popped)
{
    uint32_t *sp = (uint32_t *)(mem + stack_va);
    int i;

    sp[0] = 0xBEEF0000u | (uint32_t)slot;
    for (i = 0; i < n; i++)
        sp[1 + i] = args[i];
    g_esp = stack_va;
    g_eax = 0xDEADBEEFu;
    recomp_lookup_kernel(G32(THUNK_VA + 4u * (uint32_t)slot))();
    if (popped) *popped = g_esp - stack_va;
    return g_eax;
}

static uint32_t call(int slot, const uint32_t *args, int n, uint32_t *popped)
{
    return call_at(STACK_VA, slot, args, n, popped);
}

static double now_s(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* KeDelayExecutionThread(mode, alertable, relative ms). */
static uint32_t delay(uint32_t mode, uint32_t alertable, uint32_t ms, double *took)
{
    uint32_t args[3] = { mode, alertable, TIME_VA };
    int64_t t = -(int64_t)ms * 10000;
    double t0 = now_s();
    uint32_t st;

    memcpy(mem + TIME_VA, &t, 8);
    st = call(S_DELAY, args, 3, NULL);
    if (took) *took = now_s() - t0;
    return st;
}

static uint32_t queue_self(uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3)
{
    uint32_t args[5] = { 0xFFFFFFFEu /* NtCurrentThread() */, routine, a1, a2, a3 };
    return call(S_QUEUE, args, 5, NULL);
}

static uint32_t open_file(uint32_t options)
{
    const char *path = "\\Device\\CdRom0\\apc.bin";
    uint32_t args[9] = { HANDLE_VA, 0x80100000u, OA_VA, IOSB_VA, 0, 0x80, 1, 1, options };

    strcpy((char *)mem + NAME_VA, path);
    *(uint16_t *)(mem + ANSI_VA)     = (uint16_t)strlen(path);
    *(uint16_t *)(mem + ANSI_VA + 2) = (uint16_t)strlen(path) + 1;
    G32(ANSI_VA + 4) = NAME_VA;
    G32(OA_VA) = 0;
    G32(OA_VA + 4) = ANSI_VA;
    G32(OA_VA + 8) = 0x40;
    call(S_CREATE, args, 9, NULL);
    return g_eax == 0 ? G32(HANDLE_VA) : 0;
}

static unsigned long s_main_tid;

static DWORD WINAPI other_thread(LPVOID p)
{
    uint32_t args[4] = { KAPC2_VA, 0x51, 0x52, 0 }, popped;
    uint32_t init[7] = { KAPC2_VA, 0, 0, 0, R_USER_B, 1 /* UserMode */, 0x50 };

    (void)p;
    Sleep(300);
    call_at(STACK2_VA, S_INIT_APC, init, 7, &popped);
    /* The main thread has no guest thread object here; its queue is keyed by
     * its host id with the low bit set (gapc_self), which names it. */
    G32(KAPC2_VA + 4) = ((uint32_t)s_main_tid << 1) | 1u;
    call_at(STACK2_VA, S_INSERT_APC, args, 4, &popped);
    return 0;
}

int main(void)
{
    char dir[MAX_PATH], file[MAX_PATH], detail[200];
    uint32_t st, popped, h;
    double took;
    FILE *f;
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) {
        printf("guest memory stand-in not allocated\n");
        return 1;
    }
    g_xbox_mem_offset = (ptrdiff_t)mem;
    s_main_tid = (unsigned long)GetCurrentThreadId();

#if defined(_WIN32)
    GetTempPathA(sizeof dir, dir);
    strcat(dir, "xr_kernel_apc");
    CreateDirectoryA(dir, NULL);
#else
    {
        char tmpl[] = "kernelapcXXXXXX", cwd[200];
        if (!mkdtemp(tmpl) || !getcwd(cwd, sizeof cwd)) return 1;
        snprintf(dir, sizeof dir, "%s/%s", cwd, tmpl);
    }
#endif
    snprintf(file, sizeof file, "%s/apc.bin", dir);
    f = fopen(file, "wb");
    if (!f) return 1;
    for (i = 0; i < 64; i++)
        fputc(i, f);
    fclose(f);

    for (i = 0; i < S_COUNT; i++)
        G32(THUNK_VA + 4u * (uint32_t)i) = 0x80000000u | ORDINALS[i];
    xbox_kernel_set_thunk_address(THUNK_VA, S_COUNT);
    xbox_kernel_init();
    xbox_path_init(dir, dir);
    xbox_kernel_bridge_init();

    /* ---- NtQueueApcThread ---- */
    s_n = 0;
    st = queue_self(R_USER_A, 11, 12, 13);
    queue_self(R_USER_B, 21, 22, 23);
    check(st == 0 && s_n == 0, "NtQueueApcThread: queued, nothing run at the call", NULL);
    st = delay(UserMode, 0, 1, NULL);
    check(st == 0 && s_n == 0, "a non-alertable delay runs no user APC", NULL);
    st = delay(KernelMode, 1, 1, NULL);
    snprintf(detail, sizeof detail, "status 0x%08X, %d run", st, s_n);
    check(st == 0 && s_n == 0, "a kernel-mode alertable delay runs no user APC", detail);
    g_ebx = 0x1234u;
    g_esi = 0x5678u;
    st = delay(UserMode, 1, 10000, &took);
    snprintf(detail, sizeof detail, "status 0x%08X, %d run, %.2f s", st, s_n, took);
    check(st == 0xC0u && took < 1.0, "an alertable user-mode delay returns STATUS_USER_APC at once",
          detail);
    check(s_n == 2 && s_log[0].who == R_USER_A && s_log[1].who == R_USER_B,
          "both APCs ran, in the order queued", detail);
    check(s_log[0].a[0] == 11 && s_log[0].a[1] == 12 && s_log[0].a[2] == 13,
          "ApcRoutine(Argument1, Argument2, Argument3)", NULL);
    check(g_ebx == 0x1234u && g_esi == 0x5678u, "the waiter's registers are put back", NULL);
    st = delay(UserMode, 1, 1, NULL);
    check(st == 0 && s_n == 2, "the next alertable delay finds none and times out", NULL);

    s_n = 0;
    queue_self(R_USER_A, 1, 2, 3);
    {
        uint32_t args[4] = { 0, UserMode, 1, TIME_VA };
        int64_t t = -10000LL * 10000;
        memcpy(mem + TIME_VA, &t, 8);
        st = call(S_WAITEX, args, 4, &popped);
    }
    snprintf(detail, sizeof detail, "status 0x%08X, %d run", st, s_n);
    check(st == 0xC0u && s_n == 1, "NtWaitForSingleObjectEx(alertable, UserMode) too", detail);
    check(popped == 20, "ordinal 234 pops its four arguments", NULL);

    /* ---- KeInitializeApc / KeInsertQueueApc ---- */
    s_n = 0;
    memset(mem + KAPC_VA, 0xCC, 0x28);
    {
        uint32_t init[7] = { KAPC_VA, 0, R_KERNEL, 0, R_NORMAL, 0 /* KernelMode */, 0x66 };
        uint32_t ins[4] = { KAPC_VA, 0x61, 0x62, 0 };
        call(S_INIT_APC, init, 7, &popped);
        snprintf(detail, sizeof detail, "popped %u", popped);
        check(popped == 32, "KeInitializeApc pops its seven arguments", detail);
        check(G8(KAPC_VA) == 18 && G8(KAPC_VA + 2) == 0 && G8(KAPC_VA + 3) == 0
                  && G32(KAPC_VA + 0x10) == R_KERNEL && G32(KAPC_VA + 0x18) == R_NORMAL
                  && G32(KAPC_VA + 0x1C) == 0x66,
              "and fills the KAPC (type, mode, routines, context)", NULL);
        st = call(S_INSERT_APC, ins, 4, &popped);
        snprintf(detail, sizeof detail, "status %u, %d run", st, s_n);
        check(st == 1 && s_n == 2 && s_log[0].who == R_KERNEL && s_log[1].who == R_NORMAL,
              "a kernel APC for this thread runs at insert: KernelRoutine, NormalRoutine",
              detail);
        check(s_log[0].a[0] == KAPC_VA && s_log[0].a[1] == KAPC_VA + 0x18
                  && s_log[0].a[2] == KAPC_VA + 0x1C,
              "KernelRoutine(Apc, &NormalRoutine, &NormalContext, ...)", NULL);
        check(s_log[1].a[0] == 0x77 && s_log[1].a[1] == 0x61 && s_log[1].a[2] == 0x62,
              "NormalRoutine(context as KernelRoutine left it, SysArg1, SysArg2)", NULL);
        check(popped == 20 && G8(KAPC_VA + 3) == 0, "ordinal 118 pops 4 arguments; not left inserted",
              NULL);
    }
    s_n = 0;
    {
        uint32_t init[7] = { KAPC_VA, 0, 0, 0, R_USER_A, 1 /* UserMode */, 0x41 };
        uint32_t ins[4] = { KAPC_VA, 0x42, 0x43, 0 };
        call(S_INIT_APC, init, 7, NULL);
        st = call(S_INSERT_APC, ins, 4, NULL);
        check(st == 1 && s_n == 0 && G8(KAPC_VA + 3) == 1,
              "a user KAPC is queued, not run, and marked inserted", NULL);
        st = call(S_INSERT_APC, ins, 4, NULL);
        check(st == 0, "inserting it again is refused (FALSE)", NULL);
        st = delay(UserMode, 1, 10000, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X, %d run", st, s_n);
        check(st == 0xC0u && s_n == 1 && s_log[0].a[0] == 0x41 && s_log[0].a[1] == 0x42,
              "it runs at the alertable wait: NormalRoutine(ctx, SysArg1, SysArg2)", detail);
    }

    /* ---- a file read's completion routine ---- */
    s_n = 0;
    h = open_file(0);
    check(h != 0, "NtCreateFile opens the stand-in disc file", NULL);
    if (h) {
        uint32_t args[8] = { h, 0, R_IO, 0x1010, IOSB_VA, BUF_VA, 16, OFFSET_VA };
        G32(OFFSET_VA) = 4;
        G32(OFFSET_VA + 4) = 0;
        call(S_READ, args, 8, NULL);
        snprintf(detail, sizeof detail, "byte %u, %d run", mem[BUF_VA], s_n);
        check(mem[BUF_VA] == 4 && s_n == 0,
              "NtReadFile: data read, its ApcRoutine not run before it returns", detail);
        st = delay(UserMode, 1, 10000, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X, %d run", st, s_n);
        check(st == 0xC0u && s_n == 1 && s_log[0].who == R_IO,
              "the next alertable wait runs it and returns STATUS_USER_APC", detail);
        check(s_log[0].a[0] == 0x1010 && s_log[0].a[1] == IOSB_VA && s_log[0].a[2] == 0,
              "as ApcRoutine(ApcContext, IoStatusBlock, 0)", NULL);
    }

    /* ---- from another thread, into a waiting one ---- */
    s_n = 0;
    {
        HANDLE t = CreateThread(NULL, 0, other_thread, NULL, 0, NULL);
        st = delay(UserMode, 1, 10000, &took);
        snprintf(detail, sizeof detail, "status 0x%08X, %d run, %.2f s", st, s_n, took);
        check(st == 0xC0u && s_n == 1 && took < 5.0,
              "an APC from another thread ends an alertable delay early", detail);
        check(s_n == 1 && s_log[0].tid == s_main_tid && s_log[0].a[0] == 0x50,
              "and runs on the waiting thread", NULL);
        if (t) {
            WaitForSingleObject(t, INFINITE);
            CloseHandle(t);
        }
    }

    /* ---- from another thread, into an alertable object wait ----
     * Only the delay had a wake-up: NtWaitForSingleObjectEx on an event
     * nobody sets slept its whole timeout (Xrecomp f143e54f). */
    {
        uint32_t ev_args[4] = { EVENT_VA, 0, 1 /* synchronization */, 0 };
        call(S_CREATE_EVENT, ev_args, 4, NULL);
    }
    for (i = 0; i < 2; i++) {
        HANDLE t;
        int64_t tm = -10000LL * 10000;
        s_n = 0;
        memcpy(mem + TIME_VA, &tm, 8);
        t = CreateThread(NULL, 0, other_thread, NULL, 0, NULL);
        {
            double t0 = now_s();
            if (i == 0) {
                uint32_t args[4] = { G32(EVENT_VA), UserMode, 1, TIME_VA };
                st = call(S_WAITEX, args, 4, NULL);
            } else {
                uint32_t args[6] = { 1, HLIST_VA, 1 /* WaitAny */, UserMode, 1, TIME_VA };
                G32(HLIST_VA) = G32(EVENT_VA);
                st = call(S_WAIT_MULTI, args, 6, NULL);
            }
            took = now_s() - t0;
        }
        snprintf(detail, sizeof detail, "status 0x%08X, %d run, %.2f s", st, s_n, took);
        check(st == 0xC0u && s_n == 1 && took < 5.0 && s_log[0].tid == s_main_tid,
              i == 0 ? "an APC from another thread ends NtWaitForSingleObjectEx early"
                     : "and NtWaitForMultipleObjectsEx (wait any)", detail);
        if (t) {
            WaitForSingleObject(t, INFINITE);
            CloseHandle(t);
        }
    }
    {
        /* The event itself still ends such a wait with its own status. */
        uint32_t args[4] = { G32(EVENT_VA), UserMode, 1, TIME_VA };
        int64_t tm = -1LL * 10000;
        memcpy(mem + TIME_VA, &tm, 8);
        st = call(S_WAITEX, args, 4, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == 0x102u, "an alertable wait with nothing queued times out", detail);
    }

    /* ---- a failed read completes nothing ----
     * The I/O manager does not write the status block, set the event or
     * queue the APC of a request that fails before it is pended; the error
     * is the call's return value (Xrecomp 4174c70c, dimitris-lagos 3f83919e). */
    h = open_file(0);
    if (h) {
        uint32_t ev = G32(EVENT_VA);
        uint32_t args[8] = { h, ev, R_IO, 0x2020, IOSB_VA, BUF_VA, 16, OFFSET_VA };
        uint32_t wargs[4] = { ev, UserMode, 0, TIME_VA };
        int64_t zero = 0;
        s_n = 0;
        G32(OFFSET_VA) = 4096;            /* past the 64-byte file's end */
        G32(OFFSET_VA + 4) = 0;
        G32(IOSB_VA) = 0x12345678u;
        G32(IOSB_VA + 4) = 0x9ABCDEF0u;
        st = call(S_READ, args, 8, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X", st);
        check(st == 0xC0000011u, "NtReadFile past the end returns STATUS_END_OF_FILE", detail);
        snprintf(detail, sizeof detail, "IOSB %08X %08X", G32(IOSB_VA), G32(IOSB_VA + 4));
        check(G32(IOSB_VA) == 0x12345678u && G32(IOSB_VA + 4) == 0x9ABCDEF0u,
              "and leaves its IO_STATUS_BLOCK untouched", detail);
        memcpy(mem + TIME_VA, &zero, 8);
        st = call(S_WAITEX, wargs, 4, NULL);
        snprintf(detail, sizeof detail, "wait 0x%08X", st);
        check(st == 0x102u, "its event is not set", detail);
        st = delay(UserMode, 1, 1, NULL);
        snprintf(detail, sizeof detail, "status 0x%08X, %d run", st, s_n);
        check(st == 0 && s_n == 0, "its ApcRoutine is not queued", detail);
    }

#if defined(_WIN32)
    DeleteFileA(file);
    RemoveDirectoryA(dir);
#else
    unlink(file);
    rmdir(dir);
#endif
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

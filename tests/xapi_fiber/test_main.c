/*
 * XAPI fibers on host coroutines (src/kernel/xapi_fiber.c), driven the way
 * a recompiled title drives them: guest records and first frames built as
 * XAPI's CreateFiber builds them, the thread's own fiber as
 * ConvertThreadToFiber leaves it, and C functions standing in for the
 * recompiled routines, which call SwitchToFiber's hooked body the way
 * tools/recomp --host-overrides emits it.
 *
 * Cases:
 *  - the thread switches to fiber A, which was never run: A starts from its
 *    CreateFiber frame through the startup routine, with its FiberData;
 *  - A and B ping-pong, each keeping its own guest registers (ebx, esi,
 *    edi, ebp, an x87 value, xmm0) and its own fs:[0] across every switch;
 *  - each switch leaves the guest bookkeeping as XAPI's would: the current
 *    fiber in TLS, the outgoing record's +0xC pointing at the five saved
 *    values, the call's frame popped (ret 4);
 *  - the native jump stacks are per fiber: B cannot reach A's C++ catch
 *    anchor, and A's still works after B armed its own;
 *  - back on the thread's own fiber, its registers and fs:[0] are as they
 *    were and the order of events is the expected one;
 *  - SwitchToFiber to the current fiber only pops the frame; DeleteFiber's
 *    pre-hook frees the host side and declines, so the recompiled body
 *    frees the guest stack.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*recomp_func_t)(void);

extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi;
extern RECOMP_TLS uint32_t g_ebp, g_seh_ebp;
extern RECOMP_TLS int g_fp_top;
extern RECOMP_TLS double g_fp_stack[8];
extern RECOMP_TLS RecompXmm g_xmm0;
extern RECOMP_TLS uint32_t g_eh_target;
extern ptrdiff_t g_xbox_mem_offset;

int xapi_fiber_switch(uint32_t tls_index_va, uint32_t current_offset);
int xapi_fiber_delete(void);
jmp_buf *recomp_eh_anchor(uint32_t frame_va);
int recomp_eh_continue(uint32_t target, uint32_t frame_va);

/* Guest layout of the test. */
#define FS_VA        0x00001000u   /* the thread's TIB */
#define TLS_INDEX_VA 0x00002000u   /* the image's TLS index: -1 */
#define TLS_VA       0x00003000u   /* the thread's TLS block */
#define CUR_OFF      0x0000000Cu   /* XAPI's current-fiber variable in it */
#define THREAD_REC   0x00004000u   /* ConvertThreadToFiber's record */
#define STARTUP_VA   0x00011000u   /* XapiFiberStartup stand-in */
#define ROUTINE_A    0x00012000u
#define ROUTINE_B    0x00013000u
#define STACK_TOP    0x00080000u   /* the thread's guest stack */
#define A_TOP        0x00100000u   /* fiber stacks, as MmCreateKernelStack */
#define B_TOP        0x00140000u
#define REC(top)     ((top) - 0x10u)

static uint8_t *s_mem;
static int failures;
static char s_log[256];

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static uint32_t rd32(uint32_t va) { uint32_t v; memcpy(&v, s_mem + va, 4); return v; }
static void wr32(uint32_t va, uint32_t v) { memcpy(s_mem + va, &v, 4); }
static void push(uint32_t v) { g_esp -= 4; wr32(g_esp, v); }
static void note(const char *s) { strncat(s_log, s, sizeof s_log - strlen(s_log) - 1); }

/* The record and first frame CreateFiber builds (XDK 5849's layout):
 * +0 FiberData, +4 StackBase, +8 StackLimit, +0xC saved esp; below it the
 * start routine, the startup routine twice with zeros between, four zero
 * registers and fs:[0] = -1. */
static uint32_t create_fiber(uint32_t top, uint32_t routine, uint32_t data)
{
    uint32_t rec = REC(top), sp = rec - 4;
    wr32(rec + 0, data);
    wr32(rec + 4, top);
    wr32(rec + 8, top - 0x4000u);
    wr32(sp, routine);
    sp -= 4; wr32(sp, STARTUP_VA);
    sp -= 4; wr32(sp, 0);
    sp -= 4; wr32(sp, STARTUP_VA);
    sp -= 4; wr32(sp, 0);
    sp -= 4; wr32(sp, 0);
    sp -= 4; wr32(sp, 0);
    sp -= 4; wr32(sp, 0);
    sp -= 4; wr32(sp, 0xFFFFFFFFu);
    wr32(rec + 0xC, sp);
    return rec;
}

/* SwitchToFiber's recompiled body as --host-overrides emits it, and a call
 * to it as a recompiled caller makes one (argument, return address). */
static void SwitchToFiber_body(void)
{
    if (xapi_fiber_switch(TLS_INDEX_VA, CUR_OFF)) return; /* host override */
    fprintf(stderr, "the override declined\n");
    abort();
}

static void call_switch(uint32_t fiber, uint32_t ret_va)
{
    push(fiber);
    push(ret_va);
    SwitchToFiber_body();
}

static void DeleteFiber_body(void)
{
    if (xapi_fiber_delete()) return;
    g_esp += 8;                         /* the body: MmDeleteKernelStack; ret 4 */
}

/* Fiber routines (stand-ins for recompiled code). */
static int s_a_data_ok, s_b_data_ok, s_regs_ok = 1, s_esp_ok = 1, s_fs_ok = 1;
static int s_b_sees_a_anchor = -1, s_a_anchor_after = 0;
static uint32_t s_rec_a, s_rec_b;

static void routine_a(void)
{
    uint32_t esp0, ret;
    double st0;
    s_a_data_ok = rd32(g_esp + 4) == 0xDA7A000Au;
    note("A1 ");
    g_ebx = 0xA1u; g_esi = 0xA2u; g_edi = 0xA3u; g_ebp = 0xA4u;
    g_fp_top = 7; g_fp_stack[7] = 1.5; g_xmm0.u[0] = 0xAAAA0000u;
    wr32(FS_VA + 0, 0x000A0F00u);
    esp0 = g_esp;
    ret = 0;
    if (setjmp(*recomp_eh_anchor(0x00090000u)) == 0) {
        call_switch(s_rec_b, 0x0001200Au);
        st0 = g_fp_stack[g_fp_top & 7];
        if (g_ebx != 0xA1u || g_esi != 0xA2u || g_edi != 0xA3u || g_ebp != 0xA4u
            || st0 != 1.5 || g_xmm0.u[0] != 0xAAAA0000u)
            s_regs_ok = 0;
        if (g_esp != esp0) s_esp_ok = 0;
        if (rd32(FS_VA + 0) != 0x000A0F00u) s_fs_ok = 0;
        note("A2 ");
        /* B armed an anchor of its own meanwhile; A's is still here. */
        recomp_eh_continue(0x77u, 0x00090000u);
        ret = 1;                        /* not reached when the anchor works */
    } else {
        s_a_anchor_after = g_eh_target == 0x77u;
    }
    (void)ret;
    call_switch(s_rec_b, 0x00012010u);
    if (g_esp != esp0) s_esp_ok = 0;
    note("A3 ");
    call_switch(THREAD_REC, 0x00012020u);
    fprintf(stderr, "fiber A resumed after its last switch\n");
    abort();
}

static void routine_b(void)
{
    uint32_t esp0;
    s_b_data_ok = rd32(g_esp + 4) == 0xDA7A000Bu;
    note("B1 ");
    g_ebx = 0xB1u; g_esi = 0xB2u; g_edi = 0xB3u; g_ebp = 0xB4u;
    g_fp_top = 6; g_fp_stack[6] = -2.25; g_xmm0.u[0] = 0xBBBB0000u;
    wr32(FS_VA + 0, 0x000B0F00u);
    esp0 = g_esp;
    s_b_sees_a_anchor = recomp_eh_continue(0x1u, 0x00090000u);   /* 0: not found */
    if (setjmp(*recomp_eh_anchor(0x00130000u)) == 0) {
        call_switch(s_rec_a, 0x0001300Au);
    }
    if (g_ebx != 0xB1u || g_esi != 0xB2u || g_edi != 0xB3u || g_ebp != 0xB4u
        || g_fp_stack[g_fp_top & 7] != -2.25 || g_xmm0.u[0] != 0xBBBB0000u)
        s_regs_ok = 0;
    if (g_esp != esp0) s_esp_ok = 0;
    if (rd32(FS_VA + 0) != 0x000B0F00u) s_fs_ok = 0;
    note("B2 ");
    call_switch(s_rec_a, 0x00013010u);
    fprintf(stderr, "fiber B resumed after its last switch\n");
    abort();
}

/* XapiFiberStartup's stand-in: [esp+4] is the start routine; it is called
 * with the current fiber's FiberData, as XAPI's does. */
static void startup(void)
{
    uint32_t routine = rd32(g_esp + 4);
    uint32_t fiber = rd32(TLS_VA + CUR_OFF);
    push(rd32(fiber + 0));
    push(0x00011020u);
    if (routine == ROUTINE_A) routine_a();
    else if (routine == ROUTINE_B) routine_b();
    fprintf(stderr, "a fiber routine returned\n");
    abort();
}

recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va)
{
    return xbox_va == STARTUP_VA ? startup : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

int main(void)
{
    uint32_t esp0, saved;
    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(__ANDROID__)
    printf("xapi_fiber: no host coroutines on Android; skipped\n");
    return 0;
#endif
    s_mem = (uint8_t *)calloc(1, 0x00200000u);
    if (!s_mem) return 1;
    g_xbox_mem_offset = (ptrdiff_t)(uintptr_t)s_mem;
    g_fs_base = FS_VA;
    wr32(FS_VA + 0, 0x00077770u);             /* the thread's exception list */
    wr32(FS_VA + 4, STACK_TOP);               /* StackBase */
    wr32(TLS_INDEX_VA, 0xFFFFFFFFu);          /* -1: one dword below StackBase */
    wr32(STACK_TOP - 4, TLS_VA);
    wr32(THREAD_REC + 0, 0xDA7A0000u);        /* ConvertThreadToFiber */
    wr32(TLS_VA + CUR_OFF, THREAD_REC);
    s_rec_a = create_fiber(A_TOP, ROUTINE_A, 0xDA7A000Au);
    s_rec_b = create_fiber(B_TOP, ROUTINE_B, 0xDA7A000Bu);

    printf("XAPI fibers on host coroutines:\n");

    /* Switching to the current fiber only pops the call. */
    g_esp = STACK_TOP - 0x100u;
    esp0 = g_esp;
    call_switch(THREAD_REC, 0x00010008u);
    check(g_esp == esp0 && rd32(TLS_VA + CUR_OFF) == THREAD_REC,
          "SwitchToFiber(current) pops its frame and changes nothing");

    g_ebx = 0x51u; g_esi = 0x52u; g_edi = 0x53u; g_ebp = 0x54u;
    g_fp_top = 0; g_xmm0.u[0] = 0x55550000u;
    call_switch(s_rec_a, 0x00010010u);

    check(strcmp(s_log, "A1 B1 A2 B2 A3 ") == 0, "A and B ran in turn, then the thread again");
    check(s_a_data_ok && s_b_data_ok, "each fiber started with its FiberData");
    check(s_regs_ok, "each fiber kept its own guest registers across switches");
    check(s_esp_ok, "every switch returned with the call's frame popped (ret 4)");
    check(s_fs_ok, "each fiber kept its own fs:[0]");
    check(g_ebx == 0x51u && g_esi == 0x52u && g_edi == 0x53u && g_ebp == 0x54u
          && g_xmm0.u[0] == 0x55550000u, "the thread's own registers came back");
    check(g_esp == esp0, "the thread's stack pointer came back");
    check(rd32(FS_VA + 0) == 0x00077770u, "the thread's fs:[0] came back");
    check(rd32(TLS_VA + CUR_OFF) == THREAD_REC, "XAPI's current fiber is the thread's again");
    saved = rd32(s_rec_a + 0xC);
    check(saved >= A_TOP - 0x10000u && saved < A_TOP
          && rd32(saved + 16) == 0xA4u && rd32(saved + 4) == 0xA1u
          && rd32(saved + 0) == 0x000A0F00u,
          "A's record +0xC points at its five saved values, as XAPI's");
    check(s_b_sees_a_anchor == 0, "B could not reach A's native catch anchor");
    check(s_a_anchor_after, "A's anchor still worked after B armed its own");

    /* DeleteFiber: the host side goes, the body still runs. */
    esp0 = g_esp;
    push(s_rec_b); push(0x00010020u);
    DeleteFiber_body();
    check(g_esp == esp0, "DeleteFiber's pre-hook declined and the body ran");

    if (failures)
        printf("\n%d failure(s)\n", failures);
    else
        printf("\nall passed\n");
    return failures ? 1 : 0;
}

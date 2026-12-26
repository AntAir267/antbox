/*
 * D3D's timer callback at a short period, through the real threads.
 *
 * D3DDevice_SetTimerCallback refuses a time already past, so a title that
 * schedules its next tick from the callback stops for good once a callback
 * comes a period late. The alarm it writes from the callback is a plain store
 * to the NV2A's registers, and the timer thread only looked at it on its next
 * wake: the next vblank, a kernel timer or its 10 ms cap. A 3 ms tick was
 * refused at its second or third callback. The console raises the alarm when
 * TIME reaches it.
 *
 * The ISR and DPC below stand in for the XDK's (CMiniport::Isr, Dpc,
 * ServiceTimerInterrupt), with the same register accesses.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "nv2a_ptimer.h"
#include "platform/host_time.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef void (*recomp_func_t)(void);
extern RECOMP_TLS uint32_t g_esp, g_eax;
extern ptrdiff_t g_xbox_mem_offset;
extern recomp_func_t recomp_lookup_kernel(uint32_t);

#define BASE    0x00010000u
#define THUNKS  (BASE + 0xA00)
#define KINT    (BASE + 0xB00)
#define DPC     (BASE + 0xC00)
#define TIMER   (BASE + 0xC40)
#define ISR_FN  0x00011000u
#define DPC_FN  0x00011100u
#define G32(va) (*(volatile uint32_t *)((uintptr_t)(va) + g_xbox_mem_offset))
#define REG(o)  G32(0xFD000000u + (o))
#define MS 1000000ull

enum { K_INIT_DPC, K_INIT_INT, K_CONNECT, K_INSERT, K_INIT_TIMER, K_SET_TIMER, K_REMOVE, K_COUNT };
static const uint32_t k_ord[K_COUNT] = { 107, 109, 98, 119, 113, 149, 137 };

/* Atomic: the DPC runs on the timer thread while main sets a chain up. */
static _Atomic uint64_t s_period, s_target, s_worst, s_early;
static volatile LONG s_stall_at;     /* the callback at this tick runs 20 ms late */
static volatile LONG s_ticks, s_over, s_refused;

static int s_mode_isr, s_plain;      /* `cancel` and `nogpu` below */
static _Atomic int s_isr_n, s_isr_late, s_dpc_n;
static void set_callback(uint64_t at);

static uint32_t kcall(int k, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e,
                      uint32_t f, uint32_t g)
{
    const uint32_t v[8] = { 0xBEEF0001u, a, b, c, d, e, f, g };
    uint32_t esp = g_esp;
    int i;

    g_esp -= 64;
    for (i = 0; i < 8; i++) G32(g_esp + 4u * (uint32_t)i) = v[i];
    recomp_lookup_kernel(G32(THUNKS + 4u * (uint32_t)k))();
    g_esp = esp;
    return g_eax;
}

/* The GPU window's allocation fails in `nogpu` (linked with --wrap). */
static int s_gpu_refused;
extern LPVOID __real_VirtualAlloc(LPVOID, SIZE_T, DWORD, DWORD);
LPVOID __wrap_VirtualAlloc(LPVOID at, SIZE_T size, DWORD type, DWORD protect);
LPVOID __wrap_VirtualAlloc(LPVOID at, SIZE_T size, DWORD type, DWORD protect)
{
    if (s_plain && size == 0x1000000 && at && !s_gpu_refused) {
        s_gpu_refused = 1;
        return NULL;
    }
    return __real_VirtualAlloc(at, size, type, protect);
}

static void isr(void)                /* BOOLEAN Isr(PKINTERRUPT, PVOID) */
{
    if (s_mode_isr) {
        /* The next alarm written between the timer thread's look at the
         * alarm and its drain, which finds only a cancelled DPC. */
        uint64_t now = xbox_GuestNowNs();
        if ((REG(NV2A_PMC_INTR_0_OFF) & NV2A_PMC_INTR_PTIMER) && !s_over) {
            if (now > s_target + 2 * MS) s_isr_late++;
            s_isr_n++;
            REG(NV2A_PTIMER_INTR_0) = 1;
            s_target = now + 3 * MS;
            set_callback(s_target);
            kcall(K_INSERT, DPC, 0, 0, 0, 0, 0, 0);
            kcall(K_REMOVE, DPC, 0, 0, 0, 0, 0, 0);
        }
        g_eax = 1;
        g_esp += 12;
        return;
    }
    kcall(K_INSERT, DPC, 0, 0, 0, 0, 0, 0);
    g_eax = 1;
    g_esp += 12;
}

/* SetTimerCallback: refuse a time already past, else TIME + the delay. */
static void set_callback(uint64_t at)
{
    uint64_t now = xbox_GuestNowNs();

    if (at <= now) {
        InterlockedIncrement(&s_refused);
        s_over = 1;
        return;
    }
    REG(NV2A_PTIMER_ALARM_0) = REG(NV2A_PTIMER_TIME_0) + (uint32_t)(at - now);
    REG(NV2A_PTIMER_INTR_EN_0) = 1;
}

static void dpc(void)
{
    s_dpc_n++;
    if (s_plain) { g_esp += 20; return; }
    if (REG(NV2A_PMC_INTR_0_OFF) & NV2A_PMC_INTR_PTIMER) {
        REG(NV2A_PTIMER_INTR_0) = 1;
        if (!s_over) {               /* the title's callback */
            uint64_t now = xbox_GuestNowNs();
            if (now > s_target && now - s_target > s_worst) s_worst = now - s_target;
            if (now < s_target && s_target - now > s_early) s_early = s_target - now;
            InterlockedIncrement(&s_ticks);
            if (s_ticks == s_stall_at) Sleep(20);
            s_target += s_period;
            set_callback(s_target);
        }
    }
    g_esp += 20;
}

recomp_func_t recomp_lookup(uint32_t va);
recomp_func_t recomp_lookup(uint32_t va)
{
    return va == ISR_FN ? isr : va == DPC_FN ? dpc : NULL;
}
recomp_func_t recomp_lookup_manual(uint32_t va);
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }

int main(int argc, char **argv)
{
    static unsigned char xbe[1 << 20];
    FILE *f = fopen(argc > 1 ? argv[1] : "tools/conformance/test.xbe", "rb");
    size_t n = f ? fread(xbe, 1, sizeof xbe, f) : 0;
    static const unsigned period_ms[] = { 3, 7, 16 };
    const char *mode = argc > 2 ? argv[2] : "";
    int failures = 0;
    unsigned i;

    setvbuf(stdout, NULL, _IONBF, 0);
    s_plain = !strcmp(mode, "nogpu");
    if (!n || !xbox_MemoryLayoutInit(xbe, n)) return 2;
    if (s_plain && (!s_gpu_refused || mprotect((void *)(0xFD000000u + (uintptr_t)g_xbox_mem_offset),
                                               0x1000000, PROT_NONE))) return 2;
    fclose(f);
    for (i = 0; i < K_COUNT; i++) G32(THUNKS + 4 * i) = 0x80000000u | k_ord[i];
    G32(THUNKS + 4 * K_COUNT) = 0;
    xbox_kernel_set_thunk_address(THUNKS, K_COUNT + 1);
    xbox_kernel_bridge_init();
    g_esp = XBOX_STACK_TOP - 0x1000;

    kcall(K_INIT_DPC, DPC, DPC_FN, 0, 0, 0, 0, 0);
    if (s_plain) {                   /* a title with no NV2A interrupt runs a DPC */
        kcall(K_INIT_TIMER, TIMER, 0, 0, 0, 0, 0, 0);
        kcall(K_SET_TIMER, TIMER, (uint32_t)-10000, 0xFFFFFFFFu, 0, 0, 0, 0);
        for (i = 0; i < 20; i++) { kcall(K_INSERT, DPC, 0, 0, 0, 0, 0, 0); Sleep(10); }
        printf("no GPU window: %d DPCs ran\n", s_dpc_n);
        fflush(NULL);
        _exit(s_dpc_n ? 0 : 1);
    }
    kcall(K_INIT_INT, KINT, ISR_FN, 0, 3, 3, 0, 0);
    kcall(K_CONNECT, KINT, 0, 0, 0, 0, 0, 0);
    kcall(K_INIT_TIMER, TIMER, 0, 0, 0, 0, 0, 0);
    kcall(K_SET_TIMER, TIMER, (uint32_t)-10000, 0xFFFFFFFFu, 0, 0, 0, 0);  /* the timer thread is up */
    Sleep(50);

    if (!strcmp(mode, "cancel")) {
        s_mode_isr = 1;
        s_target = xbox_GuestNowNs() + 3 * MS;
        set_callback(s_target);
        Sleep(1500);
        s_over = 1;
        printf("alarm beside a cancelled DPC: %d raised, %d over 2 ms late, %d DPCs ran\n",
               s_isr_n, s_isr_late, s_dpc_n);
        fflush(NULL);
        _exit(s_isr_n > 100 && s_isr_late * 4 < s_isr_n && !s_dpc_n ? 0 : 1);
    }
    if (argc > 2) {                  /* stall: the CTest entry reads the log */
        s_stall_at = 50;
        s_period = 8 * MS;
        s_target = xbox_GuestNowNs() + s_period;
        set_callback(s_target);
        Sleep(1000);
        /* And again: the same cause is said once. */
        s_stall_at = 100;
        s_over = 0;
        s_target = xbox_GuestNowNs() + s_period;
        set_callback(s_target);
        Sleep(1000);
        printf("stalled: %ld ticks, %ld refused\n", (long)s_ticks, (long)s_refused);
        fflush(NULL);
        _exit(s_ticks == 100 && s_refused == 2 ? 0 : 1);
    }
    for (i = 0; i < 3; i++) {
        const LONG want = (LONG)(1500 / period_ms[i]);
        int ok = 0, tries;

        /* Up to three tries: a loaded host can hold any thread up for more than
         * 3 ms. The fault this is for stopped every chain within a few ticks. */
        for (tries = 0; !ok && tries < 3; tries++) {
            s_period = period_ms[i] * MS;
            s_ticks = s_refused = 0;
            s_worst = s_early = 0;
            s_over = 0;
            s_target = xbox_GuestNowNs() + s_period;
            set_callback(s_target);
            Sleep(1500);
            s_over = 1;              /* a callback already past its check is done by then */
            Sleep(100);
            REG(NV2A_PTIMER_INTR_EN_0) = 0;
            Sleep(20);
            ok = !s_refused && s_ticks >= want - 3 && s_early < 2 * MS;
            printf("  %2u ms chain: %ld of about %ld ticks, %ld refused, worst %.2f ms late,"
                   " %.2f early  %s\n", period_ms[i], (long)s_ticks, (long)want, (long)s_refused,
                   (double)s_worst / 1e6, (double)s_early / 1e6, ok ? "PASS" : "not kept");
        }
        failures += !ok;
    }
    printf("kernel_timer_callback_posix: %s\n", failures ? "FAILED" : "all passed");
    fflush(NULL);
    _exit(failures ? 1 : 0);
}

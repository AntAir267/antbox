/*
 * The OHCI controller answers the driver when it fills a list, not on its
 * next tick.
 *
 * A real controller serves the control list within the frame the driver
 * fills it (1 ms) and writes the done queue back at the end of that frame.
 * The model's thread looked every 4 ms, and after a done queue it waited for
 * another tick past the driver's acknowledgement. Recompiled code is far
 * faster than the console, so a title could queue many transfers before the
 * first completed. Mercenaries (XDK 5849) rumbles one pad on every poll with
 * the same XINPUT_FEEDBACK, at times ten polls in three milliseconds: XPP ran
 * out of control descriptors, parked the request, then queued it behind
 * itself and looped at DISPATCH_LEVEL for good.
 *
 * Here: a pad on the root hub, a control endpoint at the default address in
 * the contiguous window, and twenty SETUP transfers in a row, each queued
 * right after the previous one was retired and acknowledged (acknowledged
 * under the one-CPU gate, as XPP's ISR does). On the tick alone that is a
 * tick per transfer, about 80 ms (measured: 81 ms); with the wake it is a
 * thread wake per transfer. The frame number moves only on the tick.
 */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "ohci.h"
#include "platform/host_time.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define setenv(k, v, o) _putenv_s((k), (v))
#endif

/* Supplied by recompiled game code in a real build; nothing here calls one. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define HcControl          0x04
#define HcCommandStatus    0x08
#define HcInterruptStatus  0x0C
#define HcInterruptEnable  0x10
#define HcInterruptDisable 0x14
#define HcHCCA             0x18
#define HcControlHeadED    0x20
#define HcRhPortStatus1    0x54

#define INTR_WDH   0x00000002u
#define INTR_RHSC  0x00000040u
#define INTR_MIE   0x80000000u

/* Guest memory in the contiguous window, where XPP builds its own. */
#define HCCA_VA    0x80100000u         /* 256-byte aligned */
#define ED_VA      0x80100200u
#define TD_VA      0x80100300u         /* two: the transfer and the tail */
#define BUF_VA     0x80100400u

#define TRANSFERS  20
#define BUDGET_MS  40                  /* half of 20 ticks */

static int failures;
static uint8_t *s_mem;

static void check(int ok, const char *what, const char *detail)
{
    printf("  %-56s %s%s%s\n", what, ok ? "PASS" : "FAIL",
           detail && !ok ? " -- " : "", detail && !ok ? detail : "");
    if (!ok) failures++;
}

static volatile uint32_t *g32(uint32_t va)
{
    return (volatile uint32_t *)(s_mem + va);
}

static void reg_w(uint32_t off, uint32_t v)
{
    xbox_OhciDirect(XBOX_OHCI0_BASE + off, 4, 1, &v);
}

static uint32_t reg_r(uint32_t off)
{
    uint32_t v = 0;
    xbox_OhciDirect(XBOX_OHCI0_BASE + off, 4, 0, &v);
    return v;
}

static double now_ms(void)
{
    return (double)xbox_HostNowNs() / 1e6;
}

static void put32(unsigned char *b, uint32_t off, uint32_t v)
{
    memcpy(b + off, &v, 4);
}

static unsigned char *load_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf = NULL;
    long n;

    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0) {
        rewind(f);
        buf = malloc((size_t)n);
        if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
            free(buf);
            buf = NULL;
        }
        *len = (size_t)n;
    }
    fclose(f);
    return buf;
}

/* One SETUP stage on the control endpoint: GET_DESCRIPTOR(device, 8).
 *
 * Queued as a driver must queue it (OHCI 1.0a, 5.2.8.2): the empty TD at
 * TailP becomes the transfer, a new empty TD follows it, and TailP moves.
 * HeadP belongs to the controller while the endpoint runs. */
static uint32_t s_tail = TD_VA;

static void queue_setup(void)
{
    static const uint8_t setup[8] = { 0x80, 0x06, 0x00, 0x01, 0, 0, 8, 0 };
    uint32_t td = s_tail;
    uint32_t next = (td == TD_VA) ? TD_VA + 0x20 : TD_VA;

    memcpy((void *)(s_mem + BUF_VA), setup, sizeof setup);
    *g32(next + 0) = *g32(next + 4) = *g32(next + 8) = *g32(next + 12) = 0;
    *g32(td + 0)  = 0xF0000000u | (0u << 19);   /* CC not accessed, SETUP */
    *g32(td + 4)  = BUF_VA;
    *g32(td + 8)  = next;
    *g32(td + 12) = BUF_VA + 7;
    s_tail = next;
    *g32(ED_VA + 4) = next;                     /* TailP */
    reg_w(HcCommandStatus, 0x2u);               /* ControlListFilled */
}

static int retired(void)
{
    return (*g32(ED_VA + 8) & ~0xFu) == s_tail;
}

int main(int argc, char **argv)
{
    size_t xbe_len = 0;
    unsigned char *xbe;
    char detail[128];
    double t0, worst = 0, total;
    uint32_t frame0, frame1;
    int i, done = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    xbe = argc > 1 ? load_file(argv[1], &xbe_len) : NULL;
    if (!xbe || xbe_len < 0x1000) {
        fprintf(stderr, "usage: %s test.xbe (tools/conformance/mkxbe.py)\n",
                argv[0]);
        return 2;
    }
    /* A TLS directory in the header page, as kernel_thread_identity_posix
     * patches one: the controller thread runs guest code (the ISR), so it
     * takes a TIB, and xbox_AllocThreadTib needs an image with TLS. */
    put32(xbe, 0x12C, 0x10800);                 /* TLS directory */
    put32(xbe, 0x800, 0x10900);                 /* raw data start */
    put32(xbe, 0x804, 0x10920);                 /*          end */
    put32(xbe, 0x808, 0x10940);                 /* index */
    put32(xbe, 0x80C, 0);                       /* no callbacks */
    put32(xbe, 0x810, 16);                      /* zero fill */
    /* Before anything reads the environment: recomp_env snapshots it on the
     * first read, and xbox_MemoryLayoutInit is one. One pad, on port 1. */
    setenv("RECOMP_DEBUG", "ohci,usb_port=0", 1);
    setenv("RECOMP_USB_PADS", "1", 1);
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        fprintf(stderr, "xbox_MemoryLayoutInit failed\n");
        return 2;
    }
    s_mem = (uint8_t *)xbox_GetMemoryOffset();
    xbox_OhciInit();
    if (!xbox_OhciOwnsAddress(XBOX_OHCI0_BASE)) {
        printf("OHCI model off on this host (no trapped-MMIO decoder): "
               "skipped\n");
        return 77;
    }

    memset((void *)(s_mem + HCCA_VA), 0, 0x500);
    *g32(ED_VA + 0)  = 8u << 16;                /* FA 0, EP 0, MPS 8 */
    *g32(ED_VA + 12) = 0;                       /* NextED */
    *g32(ED_VA + 4)  = TD_VA;                   /* empty: HeadP == TailP */
    *g32(ED_VA + 8)  = TD_VA;

    reg_w(HcHCCA, HCCA_VA);
    reg_w(HcControlHeadED, ED_VA);
    reg_w(HcInterruptEnable, INTR_MIE | INTR_WDH | INTR_RHSC);
    reg_w(HcControl, 0x80u | 0x10u);            /* operational, CLE */

    /* The pad arrives on the first tick that finds the controller running. */
    t0 = now_ms();
    while (!(reg_r(HcRhPortStatus1) & 1u) && now_ms() - t0 < 2000)
        Sleep(1);
    check(reg_r(HcRhPortStatus1) & 1u, "a pad arrives on port 1", NULL);
    xbox_DispatchGateEnter();
    reg_w(HcInterruptStatus, INTR_RHSC);        /* acknowledged */
    reg_w(HcInterruptDisable, INTR_RHSC);
    xbox_DispatchGateLeave();

    frame0 = *g32(HCCA_VA + 0x80);
    t0 = now_ms();
    for (i = 0; i < TRANSFERS; i++) {
        double q = now_ms();
        queue_setup();
        while (!retired() && now_ms() - q < 500)
            ;                                   /* the controller retires it */
        if (!retired()) {
            printf("    transfer %d not retired: ED head %08X tail %08X, TD "
                   "%08X %08X %08X, HcInterruptStatus %08X\n", i + 1,
                   *g32(ED_VA + 8), *g32(ED_VA + 4), *g32(TD_VA),
                   *g32(TD_VA + 4), *g32(TD_VA + 8),
                   reg_r(HcInterruptStatus));
            break;
        }
        while (!(reg_r(HcInterruptStatus) & INTR_WDH) && now_ms() - q < 500)
            ;
        if (!(reg_r(HcInterruptStatus) & INTR_WDH))
            printf("    transfer %d retired with no WritebackDoneHead: status "
                   "%08X, HCCA done head %08X\n", i + 1,
                   reg_r(HcInterruptStatus), *g32(HCCA_VA + 0x84));
        if (now_ms() - q > worst)
            worst = now_ms() - q;
        /* The done queue, taken, the way XPP's ISR takes it: holding the
         * one-CPU gate, so the controller thread is not mid-delivery. */
        xbox_DispatchGateEnter();
        reg_w(HcInterruptStatus, INTR_WDH);
        xbox_DispatchGateLeave();
        done++;
    }
    total = now_ms() - t0;
    frame1 = *g32(HCCA_VA + 0x80);

    snprintf(detail, sizeof detail, "%d of %d", done, TRANSFERS);
    check(done == TRANSFERS, "every transfer is retired and acknowledged",
          detail);
    snprintf(detail, sizeof detail, "%.1f ms for %d (worst %.1f ms); the "
             "4 ms tick alone takes about %d", total, TRANSFERS, worst,
             TRANSFERS * 4);
    check(total < BUDGET_MS, "a filled list is served without waiting a tick",
          detail);
    printf("    (%.2f ms a transfer, worst %.2f ms)\n", total / TRANSFERS,
           worst);
    /* Wakes move the lists, not the clock: 4 frames a tick, a tick per 4 ms. */
    snprintf(detail, sizeof detail, "frame %u -> %u in %.1f ms", frame0,
             frame1, total);
    check((uint32_t)((frame1 - frame0) & 0xFFFFu) <= (uint32_t)total + 8u,
          "the frame number keeps to the tick", detail);

    xbox_OhciReport();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

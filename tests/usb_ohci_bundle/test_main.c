/*
 * The OHCI controller model against what a driver running beside it sees.
 *
 * The controller thread runs beside the title's driver (on the console the
 * controller is hardware and the CPU is one), so the order of its writes is
 * what a driver can catch half done. Each check fails on the code before it:
 *
 *   - headp_first: a retired TD's NextTD became the done-queue link before
 *     the ED's HeadP moved past it (and HeadP was written once, after the
 *     ED). A driver reading HeadP then NextTD in between followed the done
 *     queue (bruce-smith a8849837ec00).
 *   - sof_after_walk: StartOfFrame was raised before the tick's lists were
 *     walked, so an SOF could be seen with a descriptor still queued that
 *     the same tick then retired (Nico-D-eu 44b580825b98).
 *   - frame_rate: the frame number was OHCI_TICK_MS added per tick, and the
 *     tick runs over: it ran slow (ElKev118 08a2da5d5).
 *   - wdh_not_lost: HcInterruptStatus set and cleared by plain |= / &= ~v
 *     from two threads; a clear of another bit could drop a WDH just set
 *     (Nico-D-eu 5110e8fef6d4). A race: it may pass on the old code too.
 *   - live_plug: a host controller connected on port 2 gets its pad on the
 *     bus (bruce-smith f01c309e5706).
 *   - short_in: an IN descriptor that gets fewer bytes than its buffer and
 *     does not set bufferRounding retires with DATA UNDERRUN (9) and halts
 *     the endpoint, the rest of the transfer left on it (OHCI 1.0a 4.3.1.3.5
 *     and Table 4-7; xemu's ohci_service_td does the same). The model
 *     reported NOERROR and went on, and XAPI's done-queue handler took its
 *     success path into the dummy tail descriptor (X-Men Legends asks for 80
 *     bytes of configuration descriptor and gets 32; MisterAlex95/Xrecomp
 *     d940009f, MIT). With bufferRounding set a short packet is fine.
 *   - hcca_zero: an HCCA at physical 0 (DMFBMX2 2b42acf00944).
 *   - fno: FrameNumberOverflow raised when bit 15 of the frame number
 *     toggles (bruce-smith d3fd7f8018a6). Last: it moves the guest clock.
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

/* Weak, so this file also builds against a tree without it (the run that
 * shows the checks failing before the change); live_plug then fails. */
#if defined(__GNUC__)
void xbox_OhciSetPortProbe(int (*probe)(int port)) __attribute__((weak));
#endif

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
#define HcFmNumber         0x3C
#define HcRhPortStatus1    0x54

#define INTR_WDH   0x00000002u
#define INTR_SF    0x00000004u
#define INTR_FNO   0x00000020u
#define INTR_RHSC  0x00000040u
#define INTR_MIE   0x80000000u

#define HCCA_VA    0x80100000u
#define ED_VA      0x80100200u
#define TD_POOL    0x80100300u         /* 16 TDs of 0x20 */
#define BUF_VA     0x80100600u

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

/* ---- the endpoint's queue ---------------------------------------------- */

static uint32_t s_tail;                 /* the empty TD at TailP */
static unsigned s_next_slot;

static uint32_t td_alloc(void)
{
    uint32_t td;
    do {
        td = TD_POOL + (s_next_slot++ % 16u) * 0x20u;
    } while (td == s_tail);
    g32(td)[0] = g32(td)[1] = g32(td)[2] = g32(td)[3] = 0;
    return td;
}

/* A control transfer: SETUP with these 8 bytes, then an empty IN status
 * stage. Queued as a driver queues it (OHCI 1.0a 5.2.8.2): the empty TD at
 * TailP becomes the first, new TDs follow, TailP moves last. Returns the
 * first TD; *second the status stage. */
static uint32_t s_first, s_second;

static void queue_control(const uint8_t setup[8], int fill)
{
    uint32_t a = s_tail, b = td_alloc(), t;

    s_tail = b;                         /* reserve b before the next alloc */
    t = td_alloc();
    memcpy((void *)(s_mem + BUF_VA), setup, 8);
    g32(a)[0] = 0xF0000000u | (0u << 19);       /* SETUP */
    g32(a)[1] = BUF_VA;
    g32(a)[2] = b;
    g32(a)[3] = BUF_VA + 7;
    g32(b)[0] = 0xF0000000u | (2u << 19);       /* IN, empty: status */
    g32(b)[1] = 0;
    g32(b)[2] = t;
    g32(b)[3] = 0;
    s_first = a;
    s_second = b;
    s_tail = t;
    *g32(ED_VA + 4) = t;                        /* TailP */
    if (fill)
        reg_w(HcCommandStatus, 0x2u);           /* ControlListFilled */
}

static int retired(void)
{
    return (*g32(ED_VA + 8) & ~0xFu) == s_tail;
}

/* Wait for the queue to empty and WDH, then take the done queue as XPP's
 * ISR does (under the one-CPU gate). 1: done. */
static int finish(double limit_ms)
{
    double q = now_ms();
    while (!retired() && now_ms() - q < limit_ms)
        ;
    while (!(reg_r(HcInterruptStatus) & INTR_WDH) && now_ms() - q < limit_ms)
        ;
    if (!retired() || !(reg_r(HcInterruptStatus) & INTR_WDH))
        return 0;
    xbox_DispatchGateEnter();
    reg_w(HcInterruptStatus, INTR_WDH);
    xbox_DispatchGateLeave();
    return 1;
}

static const uint8_t k_get_desc[8] = { 0x80, 0x06, 0x00, 0x01, 0, 0, 8, 0 };

/* ---- live plug: what the host says is connected ------------------------ */

static volatile int s_host_ports = 1;   /* ports 0..n-1 connected */

static int fake_probe(int port)
{
    return port < s_host_ports;
}

int main(int argc, char **argv)
{
    size_t xbe_len = 0;
    unsigned char *xbe;
    char detail[160];
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    xbe = argc > 1 ? load_file(argv[1], &xbe_len) : NULL;
    if (!xbe || xbe_len < 0x1000) {
        fprintf(stderr, "usage: %s test.xbe (tools/conformance/mkxbe.py)\n",
                argv[0]);
        return 2;
    }
    /* A TLS directory, as usb_ohci_wake: the controller thread takes a TIB. */
    put32(xbe, 0x12C, 0x10800);
    put32(xbe, 0x800, 0x10900);
    put32(xbe, 0x804, 0x10920);
    put32(xbe, 0x808, 0x10940);
    put32(xbe, 0x80C, 0);
    put32(xbe, 0x810, 16);
    /* No RECOMP_USB_PADS: the pad count may follow the host's controllers. */
    setenv("RECOMP_DEBUG", "ohci,usb_port=0", 1);
    if (!xbox_MemoryLayoutInit(xbe, xbe_len)) {
        fprintf(stderr, "xbox_MemoryLayoutInit failed\n");
        return 2;
    }
    s_mem = (uint8_t *)xbox_GetMemoryOffset();
    if (xbox_OhciSetPortProbe)
        xbox_OhciSetPortProbe(fake_probe);
    xbox_OhciInit();
    if (!xbox_OhciOwnsAddress(XBOX_OHCI0_BASE)) {
        printf("OHCI model off on this host (no trapped-MMIO decoder): "
               "skipped\n");
        return 77;
    }

    memset((void *)(s_mem + HCCA_VA), 0, 0x800);
    s_tail = td_alloc();
    *g32(ED_VA + 0)  = 8u << 16;                /* FA 0, EP 0, MPS 8 */
    *g32(ED_VA + 12) = 0;
    *g32(ED_VA + 4)  = s_tail;
    *g32(ED_VA + 8)  = s_tail;

    reg_w(HcHCCA, HCCA_VA);
    reg_w(HcControlHeadED, ED_VA);
    reg_w(HcInterruptEnable, INTR_MIE | INTR_WDH | INTR_RHSC);
    reg_w(HcControl, 0x80u | 0x10u);            /* operational, CLE */

    {
        double t0 = now_ms();
        while (!(reg_r(HcRhPortStatus1) & 1u) && now_ms() - t0 < 2000)
            Sleep(1);
    }
    check(reg_r(HcRhPortStatus1) & 1u, "a pad arrives on port 1", NULL);
    xbox_DispatchGateEnter();
    reg_w(HcInterruptStatus, INTR_RHSC);
    reg_w(HcInterruptDisable, INTR_RHSC);
    xbox_DispatchGateLeave();

    /* headp_first: while a two-stage transfer retires, HeadP never names a
     * TD whose NextTD is no longer its queue link. */
    {
        int bad = 0, done = 0;
        for (i = 0; i < 300; i++) {
            uint32_t a, b;
            double q;
            queue_control(k_get_desc, 1);
            a = s_first; b = s_second;
            q = now_ms();
            while (!retired() && now_ms() - q < 500) {
                /* HeadP, its NextTD, HeadP again: a driver's view of
                 * one descriptor, taken while HeadP stood still. */
                uint32_t h = *g32(ED_VA + 8) & ~0xFu;
                uint32_t n = *g32(h + 8) & ~0xFu;
                if ((*g32(ED_VA + 8) & ~0xFu) != h)
                    continue;
                if ((h == a && n != b) || (h == b && n != s_tail))
                    bad++;
            }
            done += finish(500);
        }
        snprintf(detail, sizeof detail, "%d torn reads in 300 transfers "
                 "(%d finished)", bad, done);
        check(bad == 0 && done == 300,
              "headp_first: HeadP moves before NextTD is reused", detail);
    }

    /* sof_after_walk: queued without ControlListFilled, so only the tick
     * walks it. Once SF is seen, the transfer the same tick retires must be
     * retired already. */
    {
        int bad = 0, seen = 0;
        for (i = 0; i < 60; i++) {
            double q;
            xbox_DispatchGateEnter();
            reg_w(HcInterruptStatus, INTR_SF);
            xbox_DispatchGateLeave();
            queue_control(k_get_desc, 0);
            q = now_ms();
            while (now_ms() - q < 50) {
                if (reg_r(HcInterruptStatus) & INTR_SF) {
                    seen++;
                    if (!retired())
                        bad++;
                    break;
                }
            }
            finish(500);
        }
        snprintf(detail, sizeof detail, "SF seen before the walk %d of %d",
                 bad, seen);
        check(bad == 0 && seen > 0,
              "sof_after_walk: SF is raised after the lists", detail);
    }

    /* frame_rate: a frame per millisecond. */
    {
        uint32_t f0, f1;
        double t0, t1, rate;
        Sleep(10);
        f0 = *g32(HCCA_VA + 0x80) & 0xFFFFu;
        t0 = now_ms();
        Sleep(1500);
        f1 = *g32(HCCA_VA + 0x80) & 0xFFFFu;
        t1 = now_ms();
        rate = (double)((f1 - f0) & 0xFFFFu) / (t1 - t0);
        snprintf(detail, sizeof detail, "%u frames in %.1f ms (%.3f a ms)",
                 (f1 - f0) & 0xFFFFu, t1 - t0, rate);
        check(rate > 0.99 && rate < 1.01,
              "frame_rate: HccaFrameNumber counts milliseconds", detail);
        printf("    (%s)\n", detail);
        f0 = reg_r(HcFmNumber);
        snprintf(detail, sizeof detail, "HcFmNumber %04X, HCCA %04X", f0,
                 *g32(HCCA_VA + 0x80) & 0xFFFFu);
        check(((f0 - (*g32(HCCA_VA + 0x80) & 0xFFFFu)) & 0xFFFFu) <= 8u,
              "frame_rate: HcFmNumber reads the same frame", detail);
    }

    /* wdh_not_lost: the driver clears SF over and over while transfers
     * complete; every one must still raise WDH. */
    {
        int lost = 0;
        for (i = 0; i < 200; i++) {
            double q;
            queue_control(k_get_desc, 1);
            q = now_ms();
            while (!(reg_r(HcInterruptStatus) & INTR_WDH) && now_ms() - q < 100)
                reg_w(HcInterruptStatus, INTR_SF);
            if (!(reg_r(HcInterruptStatus) & INTR_WDH)) {
                lost++;
                /* Retired with its WDH lost: the controller waits for an
                 * acknowledgement; give one so the run goes on. */
                xbox_DispatchGateEnter();
                reg_w(HcInterruptStatus, INTR_WDH);
                xbox_DispatchGateLeave();
                continue;
            }
            finish(500);
        }
        snprintf(detail, sizeof detail, "%d of 200 completions lost WDH", lost);
        check(lost == 0, "wdh_not_lost: status bits set and cleared atomically",
              detail);
    }

    /* short_in: GET_DESCRIPTOR(device) for 64 bytes; the descriptor is 18.
     * SETUP, IN data (64-byte buffer), OUT status. */
    {
        static const uint8_t get64[8] = { 0x80, 0x06, 0x00, 0x01, 0, 0, 64, 0 };
        for (int round = 0; round < 2; round++) {
            const uint32_t rounding = round ? (1u << 18) : 0;
            uint32_t a = s_tail, b, c, t, cc_in, head;
            double q;

            b = td_alloc(); s_tail = b;
            c = td_alloc(); s_tail = c;
            t = td_alloc();
            memcpy((void *)(s_mem + BUF_VA), get64, 8);
            g32(a)[0] = 0xF0000000u | (0u << 19);             /* SETUP */
            g32(a)[1] = BUF_VA;
            g32(a)[2] = b;
            g32(a)[3] = BUF_VA + 7;
            g32(b)[0] = 0xF0000000u | rounding | (2u << 19);  /* IN, 64 bytes */
            g32(b)[1] = BUF_VA + 0x40;
            g32(b)[2] = c;
            g32(b)[3] = BUF_VA + 0x40 + 63;
            g32(c)[0] = 0xF0000000u | (1u << 19);             /* OUT, empty */
            g32(c)[1] = 0;
            g32(c)[2] = t;
            g32(c)[3] = 0;
            s_tail = t;
            *g32(ED_VA + 4) = t;
            reg_w(HcCommandStatus, 0x2u);
            q = now_ms();
            while (!(reg_r(HcInterruptStatus) & INTR_WDH) && now_ms() - q < 500)
                ;
            Sleep(5);
            head = *g32(ED_VA + 8);
            cc_in = g32(b)[0] >> 28;
            if (!rounding) {
                snprintf(detail, sizeof detail, "IN cc %u, HeadP %08X (status TD %08X)",
                         cc_in, head, c);
                check(cc_in == 9u && (head & 1u) && (head & ~0xFu) == c,
                      "short_in: no bufferRounding: DATA UNDERRUN, endpoint halted",
                      detail);
                snprintf(detail, sizeof detail, "CBP %08X, expected %08X",
                         g32(b)[1], BUF_VA + 0x40 + 18);
                check(g32(b)[1] == BUF_VA + 0x40 + 18,
                      "short_in: CBP says 18 bytes moved", detail);
                /* The driver's part: retire the rest, clear the halt. */
                *g32(ED_VA + 8) = t;
            } else {
                snprintf(detail, sizeof detail, "IN cc %u, HeadP %08X", cc_in, head);
                check(cc_in == 0u && !(head & 1u) && (head & ~0xFu) == t,
                      "short_in: bufferRounding: a short packet is no error", detail);
            }
            xbox_DispatchGateEnter();
            reg_w(HcInterruptStatus, INTR_WDH);
            xbox_DispatchGateLeave();
        }
    }

    /* live_plug: enumerate pad 1 (SET_ADDRESS 1, SET_CONFIGURATION 1), then
     * a second controller connects on the host. */
    {
        static const uint8_t set_addr[8] = { 0x00, 0x05, 0x01, 0, 0, 0, 0, 0 };
        static const uint8_t set_cfg[8]  = { 0x00, 0x09, 0x01, 0, 0, 0, 0, 0 };
        double t0;
        int ok1, ok2, port2;
        queue_control(set_addr, 1);
        ok1 = finish(500);
        *g32(ED_VA + 0) = (8u << 16) | 1u;      /* FA 1 */
        queue_control(set_cfg, 1);
        ok2 = finish(500);
        s_host_ports = 2;
        t0 = now_ms();
        while (!(reg_r(HcRhPortStatus1 + 4) & 1u) && now_ms() - t0 < 4000)
            Sleep(5);
        port2 = reg_r(HcRhPortStatus1 + 4) & 1u;
        snprintf(detail, sizeof detail, "enumerated %d/%d, port 2 status %08X "
                 "after %.0f ms", ok1, ok2, reg_r(HcRhPortStatus1 + 4),
                 now_ms() - t0);
        check(ok1 && ok2 && port2,
              "live_plug: a host controller connected gets its pad", detail);
        *g32(ED_VA + 0) = 8u << 16;             /* back to address 0 */
        xbox_DispatchGateEnter();
        reg_w(HcInterruptStatus, INTR_RHSC);
        xbox_DispatchGateLeave();
    }

    /* hcca_zero: the HCCA at physical 0 is the window's first page. */
    {
        double t0;
        uint32_t before;
        memset((void *)(s_mem + 0x80000000u), 0, 0x100);
        before = *g32(0x80000080u);
        reg_w(HcHCCA, 0);
        t0 = now_ms();
        while (*g32(0x80000080u) == before && now_ms() - t0 < 200)
            Sleep(1);
        snprintf(detail, sizeof detail, "HccaFrameNumber at 0x80000080 %08X",
                 *g32(0x80000080u));
        check(*g32(0x80000080u) != before,
              "hcca_zero: an HCCA at physical 0 is written", detail);
        reg_w(HcHCCA, HCCA_VA);
    }

    /* fno: move the guest clock past the next bit-15 toggle. */
    {
        uint32_t f = *g32(HCCA_VA + 0x80) & 0xFFFFu;
        uint64_t frames = (uint64_t)(0x8000u - (f & 0x7FFFu)) + 16u;
        double t0;
        xbox_DispatchGateEnter();
        reg_w(HcInterruptStatus, INTR_FNO);
        xbox_DispatchGateLeave();
        xbox_TimeWarpEnable(0);
        xbox_TimeWarpTo(xbox_GuestNowNs() + frames * 1000000u);
        t0 = now_ms();
        while (!(reg_r(HcInterruptStatus) & INTR_FNO) && now_ms() - t0 < 500)
            Sleep(1);
        snprintf(detail, sizeof detail, "frame %04X -> %04X, status %08X", f,
                 *g32(HCCA_VA + 0x80) & 0xFFFFu, reg_r(HcInterruptStatus));
        check(reg_r(HcInterruptStatus) & INTR_FNO,
              "fno: FrameNumberOverflow when bit 15 toggles", detail);
    }

    xbox_OhciReport();
    printf("\n%d failure(s)\n", failures);
    return failures ? 1 : 0;
}

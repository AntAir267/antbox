/* NV_PAPU_XGSCNT must count output samples at 48 kHz from whatever the title
 * wrote. XACT turns it into its clock as count * 10^7 / 48000; the old read,
 * ns / 100 (a 10 MHz tick), ran that clock about 208 times fast and wrapped
 * the 32-bit count every 7 minutes. xemu counts frames the pipeline produced
 * (ep_frame_div * NUM_SAMPLES_PER_FRAME, hw/xbox/mcpx/apu/apu.c).
 *
 * After cdetv 144473ba6 (MIT). Arms (CMakeLists.txt): samples must pass;
 * wall (RECOMP_DEBUG=apu_xgscnt_wall, the old read) must fail a check. */
#include "apu_state.h"
#include "apu.h"
#include "apu_regs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Supplied by recompiled game code in a real build; nothing here calls one. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

/* apu_core.c reaches the kernel's memory map (mcpx_apu_phys), and
 * libxbox_apu comes after libxbox_kernel on xboxrecomp's link line (the
 * known apu_{bus,dump,irq,mixdown,monitor} link failure): naming the
 * symbols here pulls their objects in first. */
extern uint32_t xbox_PhysicalToGuest(uint32_t pa);
extern uint32_t xbox_PhysRamAlias(void);
extern const volatile uint8_t *xbox_ContiguousPageMap(void);
void *volatile g_keep_kernel[] = {
    (void *)xbox_PhysicalToGuest, (void *)xbox_PhysRamAlias,
    (void *)xbox_ContiguousPageMap,
};

static MCPXAPUState *d;
static int fails;

static uint32_t rd(void) { return (uint32_t)mcpx_apu_mmio_read(d, NV_PAPU_XGSCNT, 4); }

static void check(int ok, const char *what, uint32_t got, uint32_t want)
{
    printf("  %-48s %s (got %u, want %u)\n", what, ok ? "PASS" : "FAIL", got,
           want);
    if (!ok) fails++;
}

/* One second of frames, as the frame thread runs them. */
static void one_second(void)
{
    int i;
    for (i = 0; i < 48000 / NUM_SAMPLES_PER_FRAME; i++)
        mcpx_apu_xgscnt_advance(d, NUM_SAMPLES_PER_FRAME);
}

int main(void)
{
    const char *arm = getenv("APU_XGSCNT_ARM");
    int expect_pass;
    uint32_t v;

    if (!arm) arm = "samples";
    expect_pass = !strcmp(arm, "samples");
    /* Zeroed is enough: XGSCNT reads and writes touch only regs[]. */
    d = (MCPXAPUState *)calloc(1, sizeof(*d));
    if (!d) { fprintf(stderr, "out of memory\n"); return 2; }

    mcpx_apu_mmio_write(d, NV_PAPU_XGSCNT, 0, 4);            /* DirectSound's reset */
    v = rd();
    check(v == 0, "reads 0 after the title writes 0", v, 0);

    one_second();
    v = rd();
    check(v == 48000, "one second of frames is 48000 samples", v, 48000);

    mcpx_apu_mmio_write(d, NV_PAPU_XGSCNT, 0xFFFFFFF0u, 4);
    mcpx_apu_xgscnt_advance(d, NUM_SAMPLES_PER_FRAME);
    v = rd();
    check(v == 0x10, "wraps at 32 bits from a written value", v, 0x10);

    printf("arm %s: %d check(s) failed\n", arm, fails);
    if (expect_pass)
        return fails ? 1 : 0;
    /* Negative control: the old read must get at least one check wrong. */
    return fails ? 0 : 1;
}

/*
 * fuzz_dsp56k - the DSP56300 interpreter (src/apu/apu_dsp56k.c) on any
 * program: a title's GP effects image is its own code. The program words,
 * a start and end, X memory's first words and a DMA scratch window of 64 KB
 * from the input; bounded steps. The interpreter must stop with a fault for
 * whatever it does not have, never read or write outside X, P or the
 * scratch callbacks' window.
 *
 * Input: [u16 pc][u16 end][u8 accel] [u16 x words] then program words
 * (24-bit each, in u32), then X's words.
 */
#include "fuzz.h"
#include "apu_dsp56k.h"

#include <stdlib.h>

#define SCRATCH (64u * 1024u)

static uint8_t s_scratch[SCRATCH];

static uint32_t mrd(void *ctx, uint32_t off)
{
    uint32_t v = 0;
    (void)ctx;
    if (off < SCRATCH - 3u)
        memcpy(&v, s_scratch + off, 4);
    return v;
}

static void mwr(void *ctx, uint32_t off, const uint32_t *w, int n)
{
    (void)ctx;
    for (; n > 0; n--, w++, off += 4)
        if (off < SCRATCH - 3u)
            memcpy(s_scratch + off, w, 4);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static dsp56k d;
    fz f = { data, size };
    uint32_t pc = fz_u16(&f), end = fz_u16(&f), pn, i, xn;
    int accel = fz_u8(&f) & 1;
    uint32_t *prog;

    xn = fz_u16(&f) % 512u;
    pn = (uint32_t)(f.n / 4);
    if (pn > xn)
        pn -= xn;
    if (pn == 0 || pn > 4096)
        return 0;
    prog = (uint32_t *)malloc(pn * 4u);
    if (!prog)
        return 0;
    for (i = 0; i < pn; i++)
        prog[i] = fz_u32(&f) & 0xFFFFFFu;
    memset(&d, 0, sizeof d);
    for (i = 0; i < xn; i++) {
        uint32_t w = fz_u32(&f) & 0xFFFFFFu;
        d.x[i] = (int32_t)(w << 8) >> 8;
    }
    d.p = prog;
    d.pn = pn;
    d.mem_read = mrd;
    d.mem_write = mwr;
    d.no_accel = !accel;
    (void)dsp56k_run(&d, pc % pn, end % pn, 20000);
    free(prog);
    return 0;
}

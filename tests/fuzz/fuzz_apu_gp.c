/*
 * fuzz_apu_gp - the GP effects model (src/apu/apu_gp.c) under a title's
 * commands and memory: a wiring (direct, EQ, drive, export and a program
 * run on the DSP interpreter, as a port sets them), then the title's side,
 * all from the input: GP scratch (64 KB), the X window the guest sees,
 * commands (cmd, dst, src, count from the doorbell block) and frames of mix
 * bins.
 *
 * Input: wiring bytes, 64 KB of scratch is the remaining input (zero padded),
 * read after the command list.
 */
#include "fuzz.h"
#include "apu_gp.h"

#include <stdlib.h>

#define SCRATCH (64u * 1024u)
#define XWIN_WORDS ((8u * 1024u * 1024u - 0x30000u) / 4u)   /* MCPX window from 0x30000 */

static uint8_t s_scratch[SCRATCH];
static uint32_t *s_xwin;

static uint32_t rd(void *ctx, uint32_t off)
{
    uint32_t v = 0;
    (void)ctx;
    if (off < SCRATCH - 3u)
        memcpy(&v, s_scratch + off, 4);
    return v;
}

static void wr(void *ctx, uint32_t off, const uint32_t *w, int n)
{
    (void)ctx;
    for (; n > 0; n--, w++, off += 4)
        if (off < SCRATCH - 3u)
            memcpy(s_scratch + off, w, 4);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static float bins[APU_GP_BINS][APU_GP_FRAME], out[APU_GP_SPEAKERS][APU_GP_FRAME];
    fz f = { data, size };
    apu_gp_mem m = { rd, wr, NULL, NULL };
    int i, ncmd, nframes, nwire;

    if (!s_xwin) {
        s_xwin = (uint32_t *)calloc(XWIN_WORDS, 4);
        if (!s_xwin)
            abort();
    }
    m.xwin = (fz_u8(&f) & 1) ? s_xwin : NULL;
    apu_gp_reset();
    nwire = fz_u8(&f) % 12;
    for (i = 0; i < nwire; i++) {
        uint8_t k = fz_u8(&f);
        int bin = fz_u8(&f) % APU_GP_BINS, spk = fz_u8(&f) % APU_GP_SPEAKERS;
        uint32_t st = fz_u16(&f) % APU_GP_STATE_MAX;
        switch (k % 5) {
        case 0: apu_gp_direct(bin, spk, (float)(int8_t)fz_u8(&f) / 64.0f); break;
        case 1: apu_gp_eq(bin, spk, st); break;
        case 2: apu_gp_drive(bin, st); break;
        case 3: apu_gp_export(bin, fz_u8(&f) % (APU_GP_BINS + 1), fz_u16(&f) * 4u); break;
        default: apu_gp_program(fz_u16(&f) * 4u, fz_u16(&f) % (APU_GP_CODE_MAX + 1)); break;
        }
    }
    apu_gp_lfe_lowpass(fz_u8(&f));
    ncmd = fz_u8(&f) % 8;
    nframes = 1 + fz_u8(&f) % 4;
    {
        uint32_t cmds[8][4];
        for (i = 0; i < ncmd; i++) {
            cmds[i][0] = fz_u8(&f) & 3u;
            cmds[i][1] = fz_u32(&f);
            cmds[i][2] = fz_u32(&f);
            cmds[i][3] = fz_u32(&f);
        }
        for (i = 0; i < APU_GP_BINS; i++) {
            int j;
            for (j = 0; j < APU_GP_FRAME; j++)
                bins[i][j] = (float)(int16_t)fz_u16(&f) / 4096.0f;
        }
        fz_take(&f, s_scratch, SCRATCH);
        for (i = 0; i < ncmd; i++)
            apu_gp_command(&m, cmds[i][0], cmds[i][1], cmds[i][2], cmds[i][3]);
    }
    for (i = 0; i < nframes; i++)
        apu_gp_frame(&m, bins, out);
    return 0;
}

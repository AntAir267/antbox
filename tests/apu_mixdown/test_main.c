/* mcpx_apu_dsp_frame must mix down every bin the guest routed to, not the
 * first two. See README.md for the measurement that found this.
 *
 * Run with: ctest --test-dir <build>   (two arms; see CMakeLists.txt) */
#include "apu_state.h"
#include "apu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

/* The bins a title's 3D positional voices actually land in, from JSRF's own
 * V0BIN..V3BIN. 6 and 8 are even (left), 7 and 9 odd (right), so a mixdown
 * that preserves the guest's stereo pairing puts signal on both channels. */
#define EFFECT_BIN_LO 6
#define EFFECT_BIN_HI 10

int main(void)
{
    const char *expect_env = getenv("RECOMP_TEST_MIXDOWN_EXPECT");
    const int expect_heard = expect_env ? atoi(expect_env) : 1;

    /* Zeroed is deliberately enough: ram_ptr NULL makes dsp_ack_frame return
     * before it touches guest memory, and monitor.point 0 is MON_AC97, which
     * is not MON_VP, so the mixdown runs. */
    MCPXAPUState *d = (MCPXAPUState *)calloc(1, sizeof(*d));
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int i, b, nonzero_left = 0, nonzero_right = 0;

    if (!d) { fprintf(stderr, "out of memory\n"); return 2; }

    /* The speaker bins fold as the speakers do (L376, dimitris-lagos
     * 422414ae, MIT): the centre on both sides at -3 dB, the LFE left out, a
     * surround on its side at -3 dB; a send (10 and up) dry on the front
     * pair, even left and odd right (the default since 2026-12-21, D6), or
     * left out with the discard policy. Even/odd over every bin put the centre
     * on the left only and the LFE on the right. Small levels: the safety
     * limiter is bit-exact below its ceiling. */
    if (expect_heard) {
        /* The send policy: RECOMP_TEST_SEND_POLICY is what the game's wiring
         * sets (mcpx_apu_set_send_policy, after a first frame has run, so a
         * cached map must follow it); RECOMP_TEST_SENDS_DRY the expected
         * outcome, else RECOMP_AUDIO_DRY_SENDS alone decides (unset: dry). */
        const char *dry_env = getenv("RECOMP_AUDIO_DRY_SENDS");
        const char *pol_env = getenv("RECOMP_TEST_SEND_POLICY");
        const char *want_env = getenv("RECOMP_TEST_SENDS_DRY");
        const float dry = want_env ? (atoi(want_env) ? 1.0f : 0.0f)
                                   : (dry_env && *dry_env && !atoi(dry_env)) ? 0.0f : 1.0f;
        if (pol_env) {
            memset(mixbins, 0, sizeof mixbins);
            mcpx_apu_dsp_frame(d, mixbins);
            mcpx_apu_set_send_policy(!strcmp(pol_env, "legacy_dry")
                                         ? MCPX_APU_SENDS_LEGACY_DRY
                                         : MCPX_APU_SENDS_DISCARD);
        }
        const struct { int bin; float l, r; const char *what; } fold[] = {
            { 2,  0.70710678f, 0.70710678f, "centre: both sides at -3 dB" },
            { 3,  0.0f,        0.0f,        "LFE: left out" },
            { 4,  0.70710678f, 0.0f,        "surround left: left at -3 dB" },
            { 5,  0.0f,        0.70710678f, "surround right: right at -3 dB" },
            { 0,  1.0f,        0.0f,        "front left" },
            { 7,  0.0f,        1.0f,        "crosstalk front right" },
            { 10, dry,         0.0f,        "send 10: out, or left dry" },
            { 11, 0.0f,        dry,         "send 11: out, or right dry" },
        };
        const float level = 0.1f;
        int failed = 0;
        for (unsigned k = 0; k < sizeof fold / sizeof fold[0]; k++) {
            int want_l, want_r, got_l, got_r;
            memset(mixbins, 0, sizeof mixbins);
            for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i)
                mixbins[fold[k].bin][i] = level;
            mcpx_apu_dsp_frame(d, mixbins);
            want_l = (int)(level * fold[k].l * 32767.0f);
            want_r = (int)(level * fold[k].r * 32767.0f);
            got_l = d->monitor.frame_buf[5][0];
            got_r = d->monitor.frame_buf[5][1];
            if (abs(got_l - want_l) > 2 || abs(got_r - want_r) > 2) {
                fprintf(stderr, "FAIL: bin %d (%s): L %d R %d, expected L %d R %d\n",
                        fold[k].bin, fold[k].what, got_l, got_r, want_l, want_r);
                failed = 1;
            }
        }
        if (failed) { free(d); return 1; }
        puts(dry ? "PASS: the speaker bins fold to stereo as the speakers do; sends play dry."
                  : "PASS: the speaker bins fold to stereo as the speakers do; sends are left out.");
        memset(mixbins, 0, sizeof mixbins);
    }

    /* Signal ONLY above bin 1. Bins 0 and 1 stay silent, so anything that
     * arrives can only have come from the wider mixdown. */
    for (b = EFFECT_BIN_LO; b <= EFFECT_BIN_HI; ++b)
        for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i)
            mixbins[b][i] = 0.5f;

    mcpx_apu_dsp_frame(d, mixbins);

    for (i = 0; i < NUM_SAMPLES_PER_FRAME; ++i) {
        if (d->monitor.frame_buf[i][0]) nonzero_left = 1;
        if (d->monitor.frame_buf[i][1]) nonzero_right = 1;
    }

    if (expect_heard) {
        if (!nonzero_left || !nonzero_right) {
            fprintf(stderr,
                    "FAIL: signal in bins %d..%d did not reach the frame "
                    "buffer (left=%d right=%d). Every 3D voice a title plays "
                    "is being discarded.\n",
                    EFFECT_BIN_LO, EFFECT_BIN_HI, nonzero_left, nonzero_right);
            free(d);
            return 1;
        }
        puts("PASS: bins above 1 reach the output on both channels.");
    } else {
        /* The negative control. Without it, a mixdown that ignored its own
         * switch would pass the arm above and silently reintroduce nothing. */
        if (nonzero_left || nonzero_right) {
            fprintf(stderr,
                    "FAIL: RECOMP_APU_MIXDOWN_ALL=0 still mixed bins above 1 "
                    "(left=%d right=%d), so the on arm proves nothing.\n",
                    nonzero_left, nonzero_right);
            free(d);
            return 1;
        }
        puts("PASS: with the switch off the same signal is discarded, "
             "which is the behaviour this change replaces.");
    }

    free(d);
    return 0;
}

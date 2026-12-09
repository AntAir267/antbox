/*
 * apu_voice.h -- what AntBox's voice processor (apu_voice.c) keeps for each
 * voice between frames.
 *
 * AntBox's own file, under the project's MIT licence (LICENSE). Written for
 * the voice processor rewrite (ANTBOX.md, "Voice processor rewrite"); the
 * behaviour it serves is described there (V1-V17), from the hardware
 * measurements published with xemu PR #3105.
 *
 * Everything here is cleared by VOICE_ON (apu_voice_run_clear): all zero is
 * a voice that has not played yet.
 */
#ifndef APU_VOICE_H
#define APU_VOICE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* HRTF entries: 31 taps per ear, delays up to 42 samples (V14). */
#define HRTF_NUM_TAPS          31
#define APU_HRTF_MAX_DELAY     42
/* The delay line: the longest delay, the taps behind it and one more for
 * the fractional step. */
#define APU_HRTF_LINE          (APU_HRTF_MAX_DELAY + HRTF_NUM_TAPS + 1)

/* The resampler's window: source samples at -3..+4 around the cursor (V6). */
#define APU_INTERP_POINTS      8
#define APU_INTERP_CENTRE      3
/* Where a fresh voice's cursor stands: five samples to take in before the
 * first output, which is then sample 0 at the window's centre. */
#define APU_INTERP_START       (5u << 16)

/* One state-variable filter's two integrators (V10, V12), in filter units
 * (2^-19 of full scale, apu_voice.c). */
typedef struct ApuSvfState {
    float low;
    float band;
} ApuSvfState;

typedef struct ApuVoiceRun {
    /* Resampler (V6). win[ch][APU_INTERP_CENTRE] is the sample under the
     * cursor's whole part; `ahead` is how far the cursor has moved past it,
     * 16.16: each whole unit is one more sample to take in (APU_INTERP_START
     * once `primed`). `pending` counts the samples taken in that have not
     * reached the centre (they were fetched, so the play position runs that
     * far ahead of what is heard). */
    float    win[2][APU_INTERP_POINTS];   /* per channel */
    uint32_t ahead;
    uint32_t pending;
    bool     primed;

    /* Histories that make a frame start where the last one ended; each
     * `has_*` is false on a voice's first frame. */
    bool     has_pitch;
    double   pitch;                     /* V5: last frame's, 1/4096 octave */
    bool     has_gain;
    uint32_t gain[8];                   /* V2: last frame's route targets */

    /* Filters (V10-V13): states and last frame's coefficients. */
    ApuSvfState dls2[2];
    ApuSvfState peq[2];
    float    dls2_f[2];
    float    peq_f[2];
    bool     dls2_ran;
    bool     peq_ran;
    float    direct;                    /* I3DL2 one-poles */
    float    room;

    /* LFOs (V4): A then F. */
    uint16_t lfo_phase[2];
    uint16_t lfo_delay[2];
    bool     lfo_started;

    /* HRTF (V14): delay line per ear, last frame's taps and ITD. */
    float    hrtf_line[2][APU_HRTF_LINE];
    int      hrtf_at;
    float    hrtf_tap[2][HRTF_NUM_TAPS];
    float    hrtf_itd;
    bool     hrtf_ran;

    /* The last ADPCM block decoded (blocks up to 72 bytes: one 36-byte
     * chunk per channel), its bytes and its samples: a block is used by two
     * frames or more, and decoded again only if its bytes changed. */
    uint16_t adpcm_held;                /* 0, or its byte count | channels << 8 */
    uint8_t  adpcm_raw[72];
    int16_t  adpcm_pcm[65 * 2];
} ApuVoiceRun;

static inline void apu_voice_run_clear(ApuVoiceRun *r)
{
    memset(r, 0, sizeof(*r));
}

#endif /* APU_VOICE_H */

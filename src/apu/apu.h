/*
 * The APU as the rest of the toolkit sees it: bring-up and shutdown, the
 * MMIO entry points the fault handler calls, the settings and overlay hooks,
 * and the software mixer DirectSound's bridge feeds.
 *
 * AntBox's own file (MIT, see LICENSE), 2026-12-09; it replaced a header
 * that came with the xemu extraction. The names are kept: the games call
 * mcpx_apu_init_standalone and read g_apu_state.
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MCPXAPUState MCPXAPUState;

/* One line of a hang report's APU state dump (BO-351). `emit` is
 * xbox_crash_printf in a report; a test passes its own capturer. */
typedef void (*mcpx_apu_emit_fn)(const char *fmt, ...);

/* A few lines of the APU's own view of itself, for a hang report: the front
 * end, the interrupt line, frames rendered, trap/delivery counters, and every
 * voice still in a list. Runs unlocked (a crash note: the process is stuck), so
 * it only reads. */
void mcpx_apu_dump_state(MCPXAPUState *d, mcpx_apu_emit_fn emit);

/* Bring the APU up over the guest's RAM (its physical base). NULL if it
 * could not be set up. */
MCPXAPUState *mcpx_apu_init_standalone(uint8_t *ram_ptr);

/* Stop the frame thread and release everything init made. */
void mcpx_apu_shutdown(MCPXAPUState *d);

/* A guest access to the APU's MMIO window; addr is the offset into it (the
 * window starts at physical 0xFE800000). */
uint64_t mcpx_apu_mmio_read(MCPXAPUState *d, uint64_t addr, unsigned int size);
void mcpx_apu_mmio_write(MCPXAPUState *d, uint64_t addr, uint64_t val, unsigned int size);
/* The frame thread's step after each frame (and the trapped wait): a pending
 * notification or trap (set_irq) becomes the interrupt line. d->lock held. */
void mcpx_apu_frame_irq(MCPXAPUState *d);
/* Tests only (tests/apu_irq, BO-351): called inside update_irq on the way to
 * lowering the line, after it has found nothing pending and before it clears
 * GINTSTS. NULL in the game. */
extern void (*mcpx_apu_irq_lower_hook)(MCPXAPUState *d);

/* RECOMP_APU_FAULT_BENCH: time n trapped reads of PIO_FREE through the page
 * fault + VEH + decoder path; prints one line, returns us per access (0 if
 * not run). Windows x86-64 only (apu_mmio_hook.c). */
double apu_hook_fault_bench(unsigned n);

/* RECOMP_APU_TRACE: start the periodic access-rate reporter (no-op when the
 * variable is unset, or off Windows). */
void apu_hook_trace_start(void);

/* The speaker layout the title mixes for, 2 or 6 (RECOMP_AUDIO_SPEAKERS,
 * decided when the APU comes up), and the dashboard audio word (XC_AUDIO)
 * that tells the title so: 0 for stereo, SURROUND | ENABLE_AC3 for 5.1. */
int mcpx_apu_title_channels(void);
uint32_t mcpx_apu_xc_audio(void);

/* Which speaker each of the 32 mixbins feeds in 5.1, 0..5 = FL FR FC LFE
 * SL SR, -1 = left out (apu_speakers.h). Without it: DirectSound's layout,
 * the FX sends folded to the front pair. A title that mixes its 5.1 sounds
 * into FX sends routes them with this, as its GP effects image does. Call
 * before mcpx_apu_init_standalone. */
void mcpx_apu_set_speaker_map(const int8_t map[32]);

/* The settings overlay's speaker test: about a second of noise on one
 * speaker, 0..5 = FL FR FC LFE SL SR (a 60 Hz tone on the LFE), through the
 * device and layout the title plays on. via_map: put into the mixbins the
 * speaker map sends to that speaker (stereo: DirectSound's bin for it) and
 * mixed as the title's sounds are; else straight into that output channel.
 * Meant for while the title is paused; a new call replaces a test playing,
 * a speaker of -1 stops it.
 * _playing: the speaker playing now, -1 when none. */
void mcpx_apu_speaker_test(int speaker, int via_map);
int mcpx_apu_speaker_test_playing(int *via_map);

/* The settings overlay's menu sounds (BO-190): a one-shot of mono 16-bit
 * samples at 48 kHz, at `gain`, added to the front left and right of the
 * output after the mix. It plays while the title is paused too (the frame
 * thread runs for it alone then, as for the speaker test; the title's
 * voices stay still) and over the title's sound when it is not. A new call
 * replaces the one playing; pcm NULL stops it. The samples must stay valid
 * while it plays (the caller's static tables). */
void mcpx_apu_ui_cue(const int16_t *pcm, uint32_t n, float gain);

/* 5.1: the bins (a mask, bit = bin) the title's wiring names as effect
 * sends, and their level, 0..1 (RECOMP_AUDIO_FX_LEVEL, audio.fx_level,
 * default 0.25; live). No effect runs here, so a send reaches its speaker
 * dry; this keeps it down. Stereo does not use it. */
void mcpx_apu_set_fx_bins(uint32_t mask);
void mcpx_apu_set_fx_level(float level);

/* The effect sends (bins 10-31) of a title with no GP model and no speaker
 * map of its own: no effect runs here, so a send either plays dry on the
 * front pair (even bins left, odd right: LEGACY_DRY, the default) or is left
 * out (DISCARD, as on a console whose effect never ran). The default is
 * MCPX_APU_SENDS_DEFAULT (apu_dsp.c, one constant): dry, since some titles
 * mix their main sound only into sends (the D6 survey, ANTBOX.md). A game
 * whose sends only double its dry sound may set DISCARD in its wiring;
 * RECOMP_AUDIO_DRY_SENDS (1 or legacy_dry, 0 or discard) overrides both.
 * Live, any thread. */
enum {
    MCPX_APU_SENDS_DISCARD    = 0,
    MCPX_APU_SENDS_LEGACY_DRY = 1
};
void mcpx_apu_set_send_policy(int policy);
/* The policy in force: the variable, else the game's, else the default. */
int mcpx_apu_send_policy(void);

/* A title whose GP effects image has been read wires it with apu_gp.h
 * (apu_gp_direct, _eq, _drive, _export, before mcpx_apu_init_standalone):
 * the speaker feeds then come from that model of the image, in 5.1 and in
 * stereo, and the calls above (speaker map, effect-send level) are not
 * used. */

/* The low-pass on the LFE feed of such a title (RECOMP_AUDIO_LFE_LOWPASS,
 * audio.lfe_lowpass: off, 80, 100, 120 Hz; the settings file or the
 * variable, no overlay row; a change is faded over 21 ms). The
 * title's wiring sets it until this or the variable does. Any thread. */
void mcpx_apu_set_lfe_lowpass(int hz);

/* The level of a title's custom soundtrack (apu_level.h): 0 off, 1 quieter,
 * 2 match, 3 louder. RECOMP_AUDIO_CUSTOM_LEVEL, audio.custom_music_level;
 * live, any thread. */
void mcpx_apu_set_custom_level(int mode);

/* The voice processor's HRTF (audio.hrtf, RECOMP_APU_HRTF; on unless set
 * to 0): the ear filters of 3D voices with an HRTF entry. Live, any thread. */
void mcpx_apu_set_hrtf(int on);
int mcpx_apu_hrtf_on(void);

/* The speaker map in use (mcpx_apu_set_speaker_map, or the default). */
void mcpx_apu_speaker_map_get(int8_t map[32]);

/* RECOMP_MIX_TRACE (apu_voice.c, the mix study): the host asks this for who is
 * turning a voice on -- the title's return addresses on the calling guest
 * thread's stack, innermost first, at most max; returns how many. Not set,
 * or the trace off: never called. */
typedef int (*mcpx_apu_voice_tag_fn)(uint32_t *out, int max);
void mcpx_apu_set_voice_tag_hook(mcpx_apu_voice_tag_fn fn);
/* The gain a mixbin reaches its speaker with in 5.1 (the effects level and
 * the title's GP EQ when that is a plain gain; 1 otherwise). Trace only. */
float mcpx_apu_bin_feed_gain(int bin);
/* Trace only: the output before the clamp, per channel, from the DSP stage. */
void mcpx_apu_mix_trace_out(const float *acc, int nch, int n);
int mcpx_apu_mix_trace_on(void);

/* A 440 Hz tone on the output, to check the host device works; it does not
 * go through the title or DirectSound. */
void mcpx_apu_play_test_tone(MCPXAPUState *d);

/* ---- The software mixer ------------------------------------------------
 * DirectSound's bridge (src/audio) can play a buffer here instead of on a
 * hardware voice: the frame thread adds every playing slot to the output
 * after the APU's own mix. Up to APU_MIXER_MAX_VOICES at once. */

#define APU_MIXER_MAX_VOICES 64

typedef struct APUMixerVoice {
    volatile int     active;        /* playing */
    volatile int     looping;       /* back to the start at the end */
    const int16_t   *pcm_data;      /* signed 16-bit samples, interleaved */
    uint32_t         pcm_bytes;     /* the buffer's length */
    uint32_t         num_channels;  /* 1 or 2 */
    uint32_t         sample_rate;   /* the buffer's rate in Hz */
    uint64_t         play_offset; /* Source frame position, 16 fractional bits */
    float            volume;        /* linear, 0..1 */
} APUMixerVoice;

/* A free slot, or -1 when all are taken; give it back with _free_voice. */
int apu_mixer_alloc_voice(void);
void apu_mixer_free_voice(int slot);

/* The slot itself, to fill in before _play. */
APUMixerVoice *apu_mixer_get_voice(int slot);

/* Seek in PCM bytes (rounded down to a whole frame). Returns 0 if invalid. */
int apu_mixer_set_position(int slot, uint32_t byte_offset);

/* Snapshot playback state under the mixer lock; output pointers may be NULL. */
void apu_mixer_get_state(int slot, uint32_t *byte_offset, int *active, int *looping);

/* Start/resume or stop playback without changing the current position. */
void apu_mixer_play(int slot, int looping);
void apu_mixer_stop(int slot);

#ifdef __cplusplus
}
#endif

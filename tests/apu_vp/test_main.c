/* The voice processor against a small fake guest RAM.
 *
 * apu_voice.c (the voice processor AntBox wrote to replace xemu's apu_vp.c)
 * is compiled into this file so its static helpers can be called directly.
 * The checks of hardware behaviour (hw_*) take their values from the spec in
 * ANTBOX.md ("Voice processor rewrite", V1-V16: xemu PR #3105's console
 * measurements), behaviour the old apu_vp.c did not have. The others were written
 * against apu_vp.c and carried over; each failed on the code it was written
 * for:
 *   - adpcm_*: the decode buffers held two 36-byte blocks' worth, so a
 *     wider samples-per-block value overran them on the stack (a mono
 *     voice already at two).
 *   - lock_*: the frame mixed a voice the title held with VOICE_LOCK, mid-
 *     update (xemu's frame waits for it); the wait is bounded, a voice left
 *     locked is not waited for again until unlocked, and a pause ends it.
 *   - ebo_*: EBO is inclusive (DirectSound writes the sample count - 1), but
 *     a fetch that stopped at cbo == ebo wrapped or ended there, so sample
 *     ebo was never played.
 *   - one_shot_tail_*: a voice that ended during a frame's fetch returned
 *     before mixing, so a one-shot's last 1-31 samples were never heard.
 *   - fe_methods_*: the title's methods ran while the front end was trapped
 *     on an idle voice, beside the ISR taking that voice out of its list;
 *     PIO_FREE always read empty.
 *   - fedec_*: every title method rewrote FEDECMETH/FEDECPARAM.
 *   - self_linked_*: an idle voice linked to itself but still reachable
 *     took every trap, and the idle voices after it never got one.
 *   - out_of_range_*: a link past the voice table indexed the tables.
 *
 * Run with: ctest --test-dir <build> */
#include "../../src/apu/apu_voice.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static float int16_to_float(int16_t x) { return x / 32768.0f; }


/* Symbols the VP takes from the rest of the APU. */
MCPXAPUState *g_state;
struct McpxApuDebug g_dbg, g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4];
uint8_t *g_apu_ram_ptr;
/* The HRTF switch (apu_core.c in the program): the test turns it. */
static int s_test_hrtf = 1;
int mcpx_apu_hrtf_on(void) { return s_test_hrtf; }
/* And from the profiler (src/kernel/kernel_prof.c): off. */
int xbox_prof_state_ = 0;
long long xbox_ProfNowUs(void) { return 0; }
void xbox_ProfWait(int what, long long us) { (void)what; (void)us; }
int xbox_ProfInit(void) { return 0; }
/* And the rest of the APU apu_voice.c calls into: no buses, no level meters,
 * no output capture, no GP, the default speaker map. The checks here decode
 * voices; none of these is reached in a way that matters to them. */
void apu_bus_audition_mix(struct apu_bus_rt *rt, float (*mixbins)[APU_BUS_FRAME]) { (void)rt; (void)mixbins; }
int  apu_bus_audition_playing(void) { return 0; }
int  apu_bus_enabled(void) { return 0; }
int  apu_bus_count(void) { return 0; }
struct apu_bus_rt *apu_bus_frame_begin(int channels, const int8_t spk_map[APU_BUS_BINS])
{ (void)channels; (void)spk_map; return NULL; }
void apu_bus_frame_end(struct apu_bus_rt *rt, float (*mixbins)[APU_BUS_FRAME]) { (void)rt; (void)mixbins; }
void apu_bus_get_meters(apu_bus_meters *m) { memset(m, 0, sizeof *m); }
void apu_bus_key(int bus, char *out, size_t n) { (void)bus; if (n) out[0] = 0; }
void apu_bus_mix_voice(struct apu_bus_rt *rt, int bus, float (*mixbins)[APU_BUS_FRAME],
                       const float (*samples)[2], unsigned channels,
                       const int bin[8], const float g[8])
{ (void)rt; (void)bus; (void)mixbins; (void)samples; (void)channels; (void)bin; (void)g; }
int  apu_bus_voice_bus(unsigned voice, unsigned serial, uint32_t buffer_pa,
                       int (*fill)(void *ctx, apu_bus_voice *v), void *ctx)
{ (void)voice; (void)serial; (void)buffer_pa; (void)fill; (void)ctx; return -1; }
int  apu_gp_wired(void) { return 0; }
int  apu_level_active(void) { return 0; }
void apu_level_voice(unsigned voice, unsigned serial,
                     int (*fill)(void *ctx, apu_bus_voice *v), void *ctx,
                     float (*samples)[2], unsigned channels)
{ (void)voice; (void)serial; (void)fill; (void)ctx; (void)samples; (void)channels; }
int  apu_ocap_on(void) { return 0; }
void apu_ocap_voice(const void *a, uint32_t an, const void *b, uint32_t bn)
{ (void)a; (void)an; (void)b; (void)bn; }
float mcpx_apu_bin_feed_gain(int bin) { (void)bin; return 1.0f; }
int  mcpx_apu_gp_export_buffer(MCPXAPUState *d, uint32_t pa) { (void)d; (void)pa; return 0; }
void mcpx_apu_mix_trace_gp(MCPXAPUState *d, FILE *f, unsigned t, uint32_t off, uint32_t end)
{ (void)d; (void)f; (void)t; (void)off; (void)end; }
void mcpx_apu_speaker_map_get(int8_t map[32]) { for (int i = 0; i < 32; i++) map[i] = (int8_t)i; }

#define RAM_SIZE   0x100000u
#define VOICE_BASE 0x10000u   /* NV_PAPU_VPVADDR */
#define SGE_BASE   0x20000u   /* NV_PAPU_VPSGEADDR */
#define DATA_BASE  0x30000u   /* what SGE entry 0 names */

static uint8_t *s_ram;
static int s_failures;

uint8_t *mcpx_apu_phys(uint64_t addr)
{
    if (addr >= RAM_SIZE) {
        fprintf(stderr, "FAIL: guest access at 0x%llX is outside the fake RAM\n",
                (unsigned long long)addr);
        exit(1);
    }
    return s_ram + addr;
}

const char *mcpx_apu_phys_class(uint64_t addr) { (void)addr; return "fake"; }
int apu_env_on(const char *name) { (void)name; return 0; }
ApuIrqStats apu_irq_stats;

#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: ", __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); s_failures++; } } while (0)

static void set_voice_reg(uint16_t v, uint32_t reg, uint32_t value)
{
    memcpy(s_ram + VOICE_BASE + v * NV_PAVS_SIZE + reg, &value, 4);
}

/* Voice 0: an ADPCM mono buffer voice whose block holds `blocks` * 36 bytes,
 * the data read through SGE entries 0 and 1. */
static void setup_adpcm_voice(MCPXAPUState *d, unsigned blocks)
{
    uint32_t fmt = (NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM << 30) |
                   (((blocks - 1) & 0x1F) << 16);
    uint32_t sge[4] = { DATA_BASE, 0, DATA_BASE + 0x1000u, 0 };

    memset(s_ram, 0, RAM_SIZE);
    memset(d, 0, sizeof(*d));
    d->regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d->regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
    memcpy(s_ram + SGE_BASE, sge, sizeof(sge));
    set_voice_reg(0, NV_PAVS_VOICE_CFG_FMT, fmt);
    set_voice_reg(0, NV_PAVS_VOICE_PAR_NEXT, 0x1000);         /* EBO */

    /* A block header (predictor 0, step index 20) and varied nibbles. */
    s_ram[DATA_BASE + 2] = 20;
    for (unsigned i = 4; i < 36u * blocks; i++)
        s_ram[DATA_BASE + i] = (uint8_t)(i * 37u + 11u);
}

static void adpcm_wide_block_decodes(void)
{
    static MCPXAPUState d;
    float samples[NUM_SAMPLES_PER_FRAME][2];
    int16_t expect[65 * ADPCM_MAX_BLOCKS * 2];

    for (unsigned blocks = 1; blocks <= ADPCM_MAX_BLOCKS; blocks++) {
        setup_adpcm_voice(&d, blocks);
        adpcm_decode_block(expect, s_ram + DATA_BASE, 36u * blocks, 1);
        memset(samples, 0, sizeof(samples));
        int n = voice_fetch(&d, 0, samples, NUM_SAMPLES_PER_FRAME);
        CHECK(n == NUM_SAMPLES_PER_FRAME, "%u blocks: %d samples", blocks, n);
        for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
            if (samples[i][0] != int16_to_float(expect[i])) {
                CHECK(0, "%u blocks: sample %d is %f, decoder says %f",
                      blocks, i, samples[i][0], int16_to_float(expect[i]));
                break;
            }
    }
}

static void adpcm_whole_field_fits(void)
{
    /* samples-per-block is 5 bits plus one: the buffers hold every value
     * the descriptor can name, so adpcm_wide_block_decodes covers them all
     * and no voice is ever refused (upstream 19f9e29f). */
    CHECK(ADPCM_MAX_BLOCKS >= 0x1F + 1, "ADPCM_MAX_BLOCKS %d < 32", ADPCM_MAX_BLOCKS);
}

/* ---- 16-bit PCM buffer voices ------------------------------------------ */

#define TV        100u        /* a 2D voice: no HRTF, its own bins */
#define FEN_BASE  0xE0000u    /* notifier memory */

static int16_t pcm_value(unsigned i) { return (int16_t)(1000 + 100 * (int)i); }

/* Voice TV, alone on the 2D list: mono S16, `n` samples (EBO n - 1) of
 * pcm_value at DATA_BASE, pitch 0 (rate 1), envelope off (level 1), every
 * send to bin 0 at full volume. */
static void setup_pcm_voice(MCPXAPUState *d, unsigned n, bool loop)
{
    uint32_t fmt = ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30) |
                   ((uint32_t)NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28) |
                   (loop ? NV_PAVS_VOICE_CFG_FMT_LOOP : 0);
    uint32_t sge[4] = { DATA_BASE, 0, DATA_BASE + 0x1000u, 0 };

    memset(s_ram, 0, RAM_SIZE);
    memset(d, 0, sizeof(*d));
    d->regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d->regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
    d->regs[NV_PAPU_FENADDR] = FEN_BASE;
    d->regs[NV_PAPU_TVL2D] = TV;
    d->regs[NV_PAPU_TVL3D] = 0xFFFF;
    d->regs[NV_PAPU_TVLMP] = 0xFFFF;
    d->vp.idle_trap_last = 0xFFFF;
    memcpy(s_ram + SGE_BASE, sge, sizeof(sge));
    set_voice_reg(TV, NV_PAVS_VOICE_CFG_FMT, fmt);
    set_voice_reg(TV, NV_PAVS_VOICE_PAR_NEXT, n - 1);                 /* EBO */
    set_voice_reg(TV, NV_PAVS_VOICE_TAR_PITCH_LINK, 0xFFFF);          /* end of list */
    set_voice_reg(TV, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE);
    for (unsigned i = 0; i < n; i++) {
        int16_t x = pcm_value(i);
        memcpy(s_ram + DATA_BASE + 2 * i, &x, 2);
    }
}

static bool voice_active(MCPXAPUState *d)
{
    return vword(d, TV, NV_PAVS_VOICE_PAR_STATE,
                          NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE) != 0;
}

static uint32_t voice_cbo(MCPXAPUState *d)
{
    return vword(d, TV, NV_PAVS_VOICE_PAR_OFFSET,
                          NV_PAVS_VOICE_PAR_OFFSET_CBO);
}


/* Bin 0 gets the voice from all 8 of its sends, each at gain 1. */
static float bin0_expect(unsigned i) { return 8.0f * int16_to_float(pcm_value(i)); }

/* A voice's first frame fades in from silence (V2): sample i at i/32 of
 * its gain. */
static float first_frame(unsigned i) { return (float)(16384u * i / 32u) / 16384.0f; }

static void run_frame(MCPXAPUState *d, float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME])
{
    memset(mix, 0, sizeof(float) * NUM_MIXBINS * NUM_SAMPLES_PER_FRAME);
    mcpx_apu_vp_frame(d, mix);
}

/* ---- VOICE_LOCK --------------------------------------------------------- */

static MCPXAPUState s_ld;
static volatile int s_helper_done;

/* The title's thread: it rewrites the voice's samples (its update) and
 * unlocks, each under d->lock as its PIO writes are, so it can only run
 * while the frame has dropped the lock to wait. */
static void *title_update_then_unlock(void *arg)
{
    MCPXAPUState *d = (MCPXAPUState *)arg;
    qemu_mutex_lock(&d->lock);
    for (unsigned i = 0; i < 64; i++) {
        int16_t x = (int16_t)-pcm_value(i);
        memcpy(s_ram + DATA_BASE + 2 * i, &x, 2);
    }
    d->regs[NV_PAPU_FECV] = TV;
    qemu_mutex_unlock(&d->lock);
    mcpx_apu_vp_write(d, NV1BA0_PIO_VOICE_LOCK, 0, 4);
    s_helper_done = 1;
    return NULL;
}

static void lock_frame_waits_for_unlock(void)
{
    MCPXAPUState *d = &s_ld;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    QemuThread t;
    unsigned waits0 = s_lock_waits;

    setup_pcm_voice(d, 64, true);
    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);
    d->regs[NV_PAPU_FECV] = TV;
    fe_run(d, NV1BA0_PIO_VOICE_LOCK, 1);

    s_helper_done = 0;
    qemu_mutex_lock(&d->lock);           /* the frame thread holds it */
    qemu_thread_create(&t, "title", title_update_then_unlock, d, QEMU_THREAD_JOINABLE);
    run_frame(d, mix);
    qemu_mutex_unlock(&d->lock);
    qemu_thread_join(&t);

    CHECK(s_helper_done, "title thread did not finish");
    CHECK(s_lock_waits == waits0 + 1, "frame waited %u times, expected 1",
          s_lock_waits - waits0);
    CHECK(!voice_is_locked(d, TV), "voice still locked");
    /* Mixed after the update: the rewritten (negated) samples, faded in. */
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float want = -bin0_expect((unsigned)i) * first_frame((unsigned)i);
        if (fabsf(mix[0][i] - want) > 1e-5f) {
            CHECK(0, "sample %d is %f, expected the updated %f (mixed mid-update?)",
                  i, mix[0][i], want);
            break;
        }
    }
}

static void lock_wait_is_bounded_then_exempt(void)
{
    MCPXAPUState *d = &s_ld;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    unsigned to0 = s_lock_wait_timeouts, waits0;
    int64_t t0, t1;

    setup_pcm_voice(d, 64, true);
    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);
    d->regs[NV_PAPU_FECV] = TV;
    fe_run(d, NV1BA0_PIO_VOICE_LOCK, 1);     /* and never unlocked */

    qemu_mutex_lock(&d->lock);
    t0 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    run_frame(d, mix);
    t1 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    CHECK(s_lock_wait_timeouts == to0 + 1, "bound reached %u times, expected 1",
          s_lock_wait_timeouts - to0);
    /* A 2 ms bound; generous for a loaded host. */
    CHECK(t1 - t0 < 100000, "first frame took %lld us", (long long)(t1 - t0));
    CHECK(fabsf(mix[0][31] - bin0_expect(31) * first_frame(31)) < 1e-5f,
          "voice not mixed as it stands after the bound (%f)", mix[0][31]);

    /* Left locked: the next frame does not wait for it again. */
    waits0 = s_lock_waits;
    run_frame(d, mix);
    CHECK(s_lock_waits == waits0, "waited again for a voice left locked");
    CHECK(fabsf(mix[0][0] - bin0_expect(32)) < 1e-5f,
          "exempt voice not mixed on (%f)", mix[0][0]);

    /* Unlocked and locked again: waited for afresh. */
    fe_run(d, NV1BA0_PIO_VOICE_LOCK, 0);
    CHECK(!(d->vp.lock_wait_exempt[TV / 64] & (1ULL << (TV % 64))),
          "unlock left the voice exempt");
    fe_run(d, NV1BA0_PIO_VOICE_LOCK, 1);
    waits0 = s_lock_waits;
    run_frame(d, mix);
    CHECK(s_lock_waits == waits0 + 1, "relocked voice not waited for");
    qemu_mutex_unlock(&d->lock);
}

static void lock_wait_gives_up_on_pause(void)
{
    MCPXAPUState *d = &s_ld;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    unsigned waits0 = s_lock_waits, to0 = s_lock_wait_timeouts;

    setup_pcm_voice(d, 64, true);
    qemu_mutex_init(&d->lock);
    qemu_cond_init(&d->cond);
    d->regs[NV_PAPU_FECV] = TV;
    fe_run(d, NV1BA0_PIO_VOICE_LOCK, 1);
    d->pause_requested = true;
    qemu_mutex_lock(&d->lock);
    run_frame(d, mix);
    qemu_mutex_unlock(&d->lock);
    CHECK(s_lock_waits == waits0 && s_lock_wait_timeouts == to0,
          "waited for a locked voice with a pause requested");
}

/* ---- EBO inclusive ------------------------------------------------------ */

/* An 8-sample loop (EBO 7) fetched 7 at a time plays 0..7, 0..7, ...: with
 * cbo >= ebo it wrapped at cbo 7 and played 0..6 over and over. A fetch
 * stops at the wrap, so the calls give 7, 1, 7, 1, ... */
static void ebo_loop_plays_last_sample(void)
{
    static MCPXAPUState d;
    float smp[8][2];
    unsigned expect = 0;

    setup_pcm_voice(&d, 8, true);
    for (int call = 0; call < 8; call++) {
        int n = voice_fetch(&d, TV, smp, 7);
        CHECK(n == (call & 1 ? 1 : 7), "call %d: %d samples", call, n);
        for (int i = 0; i < n; i++, expect = (expect + 1) % 8)
            if (smp[i][0] != int16_to_float(pcm_value(expect))) {
                CHECK(0, "call %d sample %d is %f, expected sample %u",
                      call, i, smp[i][0], expect);
                return;
            }
    }
    CHECK(voice_active(&d), "looping voice ended");
}

/* A one-shot (EBO 7) fetched 7 then 7: still on after the first, the second
 * gives sample 7 alone and ends it with CBO at EBO. */
static void ebo_one_shot_plays_last_sample(void)
{
    static MCPXAPUState d;
    float smp[8][2];

    setup_pcm_voice(&d, 8, false);
    int n = voice_fetch(&d, TV, smp, 7);
    CHECK(n == 7, "first fetch %d samples", n);
    CHECK(voice_active(&d), "one-shot ended before its last sample");
    n = voice_fetch(&d, TV, smp, 7);
    CHECK(n == 1, "second fetch %d samples, expected 1", n);
    CHECK(n < 1 || smp[0][0] == int16_to_float(pcm_value(7)),
          "last sample %f, expected sample 7", smp[0][0]);
    CHECK(!voice_active(&d), "one-shot still on after its last sample");
    CHECK(voice_cbo(&d) == 7, "ended voice has CBO %u, expected 7", voice_cbo(&d));
}

/* ---- the frame a one-shot ends in --------------------------------------- */

/* A 40-sample one-shot at pitch 0: frame 2 holds its last samples, 32..39,
 * then silence, and the voice is off. The resampler fetches 4 samples ahead
 * of what it plays; when the fetch ends the voice, the window runs on into
 * silence for the rest of the frame, so sample 39 (EBO) is heard. */
static void one_shot_tail_is_mixed(void)
{
    static MCPXAPUState d;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    setup_pcm_voice(&d, 40, false);
    run_frame(&d, mix);
    CHECK(voice_active(&d), "one-shot ended in its first frame");
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        if (fabsf(mix[0][i] - bin0_expect((unsigned)i) * first_frame((unsigned)i)) > 1e-5f) {
            CHECK(0, "frame 1 sample %d is %f, expected %f", i, mix[0][i],
                  bin0_expect((unsigned)i) * first_frame((unsigned)i));
            break;
        }
    run_frame(&d, mix);
    CHECK(!voice_active(&d), "one-shot still on after its end");
    for (unsigned i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float want = i < 8 ? bin0_expect(32 + i) : 0.0f;
        if (fabsf(mix[0][i] - want) > 1e-5f) {
            CHECK(0, "frame 2 sample %u is %f, expected %f", i, mix[0][i], want);
            break;
        }
    }
}

/* ---- hardware behaviour (ANTBOX.md V1-V16) ------------------------------ */

/* V6: the interpolator's weights at half a sample are 1225, -245, 49, -5
 * over 2048 on each side; at a whole position the sample itself. */
static void hw_lagrange_weights(void)
{
    static const float half[8] = { -5, 49, -245, 1225, 1225, -245, 49, -5 };
    tables_build();
    for (int k = 0; k < 8; k++) {
        CHECK(s_lagrange[128][k] == half[k] / 2048.0f, "half-sample weight %d is %.9f, expected %.9f",
              k, s_lagrange[128][k], half[k] / 2048.0f);
        CHECK(s_lagrange[0][k] == (k == 3 ? 1.0f : 0.0f), "whole-position weight %d is %f", k,
              s_lagrange[0][k]);
    }
}

/* V6: a fresh voice's first output is sample 0; at half rate (step 0x8000)
 * every other output lies half-way, the 8-point sum over the window (the
 * samples before sample 0 read as 0). */
static void hw_resampler_half_rate(void)
{
    static MCPXAPUState d;
    float out[NUM_SAMPLES_PER_FRAME][2];
    uint32_t step[NUM_SAMPLES_PER_FRAME];
    static const float w[8] = { -5, 49, -245, 1225, 1225, -245, 49, -5 };

    setup_pcm_voice(&d, 64, true);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        step[i] = 0x8000;
    CHECK(voice_resample(&d, TV, out, step, NUM_SAMPLES_PER_FRAME, true) == NUM_SAMPLES_PER_FRAME,
          "half rate made fewer outputs");
    for (int k = 0; k < 12; k++) {
        float want;
        int c = k / 2;                  /* centre sample */
        if (k % 2 == 0) {
            want = int16_to_float(pcm_value((unsigned)c));
        } else {
            want = 0.0f;
            for (int j = 0; j < 8; j++) {
                int s = c - 3 + j;
                if (s >= 0)
                    want += w[j] / 2048.0f * int16_to_float(pcm_value((unsigned)s));
            }
        }
        if (fabsf(out[k][0] - want) > 1e-6f) {
            CHECK(0, "half rate output %d is %f, expected %f", k, out[k][0], want);
            break;
        }
    }
    /* The last of 32 outputs at half a sample each is half-way past sample
     * 15, with four samples ahead of it in the window: 0..19 taken, CBO 20. */
    CHECK(voice_cbo(&d) == 20, "CBO %u after 32 half-rate outputs, expected 20", voice_cbo(&d));
}

/* V1: the attenuation curve's nodes and its ends. */
static void hw_attenuation_curve(void)
{
    tables_build();
    CHECK(gain_of_attenuation(0) == 16384, "0 dB gain %u", gain_of_attenuation(0));
    CHECK(gain_of_attenuation(-5) == 16384, "negative attenuation gain %u", gain_of_attenuation(-5));
    CHECK(gain_of_attenuation(64) == 4 * 3650, "1 dB gain %u, expected %u", gain_of_attenuation(64), 4 * 3650);
    CHECK(gain_of_attenuation(6 * 64) == 4 * 2052, "6 dB gain %u", gain_of_attenuation(6 * 64));
    CHECK(gain_of_attenuation(32) == (256 * 4095 - 4 * (4095 - 3650) * 32) >> 6,
          "0.5 dB gain %u", gain_of_attenuation(32));
    CHECK(s_db_node[48] == 16 && s_db_node[56] == 16 * 7 / 15, "the 48..63 dB line (%u, %u)",
          s_db_node[48], s_db_node[56]);
    CHECK(gain_of_attenuation(63 * 64) == 0 && gain_of_attenuation(0xFFF) == 0, "63 dB not silent");
}

/* A voice's amplitude envelope set up for envelope_step. */
static void env_setup(MCPXAPUState *d, unsigned phase, uint32_t count, uint32_t env0,
                      uint32_t enva, uint32_t release)
{
    setup_pcm_voice(d, 64, true);
    vword_set(d, TV, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR, phase);
    vword_set(d, TV, NV_PAVS_VOICE_CUR_ECNT, NV_PAVS_VOICE_CUR_ECNT_EACOUNT, count);
    set_voice_reg(TV, NV_PAVS_VOICE_CFG_ENV0, env0);
    set_voice_reg(TV, NV_PAVS_VOICE_CFG_ENVA, enva);
    set_voice_reg(TV, NV_PAVS_VOICE_TAR_LFO_ENV, release);
}

/* V3: attack rises in 2048ths over 16R frames, hold lasts 16T + 1 frames,
 * decay falls by e^(-1/2R) a frame to the sustain level, release ends at
 * 15R frames and the voice is turned off on the frame after. */
static void hw_envelope_phases(void)
{
    static MCPXAPUState d;
    float lv;

    /* Attack R=1, hold T=0, decay R=4, sustain 128. */
    env_setup(&d, NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK, 0, 1, (128u << 24) | 4u, 0);
    for (int f = 1; f <= 16; f++) {
        lv = envelope_step(&d, TV, &s_env_a);
        CHECK(lv == floorf(2048.0f * f / 16.0f) / 2048.0f, "attack frame %d level %f", f, lv);
    }
    CHECK(vword(&d, TV, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR) ==
          NV_PAVS_VOICE_PAR_STATE_EFCUR_HOLD, "attack did not end after 16 frames");
    lv = envelope_step(&d, TV, &s_env_a);   /* hold, count 0: one frame */
    CHECK(lv == 1.0f, "hold level %f", lv);
    for (int f = 1; ; f++) {
        float want = floorf(2048.0f * expf(-(float)f / 8.0f));
        lv = envelope_step(&d, TV, &s_env_a);
        if (vword(&d, TV, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR) ==
            NV_PAVS_VOICE_PAR_STATE_EFCUR_SUSTAIN) {
            CHECK(lv == floorf(128 * 2048.0f / 255.0f) / 2048.0f, "decay ended at %f", lv);
            CHECK(f == 6, "decay took %d frames, expected 6", f);
            break;
        }
        CHECK(fabsf(lv * 2048.0f - want) <= 1.0f, "decay frame %d level %f, want %f", f, lv * 2048, want);
        if (f > 100) { CHECK(0, "decay never ended"); break; }
    }

    /* Release R=2 from level byte 255: 30 frames, then force release. */
    env_setup(&d, NV_PAVS_VOICE_PAR_STATE_EFCUR_RELEASE, 32, 0, 0, 2);
    vword_set(&d, TV, NV_PAVS_VOICE_PAR_OFFSET, NV_PAVS_VOICE_PAR_OFFSET_EALVL, 255);
    lv = envelope_step(&d, TV, &s_env_a);
    CHECK(lv == 2040.0f / 2048.0f, "release's first frame %f, expected the level byte", lv);
    for (int f = 1; f < 30; f++)
        lv = envelope_step(&d, TV, &s_env_a);
    CHECK(lv > 0.0f, "release ended early");
    lv = envelope_step(&d, TV, &s_env_a);
    CHECK(lv == 0.0f && vword(&d, TV, NV_PAVS_VOICE_PAR_STATE, NV_PAVS_VOICE_PAR_STATE_EACUR) ==
          NV_PAVS_VOICE_PAR_STATE_EFCUR_FORCE_RELEASE, "release did not end at 15R frames");
    envelope_step(&d, TV, &s_env_a);
    CHECK(!voice_active(&d), "force release left the voice on");

    /* The filter envelope reads 0 while off, the amplitude one 1. */
    env_setup(&d, 0, 0, 0, 0, 0);
    CHECK(envelope_step(&d, TV, &s_env_f) == 0.0f && envelope_step(&d, TV, &s_env_a) == 1.0f,
          "off envelopes");
}

/* V14: HRIR taps are sign-magnitude minifloats. */
static void hw_hrir_taps(void)
{
    CHECK(hrir_tap(0x40) == 1.0f / 16.0f, "0x40 is %f, expected 1/16", hrir_tap(0x40));
    CHECK(hrir_tap(0x7F) == 31.0f / 32.0f, "0x7F is %f", hrir_tap(0x7F));
    CHECK(hrir_tap(0x01) == 1.0f / 2048.0f, "0x01 is %f", hrir_tap(0x01));
    CHECK(hrir_tap(0x81) == -1.0f / 2048.0f, "0x81 is %f", hrir_tap(0x81));
    CHECK(hrir_tap(0x10) == 16.0f / 2048.0f, "0x10 is %f", hrir_tap(0x10));
}

/* V4, V16: the LFO methods are stored; the output SGE offset is not written
 * into the voices' SGE table. */
static void hw_front_end_methods(void)
{
    static MCPXAPUState d;
    uint32_t sge0;

    setup_pcm_voice(&d, 64, true);
    d.regs[NV_PAPU_FECV] = TV;
    fe_run(&d, 0x350, 0x00120034);
    fe_run(&d, 0x370, 0x80402010);
    CHECK(vword(&d, TV, 0x50, 0xFFFFFFFFu) == 0x00120034, "LFO delay not stored");
    CHECK(vword(&d, TV, 0x70, 0xFFFFFFFFu) == 0x80402010, "LFO mod not stored");
    memcpy(&sge0, s_ram + SGE_BASE, 4);
    fe_run(&d, NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE, 0);
    fe_run(&d, NV1BA0_PIO_SET_CURRENT_OUTBUF_SGE_OFFSET, 0x5000);
    CHECK(!memcmp(&sge0, s_ram + SGE_BASE, 4), "output SGE offset overwrote the voices' SGE 0");
}

/* V2: a volume change ramps across the next frame, sample by sample. */
static void hw_gain_ramp(void)
{
    static MCPXAPUState d;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    setup_pcm_voice(&d, 64, true);
    run_frame(&d, mix);
    run_frame(&d, mix);                 /* settled at unity */
    /* Route 0 alone to bin 0, now 6 dB down; the others to bins 1-7. */
    set_voice_reg(TV, NV_PAVS_VOICE_CFG_VBIN,
                  0u | (1u << 5) | (2u << 10) | (3u << 16) | (4u << 21) | (5u << 26));
    set_voice_reg(TV, NV_PAVS_VOICE_CFG_FMT,
                  ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30) |
                  ((uint32_t)NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28) |
                  NV_PAVS_VOICE_CFG_FMT_LOOP | 6u | (7u << 5));
    set_voice_reg(TV, NV_PAVS_VOICE_TAR_VOLA, (6u * 64) << 4);
    run_frame(&d, mix);
    {
        uint32_t to = gain_of_attenuation(6 * 64);
        for (unsigned i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
            int g = 16384 + (((int)to - 16384) * (int)i - 31) / 32;
            float want = int16_to_float(pcm_value(i)) * (float)g / 16384.0f;
            if (fabsf(mix[0][i] - want) > 1e-5f) {
                CHECK(0, "ramp sample %u is %f, expected %f", i, mix[0][i], want);
                break;
            }
        }
    }
}

/* V7: a 3D voice without an HRTF entry plays mono and its routes 0-3 are
 * silent; a stereo 3D voice plays its first channel. */
static void hw_3d_voice_routes(void)
{
    static MCPXAPUState d;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const uint16_t v3 = 5;

    setup_pcm_voice(&d, 64, true);
    /* Move the voice to the 3D list as voice 5, stereo, bins 0-3 via the
     * HRTF submixes (to 10..13), routes 4-7 to bins 4..7. */
    memcpy(s_ram + VOICE_BASE + v3 * NV_PAVS_SIZE, s_ram + VOICE_BASE + TV * NV_PAVS_SIZE, NV_PAVS_SIZE);
    d.regs[NV_PAPU_TVL2D] = 0xFFFF;
    d.regs[NV_PAPU_TVL3D] = v3;
    set_voice_reg(v3, NV_PAVS_VOICE_CFG_FMT,
                  ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30) |
                  ((uint32_t)NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28) |
                  NV_PAVS_VOICE_CFG_FMT_LOOP | NV_PAVS_VOICE_CFG_FMT_STEREO |
                  6u | (7u << 5) | (1u << 16));  /* two samples a block */
    set_voice_reg(v3, NV_PAVS_VOICE_CFG_VBIN, (4u << 21) | (5u << 26));
    set_voice_reg(v3, NV_PAVS_VOICE_CFG_HRTF_TARGET, 0xFFFF);
    for (int k = 0; k < 4; k++)
        d.vp.hrtf_submix[k] = (uint8_t)(10 + k);
    run_frame(&d, mix);
    for (int b = 10; b < 14; b++)
        CHECK(mix[b][16] == 0.0f, "route to bin %d of a 3D voice without HRTF is %f", b, mix[b][16]);
    /* Stereo frames l = pcm(2i), r = pcm(2i+1): routes 4-7 play l only. */
    for (int b = 4; b < 8; b++) {
        float want = int16_to_float(pcm_value(32)) * first_frame(16);
        CHECK(fabsf(mix[b][16] - want) < 1e-6f,
              "3D route %d took %f, expected the left channel %f", b, mix[b][16], want);
    }
}

/* V14 through a whole frame: a mono 3D voice with an HRTF entry goes
 * through the filter, each ear getting the entry's taps. With tap 0 alone
 * and no interaural delay, an ear is exactly tap x the voice, so routes 0-1
 * (left) and 2-3 (right) are the HRTF-off output times the ear's tap, and
 * routes 4-7 (the voice) do not change. HRTF off: the ears are the voice. */
static void hrtf_3d_setup(MCPXAPUState *d, uint16_t v3, float tap_l, float tap_r)
{
    setup_pcm_voice(d, 64, true);
    memcpy(s_ram + VOICE_BASE + v3 * NV_PAVS_SIZE, s_ram + VOICE_BASE + TV * NV_PAVS_SIZE, NV_PAVS_SIZE);
    d->regs[NV_PAPU_TVL2D] = 0xFFFF;
    d->regs[NV_PAPU_TVL3D] = v3;
    set_voice_reg(v3, NV_PAVS_VOICE_CFG_FMT,
                  ((uint32_t)NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16 << 30) |
                  ((uint32_t)NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16 << 28) |
                  NV_PAVS_VOICE_CFG_FMT_LOOP | 6u | (7u << 5));
    set_voice_reg(v3, NV_PAVS_VOICE_CFG_VBIN, (4u << 21) | (5u << 26));
    set_voice_reg(v3, NV_PAVS_VOICE_CFG_HRTF_TARGET, 3);      /* entry 3 */
    for (int k = 0; k < 4; k++)
        d->vp.hrtf_submix[k] = (uint8_t)(10 + k);
    memset(&d->vp.hrtf.entries[3], 0, sizeof(d->vp.hrtf.entries[3]));
    d->vp.hrtf.entries[3].hrir[0][0] = tap_l;
    d->vp.hrtf.entries[3].hrir[1][0] = tap_r;
    d->vp.hrtf.entries[3].itd = 0.0f;
}

static void hw_3d_voice_hrtf(void)
{
    static MCPXAPUState d;
    static float off[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME], on[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    const float tap_l = 1.0f / 16.0f, tap_r = 31.0f / 32.0f;   /* V14 minifloats 0x40, 0x7F */
    unsigned voices0, frames0, voices1, frames1;

    s_test_hrtf = 0;
    hrtf_3d_setup(&d, 5, tap_l, tap_r);
    run_frame(&d, off);
    mcpx_apu_vp_hrtf_stats(&voices0, &frames0);

    s_test_hrtf = 1;
    hrtf_3d_setup(&d, 5, tap_l, tap_r);
    run_frame(&d, on);
    mcpx_apu_vp_hrtf_stats(&voices1, &frames1);

    CHECK(off[10][16] != 0.0f && off[12][16] != 0.0f, "HRTF off: the ears are silent");
    CHECK(off[10][16] == off[4][16], "HRTF off: the left ear is not the voice");
    CHECK(frames1 == frames0 + 1, "the HRTF did not run (%u voice-frames, was %u)", frames1, frames0);
    CHECK(voices1 >= 1, "no voice counted as filtered");
    for (unsigned i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        for (int b = 10; b < 14; b++) {
            float want = off[b][i] * (b < 12 ? tap_l : tap_r);
            if (fabsf(on[b][i] - want) > 1e-6f) {
                CHECK(0, "bin %d sample %u through the HRTF is %f, expected %f", b, i, on[b][i], want);
                return;
            }
        }
        for (int b = 4; b < 8; b++)
            if (on[b][i] != off[b][i]) {
                CHECK(0, "route bin %d changed with the HRTF on (%f, %f)", b, on[b][i], off[b][i]);
                return;
            }
    }
}

/* V15: a multipass voice reads its bin rounded to 24 bits and scaled by its
 * format headroom. */
static void hw_multipass_read(void)
{
    static MCPXAPUState d;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    setup_pcm_voice(&d, 64, true);
    set_voice_reg(TV, NV_PAVS_VOICE_CFG_FMT, NV_PAVS_VOICE_CFG_FMT_MULTIPASS |
                  (31u << 16) | (2u << 13));
    memset(mix, 0, sizeof(mix));
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        mix[31][i] = 0.1f + 3e-8f;
    mcpx_apu_vp_frame(&d, mix);
    {
        float x = floorf((0.1f + 3e-8f) * 8388608.0f + 0.5f) / 8388608.0f * 4.0f;
        float want = 8.0f * x * first_frame(31);
        CHECK(fabsf(mix[0][31] - want) < 1e-6f, "multipass sample %f, expected %f", mix[0][31], want);
    }
}

/* While the front end is trapped, the hardware decodes no method: the title's
 * wait in the PIO FIFO and run, in order, once the ISR resumes it. Run at
 * once, they raced the ISR's unlinking of the trapped voice (JSRF lost a
 * VOICE_ON's voice that way, and with it its level music). From upstream
 * #387 (Eric Moffett 25af649c4, fcf1dbb22a1e, MIT). PIO_FREE counts what is
 * queued (alokdhir 8c451f0cfa, MIT). */
static void fe_methods_wait_while_trapped(void)
{
    static MCPXAPUState d;

    memset(&d, 0, sizeof(d));
    qemu_mutex_init(&d.lock);
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;

    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 3, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 3, "a method did not run on a running front end");
    CHECK(mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80,
          "PIO_FREE with nothing queued is %u, expected 0x80",
          (unsigned)mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4));

    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 6, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 7, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 3 && d.regs[NV_PAPU_FEAV] == 0,
          "a method ran while the front end was trapped (FECV %u, FEAV %u)",
          d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);
    CHECK(mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80 - 3 * 4,
          "PIO_FREE with three queued is 0x%X, expected 0x74",
          (unsigned)mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4));

    /* A FECTL write that leaves it trapped runs nothing. */
    mcpx_apu_fe_resumed(&d);
    CHECK(d.regs[NV_PAPU_FECV] == 3, "the queue ran while still trapped");

    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* the ISR resumes */
    mcpx_apu_fe_resumed(&d);
    CHECK(d.regs[NV_PAPU_FECV] == 7 && d.regs[NV_PAPU_FEAV] == 6,
          "the queued methods did not run in order on resume (FECV %u, FEAV %u)",
          d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);
    CHECK(mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4) == 0x80,
          "PIO_FREE after the drain is 0x%X, expected 0x80",
          (unsigned)mcpx_apu_vp_read(&d, NV1BA0_PIO_FREE, 4));

    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 9, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 9, "a method after the resume did not run at once");

    /* The ISR's FECTL write stores "running" before mcpx_apu_fe_resumed
     * takes the lock. A method from another thread in between must not run
     * ahead of the ones still queued: it drains them first. */
    d.regs[NV_PAPU_FEAV] = 0;
    d.regs[NV_PAPU_FECTL] |= NV_PAPU_FECTL_FEMETHMODE_TRAPPED;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 11, 4);
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_ANTECEDENT_VOICE, 12, 4);
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;   /* resumed, not yet drained */
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 13, 4);
    CHECK(d.regs[NV_PAPU_FECV] == 13 && d.regs[NV_PAPU_FEAV] == 12,
          "a method between the resume and the drain ran ahead of the queue"
          " (FECV %u, FEAV %u)", d.regs[NV_PAPU_FECV], d.regs[NV_PAPU_FEAV]);
    mcpx_apu_fe_resumed(&d);                              /* the late drain */
    CHECK(d.regs[NV_PAPU_FECV] == 13,
          "the late drain replayed methods already run (FECV %u)",
          d.regs[NV_PAPU_FECV]);
    qemu_mutex_destroy(&d.lock);
}

/* FEDECMETH/FEDECPARAM are the trapped method, for the ISR: a title method
 * must not overwrite them (rtaranu 4ac621e0e5e2, upstream #367, MIT). */
static void fedec_only_by_trap(void)
{
    static MCPXAPUState d;

    memset(&d, 0, sizeof(d));
    qemu_mutex_init(&d.lock);
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    fe_run(&d, SE2FE_IDLE_VOICE, 0x21);
    CHECK(d.regs[NV_PAPU_FEDECMETH] == SE2FE_IDLE_VOICE
          && d.regs[NV_PAPU_FEDECPARAM] == 0x21,
          "the trap did not set FEDECMETH/PARAM (%X, %X)",
          d.regs[NV_PAPU_FEDECMETH], d.regs[NV_PAPU_FEDECPARAM]);
    /* Resumed, and a title method: the decode registers keep the trap's. */
    d.regs[NV_PAPU_FECTL] &= ~NV_PAPU_FECTL_FEMETHMODE;
    mcpx_apu_vp_write(&d, NV1BA0_PIO_SET_CURRENT_VOICE, 5, 4);
    CHECK(d.regs[NV_PAPU_FEDECPARAM] == 0x21,
          "a title method overwrote FEDECPARAM (%X)", d.regs[NV_PAPU_FEDECPARAM]);
    qemu_mutex_destroy(&d.lock);
}

/* 2D list 0x13 -> 0x17 -> 0x17 (the ISR linked 0x17 to itself to take it
 * out, but 0x13 still points at it), then the 3D list's idle 0x20. All idle;
 * 0x13 trapped last. 0x17 must be cut out and the trap go to 0x20, not to
 * 0x17 again, which left JSRF's DirectSound waiting on 0x20 for good
 * (upstream #387, Eric Moffett 25af649c4, MIT). */
static void self_linked_idle_voice_is_cut_out(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    qemu_mutex_init(&d.lock);
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d.regs[NV_PAPU_TVL2D] = 0x13;
    d.regs[NV_PAPU_TVL3D] = 0x20;
    d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    d.vp.idle_trap_last = 0x13;
    vword_set(&d, 0x13, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0x17);
    vword_set(&d, 0x17, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0x17);
    vword_set(&d, 0x20, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xFFFF);

    qemu_mutex_lock(&d.lock);
    mcpx_apu_vp_frame(&d, mixbins);
    qemu_mutex_unlock(&d.lock);
    CHECK((d.regs[NV_PAPU_FECTL] & NV_PAPU_FECTL_FEMETHMODE)
              == NV_PAPU_FECTL_FEMETHMODE_TRAPPED, "no idle-voice trap");
    CHECK(d.regs[NV_PAPU_FEDECPARAM] == 0x20,
          "trapped on voice 0x%X, expected 0x20 behind the self-linked 0x17",
          d.regs[NV_PAPU_FEDECPARAM]);
    CHECK(vword(&d, 0x13, NV_PAVS_VOICE_TAR_PITCH_LINK,
                         NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE) == 0xFFFF,
          "0x13 still links to the self-linked 0x17");
    qemu_mutex_destroy(&d.lock);
}

/* A link past the voice table (read mid-relink) ends the list instead of
 * indexing the tables with it (MarkPremier 46a36953a, MIT). The idle voice
 * before it still traps. */
static void out_of_range_link_ends_list(void)
{
    static MCPXAPUState d;
    static float mixbins[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

    memset(s_ram, 0, RAM_SIZE);
    memset(&d, 0, sizeof(d));
    qemu_mutex_init(&d.lock);
    d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    d.regs[NV_PAPU_FETFORCE1] = NV_PAPU_FETFORCE1_SE2FE_IDLE_VOICE;
    d.regs[NV_PAPU_TVL2D] = 0x05;
    d.regs[NV_PAPU_TVL3D] = 0xFFFF;
    d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    d.vp.idle_trap_last = 0xFFFF;
    vword_set(&d, 0x05, NV_PAVS_VOICE_TAR_PITCH_LINK,
                   NV_PAVS_VOICE_TAR_PITCH_LINK_NEXT_VOICE_HANDLE, 0xEFFD);

    qemu_mutex_lock(&d.lock);
    mcpx_apu_vp_frame(&d, mixbins);
    qemu_mutex_unlock(&d.lock);
    CHECK(d.regs[NV_PAPU_FEDECPARAM] == 0x05,
          "trapped on 0x%X, expected 0x05", d.regs[NV_PAPU_FEDECPARAM]);
    CHECK(d.regs[NV_PAPU_TVL2D] == 0x05, "the list top was changed");
    qemu_mutex_destroy(&d.lock);
}

int main(void)
{
    s_ram = (uint8_t *)calloc(1, RAM_SIZE);
    if (!s_ram) return 2;

    adpcm_wide_block_decodes();
    adpcm_whole_field_fits();
    lock_frame_waits_for_unlock();
    lock_wait_is_bounded_then_exempt();
    lock_wait_gives_up_on_pause();
    ebo_loop_plays_last_sample();
    ebo_one_shot_plays_last_sample();
    one_shot_tail_is_mixed();
    hw_lagrange_weights();
    hw_resampler_half_rate();
    hw_attenuation_curve();
    hw_envelope_phases();
    hw_hrir_taps();
    hw_front_end_methods();
    hw_gain_ramp();
    hw_3d_voice_routes();
    hw_3d_voice_hrtf();
    hw_multipass_read();
    fe_methods_wait_while_trapped();
    fedec_only_by_trap();
    self_linked_idle_voice_is_cut_out();
    out_of_range_link_ends_list();

    free(s_ram);
    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("PASS: ADPCM blocks up to the hardware limit decode, wider ones are "
         "refused; the frame waits (bounded) for a locked voice; EBO's sample "
         "plays; a one-shot's last frame is mixed; the hardware's resampler, "
         "attenuation curve, envelopes, HRIR taps, gain ramps, 3D routes, the HRTF on a 3D voice and "
         "multipass read; LFO methods stored; methods wait while the front end is trapped and "
         "PIO_FREE counts them; only a trap writes FEDECMETH/PARAM; a "
         "self-linked idle voice is cut out; a link past the table ends the "
         "list.");
    return 0;
}

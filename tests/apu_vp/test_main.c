/* The voice processor against a small fake guest RAM.
 *
 * apu_vp.c is compiled into this file so its static helpers can be called
 * directly. Each check below fails on the code it was written for:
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
 *   - resample_whole_*: RECOMP_DEBUG=apu_resample_whole changes nothing the
 *     voice outputs but its very last sample, which it then plays.
 *
 * Run with: ctest --test-dir <build> */
#include "../../src/apu/apu_vp.c"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/* Symbols the VP takes from the rest of the APU. */
MCPXAPUState *g_state;
struct McpxApuDebug g_dbg, g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4];
uint8_t *g_apu_ram_ptr;
/* And from the profiler (src/kernel/kernel_prof.c): off. */
int xbox_prof_state_ = 0;
long long xbox_ProfNowUs(void) { return 0; }
void xbox_ProfWait(int what, long long us) { (void)what; (void)us; }
int xbox_ProfInit(void) { return 0; }
/* And the rest of the APU apu_vp.c calls into: no buses, no level meters,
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
        int n = voice_get_samples(&d, 0, samples, NUM_SAMPLES_PER_FRAME);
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
    return voice_get_mask(d, TV, NV_PAVS_VOICE_PAR_STATE,
                          NV_PAVS_VOICE_PAR_STATE_ACTIVE_VOICE) != 0;
}

static uint32_t voice_cbo(MCPXAPUState *d)
{
    return voice_get_mask(d, TV, NV_PAVS_VOICE_PAR_OFFSET,
                          NV_PAVS_VOICE_PAR_OFFSET_CBO);
}

/* Bin 0 gets the voice from all 8 of its sends, each at gain 1. */
static float bin0_expect(unsigned i) { return 8.0f * int16_to_float(pcm_value(i)); }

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
    fe_method(d, NV1BA0_PIO_VOICE_LOCK, 1);

    s_helper_done = 0;
    qemu_mutex_lock(&d->lock);           /* the frame thread holds it */
    qemu_thread_create(&t, "title", title_update_then_unlock, d, QEMU_THREAD_JOINABLE);
    run_frame(d, mix);
    qemu_mutex_unlock(&d->lock);
    qemu_thread_join(&t);

    CHECK(s_helper_done, "title thread did not finish");
    CHECK(s_lock_waits == waits0 + 1, "frame waited %u times, expected 1",
          s_lock_waits - waits0);
    CHECK(!is_voice_locked(d, TV), "voice still locked");
    /* Mixed after the update: the rewritten (negated) samples. */
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        if (fabsf(mix[0][i] + bin0_expect((unsigned)i)) > 1e-5f) {
            CHECK(0, "sample %d is %f, expected the updated %f (mixed mid-update?)",
                  i, mix[0][i], -bin0_expect((unsigned)i));
            break;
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
    fe_method(d, NV1BA0_PIO_VOICE_LOCK, 1);     /* and never unlocked */

    qemu_mutex_lock(&d->lock);
    t0 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    run_frame(d, mix);
    t1 = qemu_clock_get_us(QEMU_CLOCK_REALTIME);
    CHECK(s_lock_wait_timeouts == to0 + 1, "bound reached %u times, expected 1",
          s_lock_wait_timeouts - to0);
    /* A 2 ms bound; generous for a loaded host. */
    CHECK(t1 - t0 < 100000, "first frame took %lld us", (long long)(t1 - t0));
    CHECK(fabsf(mix[0][0] - bin0_expect(0)) < 1e-5f,
          "voice not mixed as it stands after the bound (%f)", mix[0][0]);

    /* Left locked: the next frame does not wait for it again. */
    waits0 = s_lock_waits;
    run_frame(d, mix);
    CHECK(s_lock_waits == waits0, "waited again for a voice left locked");
    CHECK(fabsf(mix[0][0] - bin0_expect(32)) < 1e-5f,
          "exempt voice not mixed on (%f)", mix[0][0]);

    /* Unlocked and locked again: waited for afresh. */
    fe_method(d, NV1BA0_PIO_VOICE_LOCK, 0);
    CHECK(!(d->vp.lock_wait_exempt[TV / 64] & (1ULL << (TV % 64))),
          "unlock left the voice exempt");
    fe_method(d, NV1BA0_PIO_VOICE_LOCK, 1);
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
    fe_method(d, NV1BA0_PIO_VOICE_LOCK, 1);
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
        int n = voice_get_samples(&d, TV, smp, 7);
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
    int n = voice_get_samples(&d, TV, smp, 7);
    CHECK(n == 7, "first fetch %d samples", n);
    CHECK(voice_active(&d), "one-shot ended before its last sample");
    n = voice_get_samples(&d, TV, smp, 7);
    CHECK(n == 1, "second fetch %d samples, expected 1", n);
    CHECK(n < 1 || smp[0][0] == int16_to_float(pcm_value(7)),
          "last sample %f, expected sample 7", smp[0][0]);
    CHECK(!voice_active(&d), "one-shot still on after its last sample");
    CHECK(voice_cbo(&d) == 7, "ended voice has CBO %u, expected 7", voice_cbo(&d));
}

/* ---- the frame a one-shot ends in --------------------------------------- */

/* A 40-sample one-shot at rate 1: frame 2 holds its last samples, then
 * silence, and the voice is off. The default interpolator plays 32..38 (it
 * holds sample 39 back, see resample_whole_*); with the switch, 32..39. */
static void one_shot_tail_is_mixed(void)
{
    static MCPXAPUState d;
    static float mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];
    int whole = apu_resample_whole();
    unsigned tail = whole ? 8 : 7;

    setup_pcm_voice(&d, 40, false);
    run_frame(&d, mix);
    for (int i = 0; i < NUM_SAMPLES_PER_FRAME; i++)
        if (fabsf(mix[0][i] - bin0_expect((unsigned)i)) > 1e-5f) {
            CHECK(0, "whole=%d: frame 1 sample %d is %f, expected %f", whole,
                  i, mix[0][i], bin0_expect((unsigned)i));
            break;
        }
    run_frame(&d, mix);
    CHECK(!voice_active(&d), "one-shot still on after its end");
    for (unsigned i = 0; i < NUM_SAMPLES_PER_FRAME; i++) {
        float want = i < tail ? bin0_expect(32 + i) : 0.0f;
        if (fabsf(mix[0][i] - want) > 1e-5f) {
            CHECK(0, "whole=%d: frame 2 sample %u is %f, expected %f",
                  whole, i, mix[0][i], want);
            break;
        }
    }
}

/* ---- RECOMP_DEBUG=apu_resample_whole ------------------------------------ */

/* A looping voice's first `calls` x 32 outputs at `rate` through one
 * interpolator, packed into out; returns how many. A fetch stops at the
 * loop's wrap, so a call may make fewer than 32: called until it has them. */
static int resample_run(int whole, float rate, int calls, float *out)
{
    static MCPXAPUState d;
    float smp[NUM_SAMPLES_PER_FRAME][2];
    int total = 0;

    s_rs_whole = whole;
    setup_pcm_voice(&d, 64, true);
    for (int call = 0; call < calls; call++) {
        for (int have = 0, tries = 0; have < NUM_SAMPLES_PER_FRAME && tries < 8; tries++) {
            int n = voice_resample(&d, TV, smp, NUM_SAMPLES_PER_FRAME - have, rate);
            if (n <= 0) break;
            for (int i = 0; i < n; i++)
                out[total++] = smp[i][0];
            have += n;
        }
    }
    s_rs_whole = 0;
    return total;
}

/* The same looping voice through both interpolators, at rate 1 and at
 * fractional rates: the outputs agree, to float rounding (the two write the
 * interpolation differently and their positions step from 0 and from 1). */
static void resample_whole_same_outputs(void)
{
    static float a[20 * NUM_SAMPLES_PER_FRAME], b[20 * NUM_SAMPLES_PER_FRAME];
    const float rates[] = { 1.0f, 1.088435f, 0.75f, 2.5f };

    for (unsigned r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
        int na = resample_run(0, rates[r], 20, a);
        int nb = resample_run(1, rates[r], 20, b);
        CHECK(na == nb && na == 20 * NUM_SAMPLES_PER_FRAME,
              "rate %f: %d vs %d outputs", rates[r], na, nb);
        for (int i = 0; i < na && i < nb; i++)
            if (fabsf(a[i] - b[i]) > 1e-5f) {
                CHECK(0, "rate %f output %d: %f vs %f", rates[r], i, a[i], b[i]);
                break;
            }
    }
}

/* Holding nothing back, the interpolator ends a one-shot on its last
 * sample. */
static void resample_whole_plays_last_sample(void)
{
    s_rs_whole = 1;
    one_shot_tail_is_mixed();
    s_rs_whole = 0;
}

int main(void)
{
    s_ram = (uint8_t *)calloc(1, RAM_SIZE);
    if (!s_ram) return 2;

    adpcm_wide_block_decodes();
    adpcm_whole_field_fits();
    CHECK(!apu_resample_whole(), "apu_resample_whole is on by default");
    lock_frame_waits_for_unlock();
    lock_wait_is_bounded_then_exempt();
    lock_wait_gives_up_on_pause();
    ebo_loop_plays_last_sample();
    ebo_one_shot_plays_last_sample();
    one_shot_tail_is_mixed();
    resample_whole_same_outputs();
    resample_whole_plays_last_sample();

    free(s_ram);
    if (s_failures) {
        fprintf(stderr, "%d check(s) failed\n", s_failures);
        return 1;
    }
    puts("PASS: ADPCM blocks up to the hardware limit decode, wider ones are "
         "refused; the frame waits (bounded) for a locked voice; EBO's sample "
         "plays; a one-shot's last frame is mixed; apu_resample_whole only "
         "adds the last sample.");
    return 0;
}

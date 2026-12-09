/* apu_vp_compare: one set of voice lists through a voice processor.
 *
 * Built twice by CMakeLists.txt: against AntBox's src/apu/apu_voice.c, and,
 * given -DAPU_VP_OLD_SRC=<dir> (a tree from before the rewrite, e.g.
 * `git archive acf085a8 src | tar -x -C <dir>`), against that tree's
 * apu_vp.c, xemu-derived (LGPL; read and run only, never shipped from
 * here). Both run the same scenarios on the same fake guest RAM, through
 * the same front-end methods, and write every frame's 32 mix bins, so
 * compare.py can set them side by side sample by sample.
 *
 *   harness <out.bin>        every scenario: per scenario a header (name,
 *                            frames) and frames x 32 bins x 32 floats
 *   harness --time <reps> [kind]  ns per voice-frame of a 24-voice load:
 *                            mixed, or all of one kind (0 pcm16 at pitch 0,
 *                            1 ADPCM pitched, 2 pcm16 44.1 kHz + DLS2, 3 pcm16
 *                            stereo, 4 ADPCM stereo pitched, 5 3D voice)
 *
 * AntBox's own file (MIT). */
#include VP_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* What the VP takes from the rest of the APU, stood in (as tests/apu_vp). */
MCPXAPUState *g_state;
struct McpxApuDebug g_dbg, g_dbg_cache;
int g_dbg_voice_monitor = -1;
uint64_t g_dbg_muted_voices[4];
uint8_t *g_apu_ram_ptr;
int xbox_prof_state_ = 0;
long long xbox_ProfNowUs(void) { return 0; }
void xbox_ProfWait(int what, long long us) { (void)what; (void)us; }
int xbox_ProfInit(void) { return 0; }
void apu_bus_audition_mix(struct apu_bus_rt *rt, float (*m)[APU_BUS_FRAME]) { (void)rt; (void)m; }
int  apu_bus_audition_playing(void) { return 0; }
int  apu_bus_enabled(void) { return 0; }
int  apu_bus_count(void) { return 0; }
struct apu_bus_rt *apu_bus_frame_begin(int c, const int8_t s[APU_BUS_BINS]) { (void)c; (void)s; return NULL; }
void apu_bus_frame_end(struct apu_bus_rt *rt, float (*m)[APU_BUS_FRAME]) { (void)rt; (void)m; }
void apu_bus_get_meters(apu_bus_meters *m) { memset(m, 0, sizeof *m); }
void apu_bus_key(int b, char *o, size_t n) { (void)b; if (n) o[0] = 0; }
void apu_bus_mix_voice(struct apu_bus_rt *rt, int bus, float (*m)[APU_BUS_FRAME],
                       const float (*s)[2], unsigned c, const int bin[8], const float g[8])
{ (void)rt; (void)bus; (void)m; (void)s; (void)c; (void)bin; (void)g; }
int  apu_bus_voice_bus(unsigned v, unsigned s, uint32_t pa,
                       int (*fill)(void *ctx, apu_bus_voice *v), void *ctx)
{ (void)v; (void)s; (void)pa; (void)fill; (void)ctx; return -1; }
int  apu_gp_wired(void) { return 0; }
int  apu_level_active(void) { return 0; }
void apu_level_voice(unsigned v, unsigned s, int (*fill)(void *ctx, apu_bus_voice *v), void *ctx,
                     float (*smp)[2], unsigned c)
{ (void)v; (void)s; (void)fill; (void)ctx; (void)smp; (void)c; }
int  apu_ocap_on(void) { return 0; }
void apu_ocap_voice(const void *a, uint32_t an, const void *b, uint32_t bn)
{ (void)a; (void)an; (void)b; (void)bn; }
float mcpx_apu_bin_feed_gain(int bin) { (void)bin; return 1.0f; }
int  mcpx_apu_gp_export_buffer(MCPXAPUState *d, uint32_t pa) { (void)d; (void)pa; return 0; }
void mcpx_apu_mix_trace_gp(MCPXAPUState *d, FILE *f, unsigned t, uint32_t o, uint32_t e)
{ (void)d; (void)f; (void)t; (void)o; (void)e; }
void mcpx_apu_speaker_map_get(int8_t map[32]) { for (int i = 0; i < 32; i++) map[i] = (int8_t)i; }
const char *mcpx_apu_phys_class(uint64_t addr) { (void)addr; return "fake"; }
int apu_env_on(const char *name) { (void)name; return 0; }
ApuIrqStats apu_irq_stats;

#define RAM_SIZE   0x400000u
#define VOICE_BASE 0x10000u
#define SGE_BASE   0x20000u
#define SSL_BASE   0x28000u
#define FEN_BASE   0x30000u
#define DATA_BASE  0x100000u          /* 2 MB of sample data, SGE-mapped */
#define DATA_PAGES 512u

static uint8_t *s_ram;
uint8_t *mcpx_apu_phys(uint64_t addr)
{
    if (addr >= RAM_SIZE) {
        fprintf(stderr, "guest access at 0x%llX outside the fake RAM\n", (unsigned long long)addr);
        exit(2);
    }
    return s_ram + addr;
}

static MCPXAPUState s_d;
static float s_mix[NUM_MIXBINS][NUM_SAMPLES_PER_FRAME];

static void m(uint32_t method, uint32_t arg) { mcpx_apu_vp_write(&s_d, method, arg, 4); }

static uint32_t s_rng = 12345;
static uint32_t rnd(void) { s_rng = s_rng * 1664525u + 1013904223u; return s_rng >> 8; }

/* Sample data: a mix of two sines and a little noise, in every format the
 * scenarios use, each in its own 64 KB slot of the data area. */
enum { SLOT_S16, SLOT_U8, SLOT_S24, SLOT_S32, SLOT_ADPCM, SLOT_S16ST, SLOT_ADPCMST, SLOT_S16_SHORT };
static uint32_t slot_off(int slot) { return (uint32_t)slot * 0x10000u; }
static float signal(unsigned i, int ch)
{
    return 0.45f * sinf(i * (ch ? 0.031f : 0.047f)) + 0.3f * sinf(i * 0.61f + ch)
         + 0.05f * ((float)(rnd() & 0xFFFF) / 32768.0f - 1.0f);
}

static void ram_reset(void)
{
    memset(s_ram, 0, RAM_SIZE);
    for (uint32_t p = 0; p < DATA_PAGES; p++) {
        uint32_t e[2] = { DATA_BASE + p * 0x1000u, 0 };
        memcpy(s_ram + SGE_BASE + p * 8, e, 8);
    }
    s_rng = 12345;
    for (unsigned i = 0; i < 0x8000; i++) {
        int16_t x = (int16_t)(signal(i, 0) * 32767.0f);
        memcpy(s_ram + DATA_BASE + slot_off(SLOT_S16) + 2 * i, &x, 2);
        s_ram[DATA_BASE + slot_off(SLOT_U8) + i] = (uint8_t)(128 + (int)(signal(i, 0) * 127.0f));
    }
    for (unsigned i = 0; i < 0x4000; i++) {
        int32_t a = (int32_t)(signal(i, 0) * 8388607.0f) & 0xFFFFFF;
        int32_t b = (int32_t)(signal(i, 0) * 2147483000.0f);
        memcpy(s_ram + DATA_BASE + slot_off(SLOT_S24) + 4 * i, &a, 4);
        memcpy(s_ram + DATA_BASE + slot_off(SLOT_S32) + 4 * i, &b, 4);
        for (int c = 0; c < 2; c++) {
            int16_t x = (int16_t)(signal(i, c) * 32767.0f);
            memcpy(s_ram + DATA_BASE + slot_off(SLOT_S16ST) + 4 * i + 2 * c, &x, 2);
        }
    }
    /* ADPCM: blocks with a valid header and varied nibbles. */
    for (unsigned blk = 0; blk < 0x10000 / 36; blk++) {
        uint8_t *b = s_ram + DATA_BASE + slot_off(SLOT_ADPCM) + blk * 36;
        b[2] = (uint8_t)(20 + blk % 30);
        for (int k = 4; k < 36; k++) b[k] = (uint8_t)rnd();
        b = s_ram + DATA_BASE + slot_off(SLOT_ADPCMST) + blk * 36;
        b[2] = (uint8_t)(20 + blk % 30);
        for (int k = 4; k < 36; k++) b[k] = (uint8_t)rnd();
    }
}

static void apu_reset(void)
{
    memset(&s_d, 0, sizeof(s_d));
    qemu_mutex_init(&s_d.lock);
    qemu_cond_init(&s_d.cond);
    s_d.regs[NV_PAPU_VPVADDR] = VOICE_BASE;
    s_d.regs[NV_PAPU_VPSGEADDR] = SGE_BASE;
    s_d.regs[NV_PAPU_VPSSLADDR] = SSL_BASE;
    s_d.regs[NV_PAPU_FENADDR] = FEN_BASE;
    s_d.regs[NV_PAPU_TVL2D] = s_d.regs[NV_PAPU_TVL3D] = s_d.regs[NV_PAPU_TVLMP] = 0xFFFF;
    mcpx_apu_vp_reset(&s_d);
    mcpx_apu_vp_init(&s_d);
}

/* A voice, set up through the front end as a title would. */
typedef struct Voice {
    uint16_t v;
    int list;                           /* 1 2D, 2 3D, 3 MP */
    uint32_t fmt, vbin, vola, volb, volc;
    uint32_t env0, enva, env1, envf, misc, lfo_env, lfo_mod, lfo_delay;
    uint32_t fca, fcb, hrtf;
    int pitch;
    uint32_t base, lbo, ebo;
    unsigned ea_phase, ef_phase;
} Voice;

#define FMT(cont, size, spb) (((uint32_t)(cont) << 30) | ((uint32_t)(size) << 28) | ((uint32_t)(spb) << 16))
#define B16 NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B16
#define B8  NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B8
#define B32 NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_B32
#define BAD NV_PAVS_VOICE_CFG_FMT_CONTAINER_SIZE_ADPCM
#define S8  NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_U8
#define S16 NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S16
#define S24 NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S24
#define S32 NV_PAVS_VOICE_CFG_FMT_SAMPLE_SIZE_S32
/* Routes 0..7 to bins 0..7. */
#define VBIN_SPREAD (0u | (1u << 5) | (2u << 10) | (3u << 16) | (4u << 21) | (5u << 26))
#define FMT_BINS67  (6u | (7u << 5))

static Voice voice_default(uint16_t v, int slot, uint32_t fmt, uint32_t ebo)
{
    Voice x;
    memset(&x, 0, sizeof x);
    x.v = v;
    x.list = v < 64 ? 2 : 1;
    x.fmt = fmt | FMT_BINS67 | NV_PAVS_VOICE_CFG_FMT_LOOP;
    x.vbin = VBIN_SPREAD;
    x.base = slot_off(slot);
    x.ebo = ebo;
    x.hrtf = 0xFFFF;
    return x;
}

static void voice_on(const Voice *x)
{
    m(NV1BA0_PIO_SET_CURRENT_VOICE, x->v);
    m(NV1BA0_PIO_SET_VOICE_CFG_FMT, x->fmt);
    m(NV1BA0_PIO_SET_VOICE_CFG_VBIN, x->vbin);
    m(NV1BA0_PIO_SET_VOICE_TAR_VOLA, x->vola);
    m(NV1BA0_PIO_SET_VOICE_TAR_VOLB, x->volb);
    m(NV1BA0_PIO_SET_VOICE_TAR_VOLC, x->volc);
    m(NV1BA0_PIO_SET_VOICE_CFG_ENV0, x->env0);
    m(NV1BA0_PIO_SET_VOICE_CFG_ENVA, x->enva);
    m(NV1BA0_PIO_SET_VOICE_CFG_ENV1, x->env1);
    m(NV1BA0_PIO_SET_VOICE_CFG_ENVF, x->envf);
    m(NV1BA0_PIO_SET_VOICE_CFG_MISC, x->misc);
    m(NV1BA0_PIO_SET_VOICE_LFO_ENV, x->lfo_env);
    m(0x350, x->lfo_delay);
    m(0x370, x->lfo_mod);
    m(NV1BA0_PIO_SET_VOICE_TAR_FCA, x->fca);
    m(NV1BA0_PIO_SET_VOICE_TAR_FCB, x->fcb);
    m(NV1BA0_PIO_SET_VOICE_TAR_HRTF, x->hrtf);
    m(NV1BA0_PIO_SET_VOICE_TAR_PITCH, ((uint32_t)x->pitch & 0xFFFF) << 16);
    m(NV1BA0_PIO_SET_VOICE_CFG_BUF_BASE, x->base);
    m(NV1BA0_PIO_SET_VOICE_CFG_BUF_LBO, x->lbo);
    m(NV1BA0_PIO_SET_VOICE_CFG_BUF_EBO, x->ebo);
    m(NV1BA0_PIO_SET_ANTECEDENT_VOICE, (uint32_t)x->list << 16);
    m(NV1BA0_PIO_VOICE_ON, x->v | (x->ea_phase << 28) | (x->ef_phase << 24));
}

static FILE *s_out;
static void run(const char *name, int frames, void (*at_frame)(int f))
{
    char hdr[32] = { 0 };
    snprintf(hdr, sizeof hdr, "%s", name);
    if (s_out) {
        fwrite(hdr, 1, sizeof hdr, s_out);
        fwrite(&frames, 4, 1, s_out);
    }
    for (int f = 0; f < frames; f++) {
        if (at_frame) at_frame(f);
        memset(s_mix, 0, sizeof s_mix);
        qemu_mutex_lock(&s_d.lock);
        mcpx_apu_vp_frame(&s_d, s_mix);
        qemu_mutex_unlock(&s_d.lock);
        if (s_out)
            fwrite(s_mix, sizeof s_mix, 1, s_out);
    }
}

static void begin(void) { ram_reset(); apu_reset(); }

/* Envelope: VOICE_RELEASE at frame 300. */
static uint16_t s_release_voice;
static void release_at_300(int f) { if (f == 300) m(NV1BA0_PIO_VOICE_RELEASE, s_release_voice); }

/* A small HRTF entry: a few taps each ear, ITD 3.5 samples. */
static void hrtf_entry(void)
{
    m(NV1BA0_PIO_SET_CURRENT_HRTF_ENTRY, 0);
    for (int s = 0; s < 15; s++) {
        uint32_t l0 = s == 0 ? 0x60 : s < 4 ? 0x30 + s : 0;
        uint32_t r0 = s == 1 ? 0x58 : s < 5 ? 0xA0 + s : 0;
        m(NV1BA0_PIO_SET_HRIR + 4 * s, l0 | (r0 << 8) | (l0 << 16) | (0x10u << 24));
    }
    m(NV1BA0_PIO_SET_HRIR_X, 0x00 | (0x00 << 8) | ((uint32_t)(int16_t)(3.5 * 512) << 16));
}

/* Stream: two lists, each two 2000-sample segments of s16. */
static void stream_setup(uint16_t v)
{
    m(NV1BA0_PIO_SET_CURRENT_SSL, 0);
    for (int s = 0; s < 4; s++) {
        uint32_t addr = DATA_BASE + slot_off(SLOT_S16) + (uint32_t)s * 4000u;
        m(NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET + 8 * s, addr);
        m(NV1BA0_PIO_SET_SSL_SEGMENT_OFFSET + 8 * s + 4, 2000u | ((uint32_t)B16 << 16));
    }
    m(NV1BA0_PIO_SET_CURRENT_VOICE, v);
    m(NV1BA0_PIO_SET_VOICE_SSL_A, (0u << 8) | 2u);
    m(NV1BA0_PIO_SET_VOICE_SSL_B, (2u << 8) | 2u);
}

static void scenarios(void)
{
    Voice x;
    const int F = 400;

    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF); voice_on(&x);
    run("pcm16_mono_p0", F, NULL);
    begin(); x = voice_default(100, SLOT_U8, FMT(B8, S8, 0), 0x7FFF); voice_on(&x);
    run("pcm8_mono_p0", F, NULL);
    begin(); x = voice_default(100, SLOT_S24, FMT(B32, S24, 0), 0x3FFF); voice_on(&x);
    run("s24_mono_p0", F, NULL);
    begin(); x = voice_default(100, SLOT_S32, FMT(B32, S32, 0), 0x3FFF); voice_on(&x);
    run("s32_mono_p0", F, NULL);
    begin(); x = voice_default(100, SLOT_S16ST, FMT(B16, S16, 1) | NV_PAVS_VOICE_CFG_FMT_STEREO, 0x3FFF);
    voice_on(&x); run("pcm16_stereo_p0", F, NULL);
    begin(); x = voice_default(100, SLOT_ADPCM, FMT(BAD, S16, 0), 64 * 1800 - 1); voice_on(&x);
    run("adpcm_mono_p0", F, NULL);
    begin(); x = voice_default(100, SLOT_ADPCMST, FMT(BAD, S16, 1) | NV_PAVS_VOICE_CFG_FMT_STEREO, 64 * 900 - 1);
    voice_on(&x); run("adpcm_stereo_p0", F, NULL);

    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF); x.pitch = -501; voice_on(&x);
    run("pcm16_44k1", F, NULL);
    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF); x.pitch = 2300; voice_on(&x);
    run("pcm16_pitch_up", F, NULL);
    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF); x.pitch = -4096; voice_on(&x);
    run("pcm16_octave_down", F, NULL);
    begin(); x = voice_default(100, SLOT_ADPCM, FMT(BAD, S16, 0), 64 * 1800 - 1); x.pitch = -1200; voice_on(&x);
    run("adpcm_pitched", F, NULL);

    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.vola = (64u << 4) | (500u << 20); x.volb = (1000u << 4) | (2000u << 20); x.volc = (3000u << 4) | (0xFFFu << 20);
    voice_on(&x); run("pcm16_volumes", F, NULL);

    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.env0 = 8u | (4u << 12);                           /* attack 8, delay 4 */
    x.enva = 20u | (3u << 12) | (150u << 24);           /* decay 20, hold 3, sustain 150 */
    x.lfo_env = 6u;                                     /* EA release 6 */
    x.ea_phase = NV_PAVS_VOICE_PAR_STATE_EFCUR_DELAY;
    s_release_voice = x.v;
    voice_on(&x); run("envelope_adsr", F, release_at_300);

    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.env0 = (uint32_t)(int8_t)40 << 24;                /* pitch scale */
    x.env1 = 30u;                                       /* EF attack 30 */
    x.envf = 10u | (20u << 24);
    x.ef_phase = NV_PAVS_VOICE_PAR_STATE_EFCUR_ATTACK;
    voice_on(&x); run("ef_pitch_scale", F, NULL);

    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.misc = 1u << 16; x.fca = (uint16_t)(int16_t)-9000 | (0x4000u << 16);
    voice_on(&x); run("dls2_mono", F, NULL);
    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.misc = 1u << 16; x.fca = (uint16_t)(int16_t)-3000 | (0x7000u << 16);
    voice_on(&x); run("dls2_mono_open", F, NULL);
    begin(); x = voice_default(100, SLOT_S16ST, FMT(B16, S16, 1) | NV_PAVS_VOICE_CFG_FMT_STEREO, 0x3FFF);
    x.misc = 1u << 16; x.fca = (uint16_t)(int16_t)-9000 | (0x4000u << 16);
    x.fcb = (uint16_t)(int16_t)-12000 | (0x2000u << 16);
    voice_on(&x); run("dls2_stereo", F, NULL);
    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.misc = (2u << 16) | (2u << 18); x.fcb = (uint16_t)(int16_t)-6000 | ((uint32_t)(uint16_t)6000 << 16);
    voice_on(&x); run("paraeq_mono", F, NULL);

    /* The runtime's settings have the HRTF filter off (apu_shim.h g_config):
     * a spatial voice's ears are its dry signal. Both, here. */
    begin(); hrtf_entry(); x = voice_default(10, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.hrtf = 0; voice_on(&x); run("3d_hrtf_setting_off", F, NULL);
    g_config.audio.hrtf = true;
    begin(); hrtf_entry(); x = voice_default(10, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.hrtf = 0; voice_on(&x); run("3d_hrtf_on", F, NULL);
    g_config.audio.hrtf = false;
    begin(); hrtf_entry(); x = voice_default(10, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.hrtf = 0; x.misc = 3u << 16; x.fcb = 0x4000u | (0xC000u << 16); voice_on(&x); run("3d_hrtf_i3dl2", F, NULL);
    begin(); x = voice_default(10, SLOT_S16, FMT(B16, S16, 0), 0x7FFF); voice_on(&x);
    run("3d_no_hrtf", F, NULL);

    /* Multipass: two voices into bin 31 on one route each at -12 dB (the
     * rest silent), the submix voice reading it back. Then the same with
     * bin 31 driven past full scale (8 routes at 0 dB each). */
    for (int hot = 0; hot < 2; hot++) {
        uint32_t quiet = hot ? 0 : 0xFFFu;
        begin();
        for (int k = 0; k < 2; k++) {
            x = voice_default((uint16_t)(100 + k), k ? SLOT_ADPCM : SLOT_S16,
                              k ? FMT(BAD, S16, 0) : FMT(B16, S16, 0), k ? 64 * 1800 - 1 : 0x7FFF);
            x.vbin = 31u | (31u << 5) | (31u << 10) | (31u << 16) | (31u << 21) | (31u << 26);
            x.fmt = (k ? FMT(BAD, S16, 0) : FMT(B16, S16, 0)) | 31u | (31u << 5) | NV_PAVS_VOICE_CFG_FMT_LOOP;
            x.vola = ((hot ? 0u : 12u * 64) << 4) | (quiet << 20);
            x.volb = (quiet << 4) | (quiet << 20);
            x.volc = (quiet << 4) | (quiet << 20) | (hot ? 0 : 0xF000Fu);
            if (!hot) { x.vola |= 0xF000Fu; x.volb |= 0xF000Fu; }
            voice_on(&x);
        }
        x = voice_default(102, SLOT_S16, FMT(B16, S16, 0), 0x7FFF); x.list = 3;
        x.fmt = NV_PAVS_VOICE_CFG_FMT_MULTIPASS | (31u << 16) | NV_PAVS_VOICE_CFG_FMT_CLEAR_MIX | FMT_BINS67;
        voice_on(&x);
        run(hot ? "multipass_overdriven" : "multipass", F, NULL);
    }

    begin(); stream_setup(100);
    x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0);
    x.fmt = FMT(B16, S16, 0) | FMT_BINS67 | NV_PAVS_VOICE_CFG_FMT_DATA_TYPE | NV_PAVS_VOICE_CFG_FMT_PERSIST;
    voice_on(&x); run("stream_persist", 200, NULL);

    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 3000); x.fmt &= ~NV_PAVS_VOICE_CFG_FMT_LOOP;
    voice_on(&x); run("one_shot", 150, NULL);

    begin(); x = voice_default(100, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
    x.lfo_env = (40u << 12) | (25u << 22); x.lfo_mod = 20u | (30u << 8) | (0xF0u << 24);
    voice_on(&x); run("lfo", F, NULL);
}

/* A mixed load: 24 voices of the kinds above, for timing. */
static void load(int only)
{
    begin();
    hrtf_entry();
    for (int k = 0; k < 24; k++) {
        Voice x;
        int kind = only >= 0 ? only : k % 6;
        uint16_t v = (uint16_t)(kind == 5 ? 10 + k : 100 + k);
        if (kind == 0) x = voice_default(v, SLOT_S16, FMT(B16, S16, 0), 0x7FFF);
        else if (kind == 1) { x = voice_default(v, SLOT_ADPCM, FMT(BAD, S16, 0), 64 * 1800 - 1); x.pitch = -800; }
        else if (kind == 2) { x = voice_default(v, SLOT_S16, FMT(B16, S16, 0), 0x7FFF); x.pitch = -501;
                              x.misc = 1u << 16; x.fca = (uint16_t)(int16_t)-9000 | (0x4000u << 16); }
        else if (kind == 3) x = voice_default(v, SLOT_S16ST, FMT(B16, S16, 1) | NV_PAVS_VOICE_CFG_FMT_STEREO, 0x3FFF);
        else if (kind == 4) { x = voice_default(v, SLOT_ADPCMST, FMT(BAD, S16, 1) | NV_PAVS_VOICE_CFG_FMT_STEREO, 64 * 900 - 1);
                              x.pitch = 300; }
        else { x = voice_default(v, SLOT_S16, FMT(B16, S16, 0), 0x7FFF); x.hrtf = 0; x.pitch = -200; }
        voice_on(&x);
    }
}

static double now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

int main(int argc, char **argv)
{
    s_ram = calloc(1, RAM_SIZE);
    if (!s_ram) return 2;
    if (argc >= 3 && !strcmp(argv[1], "--time")) {
        int reps = atoi(argv[2]), only = argc >= 4 ? atoi(argv[3]) : -1;
        double best = 1e30;
        for (int r = 0; r < reps; r++) {
            double t0, t1;
            load(only);
            run("warm", 50, NULL);
            t0 = now_ns();
            run("time", 3000, NULL);
            t1 = now_ns();
            if ((t1 - t0) / (3000.0 * 24) < best)
                best = (t1 - t0) / (3000.0 * 24);
        }
        printf("%.1f ns per voice-frame (best of %d, 24 voices x 3000 frames, kind %d)\n", best, reps, only);
        return 0;
    }
    if (argc < 2) { fprintf(stderr, "usage: harness out.bin | --time reps\n"); return 2; }
    s_out = fopen(argv[1], "wb");
    if (!s_out) return 2;
    scenarios();
    fclose(s_out);
    return 0;
}

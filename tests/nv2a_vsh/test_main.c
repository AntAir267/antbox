/*
 * nv2a_vsh - the CPU vertex program interpreter against hand-encoded programs.
 *
 * The encoder below writes fields at the positions xemu's vsh.c reads them
 * from, independently of the interpreter's decoder, so a field that the
 * decoder reads from the wrong bits fails here rather than as a scrambled
 * frame. The programs are the shapes XDK D3D actually emits: a 4x4 transform
 * by dp4 against four constants, then the viewport epilogue XDK appends to
 * every program (mul/rcc/mad against c[58] and c[59]).
 *
 *   cc -I src/kernel tests/nv2a_vsh/test_main.c src/kernel/nv2a_vsh_cpu.c -lm
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "nv2a_vsh_cpu.h"

static int failures;
#define CHECK_F(name, got, want) \
    do { float g_ = (got), w_ = (want); \
         if (fabsf(g_ - w_) <= 1e-4f * (1.0f + fabsf(w_))) {} else { \
            printf("FAIL: %s (got %g, want %g)\n", name, g_, w_); failures++; } \
    } while (0)

static void put(uint32_t *w, int word, int shift, int bits, uint32_t v)
{
    w[word] &= ~(((1u << bits) - 1u) << shift);
    w[word] |= (v & ((1u << bits) - 1u)) << shift;
}

enum { R = 1, V = 2, C = 3 };
#define SWZ_XYZW 0x1B   /* x=0 y=1 z=2 w=3, two bits each from the top */
#define SWZ_X    0x00
#define SWZ_W    0xFF

static void src(uint32_t *w, int which, int mux, int reg, int swz, int neg)
{
    int sx = (swz >> 6) & 3, sy = (swz >> 4) & 3, sz = (swz >> 2) & 3, sw = swz & 3;
    switch (which) {
    case 0:
        put(w, 1, 8, 1, neg); put(w, 1, 6, 2, sx); put(w, 1, 4, 2, sy);
        put(w, 1, 2, 2, sz); put(w, 1, 0, 2, sw);
        put(w, 2, 26, 2, mux);
        if (mux == R) put(w, 2, 28, 4, reg);
        break;
    case 1:
        put(w, 2, 25, 1, neg); put(w, 2, 23, 2, sx); put(w, 2, 21, 2, sy);
        put(w, 2, 19, 2, sz); put(w, 2, 17, 2, sw);
        put(w, 2, 11, 2, mux);
        if (mux == R) put(w, 2, 13, 4, reg);
        break;
    default:
        put(w, 2, 10, 1, neg); put(w, 2, 8, 2, sx); put(w, 2, 6, 2, sy);
        put(w, 2, 4, 2, sz); put(w, 2, 2, 2, sw);
        put(w, 3, 28, 2, mux);
        if (mux == R) { put(w, 2, 0, 2, reg >> 2); put(w, 3, 30, 2, reg & 3); }
        break;
    }
    if (mux == V) put(w, 1, 9, 4, reg);
    if (mux == C) put(w, 1, 13, 8, reg);
}

/* mac op, temp dest (mask 0 = none), output dest (orb=1 -> o reg) */
static void mac(uint32_t *w, int op, int r, int rmask, int oaddr, int omask)
{
    put(w, 1, 21, 4, op);
    put(w, 3, 20, 4, r); put(w, 3, 24, 4, rmask);
    if (omask) {
        put(w, 3, 12, 4, omask); put(w, 3, 11, 1, 1);
        put(w, 3, 3, 8, oaddr); put(w, 3, 2, 1, 0);
    }
}

static void ilu(uint32_t *w, int op, int r, int rmask)
{
    put(w, 1, 25, 3, op);
    put(w, 3, 20, 4, r); put(w, 3, 16, 4, rmask);
}

static uint32_t prog[NV2A_VSH_SLOTS][4];
static float cst[NV2A_VSH_CONSTANTS][4];
static float in[NV2A_VSH_INPUTS][4];

/* ---- fixed-function skinning and lighting (nv2a_vsh_ff_program_cfg) ----
 * Every expected value below is worked by hand from xemu's
 * pgraph/glsl/vsh-ff.c formulas, not taken from the program's output. */

#define LROW 0x60

static void ff_mat_rows(int row, float a, float b, float c, float d)
{
    cst[row][0] = a; cst[row][1] = b; cst[row][2] = c; cst[row][3] = d;
}

/* identity composite, modelview 0 and inverse modelview 0 */
static void ff_identity(void)
{
    int r;
    memset(cst, 0, sizeof cst);
    memset(in, 0, sizeof in);
    for (r = 0; r < 4; r++) { cst[r][r] = 1; cst[8 + r][r] = 1; cst[12 + r][r] = 1; }
}

static uint32_t ff_run(const Nv2aFfpConfig *cfg, Nv2aVshOut *o, const char *what)
{
    static uint32_t ff[NV2A_VSH_SLOTS][4];
    uint32_t len = nv2a_vsh_ff_program_cfg(ff, NV2A_VSH_SLOTS, cfg);
    if (!len) {
        printf("FAIL: %s: no program\n", what);
        failures++;
        memset(o, 0, sizeof *o);
        return 0;
    }
    nv2a_vsh_run((const uint32_t (*)[4])ff, 0, cst, 0, (const float (*)[4])in, o);
    if (!o->ok) { printf("FAIL: %s: did not finish\n", what); failures++; }
    return len;
}

static void ff_skin_tests(void)
{
    Nv2aFfpConfig cfg;
    Nv2aVshOut o;
    static const uint32_t gen_n[4][4] = { { 0x8511, 0x8511, 0x8511, 0 } };

    /* MODELVIEW0 a translation by (10, 0, 0), MODELVIEW1 a scale by 2,
     * MODELVIEW2 x and y swapped; v0 (1, 2, 3, 1) through them is
     * (11, 2, 3, 1), (2, 4, 6, 1), (2, 1, 3, 1). The composite scales x
     * and y by 2 (projection only, as D3D loads it while skinning). */
    ff_identity();
    ff_mat_rows(0, 2, 0, 0, 0); ff_mat_rows(1, 0, 2, 0, 0);
    ff_mat_rows(8, 1, 0, 0, 10);
    ff_mat_rows(16, 2, 0, 0, 0); ff_mat_rows(17, 0, 2, 0, 0);
    ff_mat_rows(18, 0, 0, 2, 0); ff_mat_rows(19, 0, 0, 0, 1);
    ff_mat_rows(24, 0, 1, 0, 0); ff_mat_rows(25, 1, 0, 0, 0);
    ff_mat_rows(26, 0, 0, 1, 0); ff_mat_rows(27, 0, 0, 0, 1);
    /* INVERSE_MODELVIEW1 a scale by 0.5 (IMMAT1 = c[0x14..]) */
    ff_mat_rows(0x14, 0.5f, 0, 0, 0); ff_mat_rows(0x15, 0, 0.5f, 0, 0);
    ff_mat_rows(0x16, 0, 0, 0.5f, 0); ff_mat_rows(0x17, 0, 0, 0, 1);
    in[0][0] = 1; in[0][1] = 2; in[0][2] = 3; in[0][3] = 1;
    in[2][2] = 1;                                  /* normal (0, 0, 1) */

    /* SKIN_MODE_2: weights 0.25, 0.75 from v1: 0.25 (11, 2, 3, 1) + 0.75
     * (2, 4, 6, 1) = (4.25, 3.5, 5.25, 1); through the composite (8.5, 7,
     * 5.25). The normal 0.25 (0, 0, 1) + 0.75 (0, 0, 0.5) = (0, 0, 0.625),
     * unnormalised; the eye-linear... only the normal map read here. */
    memset(&cfg, 0, sizeof cfg);
    cfg.skin = 2;
    cfg.texgen = gen_n;
    in[1][0] = 0.25f; in[1][1] = 0.75f; in[1][2] = 9; in[1][3] = 9;
    ff_run(&cfg, &o, "skin 2");
    CHECK_F("skin2 x", o.o[NV2A_VSH_O_POS][0], 8.5f);
    CHECK_F("skin2 y", o.o[NV2A_VSH_O_POS][1], 7.0f);
    CHECK_F("skin2 z", o.o[NV2A_VSH_O_POS][2], 5.25f);
    CHECK_F("skin2 w", o.o[NV2A_VSH_O_POS][3], 1.0f);
    CHECK_F("skin2 normal z", o.o[NV2A_VSH_O_T0][2], 0.625f);
    CHECK_F("skin2 normal x", o.o[NV2A_VSH_O_T0][0], 0.0f);
    cfg.normalize = 1;
    ff_run(&cfg, &o, "skin 2 normalised");
    CHECK_F("skin2 normal normalised", o.o[NV2A_VSH_O_T0][2], 1.0f);
    cfg.normalize = 0;

    /* SKIN_MODE_2G: the second weight is 1 - v1.x, whatever v1.y holds */
    cfg.skin = 1;
    in[1][1] = 9;
    ff_run(&cfg, &o, "skin 2G");
    CHECK_F("skin2G x", o.o[NV2A_VSH_O_POS][0], 8.5f);
    CHECK_F("skin2G y", o.o[NV2A_VSH_O_POS][1], 7.0f);
    CHECK_F("skin2G z", o.o[NV2A_VSH_O_POS][2], 5.25f);
    CHECK_F("skin2G normal z", o.o[NV2A_VSH_O_T0][2], 0.625f);

    /* SKIN_MODE_3G: weights 0.5, 0.25 and 1 - 0.75 = 0.25: 0.5 (11, 2, 3)
     * + 0.25 (2, 4, 6) + 0.25 (2, 1, 3) = (6.5, 2.25, 3.75); composite
     * (13, 4.5, 3.75). */
    cfg.skin = 3;
    in[1][0] = 0.5f; in[1][1] = 0.25f; in[1][2] = 9;
    ff_run(&cfg, &o, "skin 3G");
    CHECK_F("skin3G x", o.o[NV2A_VSH_O_POS][0], 13.0f);
    CHECK_F("skin3G y", o.o[NV2A_VSH_O_POS][1], 4.5f);
    CHECK_F("skin3G z", o.o[NV2A_VSH_O_POS][2], 3.75f);

    /* SKIN_MODE_3: the third weight from v1.z: 0.5, 0.25, 1.0 gives
     * (5.5 + 0.5 + 2, 1 + 1 + 1, 1.5 + 1.5 + 3) = (8, 3, 6), w 1.75;
     * composite (16, 6, 6, 1.75) divided: (9.142857, 3.428571, 3.428571). */
    cfg.skin = 4;
    in[1][2] = 1.0f;
    ff_run(&cfg, &o, "skin 3");
    CHECK_F("skin3 x", o.o[NV2A_VSH_O_POS][0], 16.0f / 1.75f);
    CHECK_F("skin3 y", o.o[NV2A_VSH_O_POS][1], 6.0f / 1.75f);
    CHECK_F("skin3 z", o.o[NV2A_VSH_O_POS][2], 6.0f / 1.75f);
    CHECK_F("skin3 w", o.o[NV2A_VSH_O_POS][3], 1.75f);

    /* Skinning off: the composite takes v0 itself (not MODELVIEW0's
     * result): (2, 4, 3) */
    cfg.skin = 0;
    ff_run(&cfg, &o, "skin off");
    CHECK_F("skin off x", o.o[NV2A_VSH_O_POS][0], 2.0f);
    CHECK_F("skin off y", o.o[NV2A_VSH_O_POS][1], 4.0f);
}

/* The shared rows and one light's, as nv2a_vsh_ff_light_rows lays them. */
static void ff_lights_load(const Nv2aFfpLights *l)
{
    nv2a_vsh_ff_light_rows(l, &cst[LROW]);
}

static void ff_light_tests(void)
{
    Nv2aFfpConfig cfg;
    Nv2aFfpLights l;
    Nv2aVshOut o;
    uint32_t len;
    int k;

    memset(&cfg, 0, sizeof cfg);
    cfg.lighting = 1;
    cfg.lrow = LROW;
    cfg.specular_enable = 1;

    /* One infinite light. The vertex at the origin, normal (0, 0, 1),
     * every matrix the identity. Direction (0, 0, 2), normalised (0, 0,
     * 1): n.VP = 1. Half vector (0, 0.6, 0.8): n.H = 0.8. Specular
     * factors L 0.1, M 0.5, N 1: pf = (0.8 + 0.1) / (0.5 * 0.8 + 1) =
     * 0.9 / 1.4 = 0.642857. Colours from the material: oD0 = scene (0.05)
     * + ambient (0.1, 0.2, 0.3) + diffuse (0.5, 0.25, 0.125) * 1 = (0.65,
     * 0.5, 0.475), alpha the material's 0.75 (emission from the material
     * is not added: xemu's use_scene_ambient); oD1 = specular (1, 0.5,
     * 0.25) * pf = (0.642857, 0.321429, 0.160714), alpha v4's 0.4. */
    ff_identity();
    in[0][3] = 1;
    in[2][2] = 1;
    in[3][0] = 0.5f; in[3][1] = 1; in[3][2] = 1; in[3][3] = 0.6f;
    in[4][3] = 0.4f;
    in[7][0] = 0.3f; in[8][1] = 0.7f;
    nv2a_vsh_ff_lights_reset(&l);
    l.spec_params[0] = 0.1f; l.spec_params[1] = 0.5f; l.spec_params[2] = 1.0f;
    l.scene_amb[0] = l.scene_amb[1] = l.scene_amb[2] = 0.05f;
    l.emission[0] = 0.01f; l.emission[1] = 0.02f; l.emission[2] = 0.03f;
    l.mat_alpha = 0.75f;
    l.dir[0][2] = 2;
    l.half[0][1] = 0.6f; l.half[0][2] = 0.8f;
    l.amb[0][0] = 0.1f; l.amb[0][1] = 0.2f; l.amb[0][2] = 0.3f;
    l.dif[0][0] = 0.5f; l.dif[0][1] = 0.25f; l.dif[0][2] = 0.125f;
    l.spc[0][0] = 1; l.spc[0][1] = 0.5f; l.spc[0][2] = 0.25f;
    ff_lights_load(&l);
    cfg.lights = 1;                                 /* light 0 infinite */
    cfg.light_ctl = 1;                              /* separate specular */
    len = ff_run(&cfg, &o, "infinite light");
    printf("  ff one infinite light: %u slots\n", len);
    CHECK_F("inf d0 r", o.o[NV2A_VSH_O_D0][0], 0.65f);
    CHECK_F("inf d0 g", o.o[NV2A_VSH_O_D0][1], 0.5f);
    CHECK_F("inf d0 b", o.o[NV2A_VSH_O_D0][2], 0.475f);
    CHECK_F("inf d0 a", o.o[NV2A_VSH_O_D0][3], 0.75f);
    CHECK_F("inf d1 r", o.o[NV2A_VSH_O_D1][0], 0.9f / 1.4f);
    CHECK_F("inf d1 g", o.o[NV2A_VSH_O_D1][1], 0.5f * 0.9f / 1.4f);
    CHECK_F("inf d1 b", o.o[NV2A_VSH_O_D1][2], 0.25f * 0.9f / 1.4f);
    CHECK_F("inf d1 a", o.o[NV2A_VSH_O_D1][3], 0.4f);
    CHECK_F("inf b0 passed", o.o[NV2A_VSH_O_B0][0], 0.3f);
    CHECK_F("inf b1 passed", o.o[NV2A_VSH_O_B1][1], 0.7f);

    /* Specular not separate: the sum into oD0, oD1 the vertex's specular */
    cfg.light_ctl = 0;
    ff_run(&cfg, &o, "infinite light, specular summed");
    CHECK_F("inf sum d0 r", o.o[NV2A_VSH_O_D0][0], 0.65f + 0.9f / 1.4f);
    CHECK_F("inf sum d0 b", o.o[NV2A_VSH_O_D0][2], 0.475f + 0.25f * 0.9f / 1.4f);
    CHECK_F("inf sum d1 a", o.o[NV2A_VSH_O_D1][3], 0.4f);
    CHECK_F("inf sum d1 r", o.o[NV2A_VSH_O_D1][0], 0.0f);
    /* Specular off: oD0 without it (oD1 is the executor's (0, 0, 0, 1)) */
    cfg.specular_enable = 0;
    ff_run(&cfg, &o, "infinite light, specular off");
    CHECK_F("inf nospec d0 r", o.o[NV2A_VSH_O_D0][0], 0.65f);
    cfg.specular_enable = 1;
    cfg.light_ctl = 1;

    /* The light facing away: direction (0, 0, -1): n.VP clamps to 0, so no
     * diffuse and no specular (pf needs n.VP > 0); ambient stays. */
    l.dir[0][2] = -1;
    ff_lights_load(&l);
    ff_run(&cfg, &o, "infinite light behind");
    CHECK_F("behind d0 r", o.o[NV2A_VSH_O_D0][0], 0.15f);
    CHECK_F("behind d1 r", o.o[NV2A_VSH_O_D1][0], 0.0f);
    l.dir[0][2] = 2;

    /* Local eye: the eye at (0, 0, 10, 1), so VPeye = (0, 0, 1). Direction
     * (0, 0.6, 0.8): n.VP 0.8; H = normalize((0, 0.6, 1.8)) = (0,
     * 0.316228, 0.948683), n.H 0.948683; pf = 1.048683 / 1.474342 =
     * 0.711289. Specular white: oD1 0.711289. Diffuse 0.5 * 0.8 = 0.4 on
     * red: oD0.r = 0.05 + 0.1 + 0.4 = 0.55. */
    cst[0x38][2] = 10; cst[0x38][3] = 1;
    l.dir[0][1] = 0.6f; l.dir[0][2] = 0.8f;
    l.spc[0][0] = l.spc[0][1] = l.spc[0][2] = 1;
    ff_lights_load(&l);
    cfg.light_ctl = 1 | 0x10000;
    ff_run(&cfg, &o, "infinite light, local eye");
    CHECK_F("loceye d1", o.o[NV2A_VSH_O_D1][0], 0.711289f);
    CHECK_F("loceye d0 r", o.o[NV2A_VSH_O_D0][0], 0.55f);
    cfg.light_ctl = 1;

    /* One local (point) light at (0, 3, 4): VP = (0, 0.6, 0.8), d = 5,
     * n.VP 0.8 and, without the local eye, H = VP (xemu: normalize(VP +
     * 0)), n.H 0.8, pf 0.642857 as above. Attenuation (1, 0.1, 0.02):
     * 1 / (1 + 0.5 + 0.5) = 0.5. Diffuse from the vertex (COLOR_MATERIAL
     * 0x10), v3 = (0.5, 1, 1, 0.6); scene ambient 0. oD0 = ambient 0.2 *
     * 0.5 + v3 * (1, 0.5, 0) * 0.5 * 0.8 = (0.1 + 0.2, 0.1 + 0.2, 0.1) =
     * (0.3, 0.3, 0.1), alpha v3's 0.6. oD1 = 0.5 * 0.5 * pf = 0.160714. */
    nv2a_vsh_ff_lights_reset(&l);
    l.spec_params[0] = 0.1f; l.spec_params[1] = 0.5f; l.spec_params[2] = 1.0f;
    l.mat_alpha = 0.75f;
    l.pos[0][1] = 3; l.pos[0][2] = 4;
    l.atten[0][0] = 1; l.atten[0][1] = 0.1f; l.atten[0][2] = 0.02f;
    l.range[0] = 10;
    l.amb[0][0] = l.amb[0][1] = l.amb[0][2] = 0.2f;
    l.dif[0][0] = 1; l.dif[0][1] = 0.5f; l.dif[0][2] = 0;
    l.spc[0][0] = l.spc[0][1] = l.spc[0][2] = 0.5f;
    ff_identity();
    in[0][3] = 1;
    in[2][2] = 1;
    in[3][0] = 0.5f; in[3][1] = 1; in[3][2] = 1; in[3][3] = 0.6f;
    ff_lights_load(&l);
    cfg.lights = 2;                                 /* light 0 local */
    cfg.color_material = 0x10;                      /* diffuse from v3 */
    len = ff_run(&cfg, &o, "point light");
    printf("  ff one point light: %u slots\n", len);
    CHECK_F("point d0 r", o.o[NV2A_VSH_O_D0][0], 0.3f);
    CHECK_F("point d0 g", o.o[NV2A_VSH_O_D0][1], 0.3f);
    CHECK_F("point d0 b", o.o[NV2A_VSH_O_D0][2], 0.1f);
    CHECK_F("point d0 a", o.o[NV2A_VSH_O_D0][3], 0.6f);
    CHECK_F("point d1", o.o[NV2A_VSH_O_D1][0], 0.25f * 0.9f / 1.4f);
    /* Out of range (4 < d = 5): the light adds nothing, ambient included */
    l.range[0] = 4;
    ff_lights_load(&l);
    ff_run(&cfg, &o, "point light out of range");
    CHECK_F("range d0 r", o.o[NV2A_VSH_O_D0][0], 0.0f);
    CHECK_F("range d1 r", o.o[NV2A_VSH_O_D1][0], 0.0f);
    l.range[0] = 10;

    /* The same light as a spot, attenuation (1, 0, 0), diffuse white from
     * the material, nothing else. Spot direction (0, 0, 1, -0.3): s =
     * 0.8 - 0.3 = 0.5; falloff (L 0.1, M 0.5, N 0.5): (0.5 + 0.1) / (0.25 +
     * 0.5) = 0.8. oD0 = 1 * 0.8 (spot) * 0.8 (n.VP) = 0.64. */
    l.atten[0][1] = 0; l.atten[0][2] = 0;
    l.amb[0][0] = l.amb[0][1] = l.amb[0][2] = 0;
    l.dif[0][0] = l.dif[0][1] = l.dif[0][2] = 1;
    l.spc[0][0] = l.spc[0][1] = l.spc[0][2] = 0;
    l.spot_dir[0][2] = 1; l.spot_dir[0][3] = -0.3f;
    l.falloff[0][0] = 0.1f; l.falloff[0][1] = 0.5f; l.falloff[0][2] = 0.5f;
    ff_lights_load(&l);
    cfg.lights = 3;                                 /* light 0 spot */
    cfg.color_material = 0;
    len = ff_run(&cfg, &o, "spot light");
    printf("  ff one spot light: %u slots\n", len);
    CHECK_F("spot d0", o.o[NV2A_VSH_O_D0][0], 0.64f);
    /* Inside the inner cone (s = 1.3 >= 1): factor 1, oD0 0.8 */
    l.spot_dir[0][3] = 0.5f;
    ff_lights_load(&l);
    ff_run(&cfg, &o, "spot light inner");
    CHECK_F("spot inner d0", o.o[NV2A_VSH_O_D0][0], 0.8f);
    /* Outside (s = -0.1 <= 0): factor 0 */
    l.spot_dir[0][3] = -0.9f;
    ff_lights_load(&l);
    ff_run(&cfg, &o, "spot light outside");
    CHECK_F("spot outside d0", o.o[NV2A_VSH_O_D0][0], 0.0f);
    /* A negative denominator (M -2: -1 + 0.5 < 0): factor 0 */
    l.spot_dir[0][3] = -0.3f;
    l.falloff[0][1] = -2.0f;
    ff_lights_load(&l);
    ff_run(&cfg, &o, "spot light negative denominator");
    CHECK_F("spot neg den d0", o.o[NV2A_VSH_O_D0][0], 0.0f);

    /* Lighting on with no lights: oD0 the scene ambient and the material
     * alpha; emission from the vertex specular (COLOR_MATERIAL 2) adds
     * v4 * emission: 0.05 + 0.5 * 0.2 = 0.15. */
    nv2a_vsh_ff_lights_reset(&l);
    l.scene_amb[0] = 0.05f; l.emission[0] = 0.2f; l.mat_alpha = 0.25f;
    ff_lights_load(&l);
    in[4][0] = 0.5f;
    cfg.lights = 0;
    cfg.color_material = 2;
    ff_run(&cfg, &o, "no lights");
    CHECK_F("unlit-lit d0 r", o.o[NV2A_VSH_O_D0][0], 0.15f);
    CHECK_F("unlit-lit d0 a", o.o[NV2A_VSH_O_D0][3], 0.25f);
    /* Both from the vertex (emission diffuse, ambient specular: 0x09):
     * oD0 = v3 + v4 * emission = 0.5 + 0.5 * 0.2 = 0.6, alpha v3's 0.6 */
    cfg.color_material = 0x09 | 0x10;
    ff_run(&cfg, &o, "no lights, vertex sources");
    CHECK_F("vtx d0 r", o.o[NV2A_VSH_O_D0][0], 0.6f);
    CHECK_F("vtx d0 a", o.o[NV2A_VSH_O_D0][3], 0.6f);

    /* How long they get: eight lights of each kind with every texgen and
     * 4-matrix skinning. The program memory is 136 slots; what does not
     * fit returns 0 and the executor drops lights until it does. */
    {
        static uint32_t ff[NV2A_VSH_SLOTS][4];
        static const uint32_t gen[4][4] = {
            { 0x2402, 0x2402, 0x8512, 0x2400 }, { 0x2402, 0x2402, 0x8512, 0x2400 },
            { 0x2402, 0x2402, 0x8512, 0x2400 }, { 0x2402, 0x2402, 0x8512, 0x2400 } };
        static const uint32_t types[3] = { 0x5555, 0xAAAA, 0xFFFF };
        static const char *names[3] = { "infinite", "local", "spot" };
        memset(&cfg, 0, sizeof cfg);
        cfg.lighting = 1; cfg.lrow = LROW; cfg.specular_enable = 1;
        for (k = 0; k < 3; k++) {
            uint32_t n1, n8;
            cfg.lights = types[k] & 3u;
            n1 = nv2a_vsh_ff_program_cfg(ff, NV2A_VSH_SLOTS, &cfg);
            cfg.lights = types[k];
            n8 = nv2a_vsh_ff_program_cfg(ff, NV2A_VSH_SLOTS, &cfg);
            printf("  ff %s lights: one %u slots, eight %u%s\n", names[k], n1, n8,
                   n8 ? "" : " (over 136)");
            if (!n1) { printf("FAIL: one %s light does not fit\n", names[k]); failures++; }
        }
        cfg.lights = 0xFFFF; cfg.skin = 6; cfg.texgen = gen; cfg.normalize = 1;
        if (nv2a_vsh_ff_program_cfg(ff, NV2A_VSH_SLOTS, &cfg)) {
            printf("FAIL: eight spots, skinning and texgen claimed to fit\n"); failures++;
        }
        cfg.lights = 1; cfg.color_material = 0x55;
        len = nv2a_vsh_ff_program_cfg(ff, NV2A_VSH_SLOTS, &cfg);
        printf("  ff one light, 4-matrix skinning, every texgen: %u slots\n", len);
        if (!len) { printf("FAIL: one light with skinning and texgen does not fit\n"); failures++; }
    }
}

int main(void)
{
    Nv2aVshOut o;
    char buf[128];
    int i, n = 0;

    /* dp4 R12.x/y/z/w, v0, c[96..99]: a projection that scales x by 2, y by 3,
     * leaves z, and puts z into w (so w = 4 for z = 4). */
    for (i = 0; i < 4; i++) {
        memset(prog[n], 0, 16);
        src(prog[n], 0, V, 0, SWZ_XYZW, 0);
        src(prog[n], 1, C, 96 + i, SWZ_XYZW, 0);
        mac(prog[n], 7 /*dp4*/, 12, 8 >> i, 0, 0);
        n++;
    }
    /* mov oD0, v3 and mov oT0, v9 */
    memset(prog[n], 0, 16);
    src(prog[n], 0, V, 3, SWZ_XYZW, 0);
    mac(prog[n], 1, 0, 0, 3 /*oD0*/, 0xF);
    n++;
    memset(prog[n], 0, 16);
    src(prog[n], 0, V, 9, SWZ_XYZW, 0);
    mac(prog[n], 1, 0, 0, 9 /*oT0*/, 0xF);
    n++;
    /* XDK epilogue */
    memset(prog[n], 0, 16);                    /* mul oPos.xyz, R12, c58 + rcc R1.x, R12.w */
    src(prog[n], 0, R, 12, SWZ_XYZW, 0);
    src(prog[n], 1, C, 58, SWZ_XYZW, 0);
    src(prog[n], 2, R, 12, SWZ_W, 0);
    mac(prog[n], 2, 0, 0, 0, 0xE);
    ilu(prog[n], 3 /*rcc*/, 0, 0x8);
    n++;
    memset(prog[n], 0, 16);                    /* mad oPos.xyz, R12, R1.x, c59 */
    src(prog[n], 0, R, 12, SWZ_XYZW, 0);
    src(prog[n], 1, R, 1, SWZ_X, 0);
    src(prog[n], 2, C, 59, SWZ_XYZW, 0);
    mac(prog[n], 4, 0, 0, 0, 0xE);
    put(prog[n], 3, 0, 1, 1);                  /* final */
    n++;

    memset(cst, 0, sizeof cst);
    cst[96][0] = 2;                             /* row x */
    cst[97][1] = 3;                             /* row y */
    cst[98][2] = 1;                             /* row z */
    cst[99][2] = 1;                             /* row w = z */
    cst[58][0] = 320; cst[58][1] = -240; cst[58][2] = 16777215.0f;
    cst[59][0] = 320; cst[59][1] = 240;  cst[59][2] = 0;

    memset(in, 0, sizeof in);
    in[0][0] = 1; in[0][1] = 2; in[0][2] = 4; in[0][3] = 1;
    in[3][0] = 0.25f; in[3][1] = 0.5f; in[3][2] = 0.75f; in[3][3] = 1;
    in[9][0] = 0.125f; in[9][1] = 0.875f;

    for (i = 0; i < n; i++)
        printf("  %2d: %08X %08X %08X  %s\n", i, prog[i][1], prog[i][2], prog[i][3],
               nv2a_vsh_disasm(prog[i], buf, sizeof buf));

    nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0,
                 (const float (*)[4])in, &o);
    if (!o.ok) { printf("FAIL: no final instruction reached\n"); failures++; }
    if (o.steps != n) { printf("FAIL: steps %d want %d\n", o.steps, n); failures++; }
    /* clip = (2, 6, 4, 4); screen = clip.xyz/w * scale + offset */
    CHECK_F("oPos.x", o.o[NV2A_VSH_O_POS][0], 2.0f / 4 * 320 + 320);
    CHECK_F("oPos.y", o.o[NV2A_VSH_O_POS][1], 6.0f / 4 * -240 + 240);
    CHECK_F("oPos.z", o.o[NV2A_VSH_O_POS][2], 4.0f / 4 * 16777215.0f);
    CHECK_F("oPos.w", o.o[NV2A_VSH_O_POS][3], 4.0f);
    CHECK_F("oD0.y", o.o[NV2A_VSH_O_D0][1], 0.5f);
    CHECK_F("oD0.w", o.o[NV2A_VSH_O_D0][3], 1.0f);
    CHECK_F("oT0.x", o.o[NV2A_VSH_O_T0][0], 0.125f);
    CHECK_F("oT0.y", o.o[NV2A_VSH_O_T0][1], 0.875f);

    /* ARL + relative constant read, negate and swizzle. */
    memset(prog, 0, sizeof prog);
    n = 0;
    src(prog[n], 0, V, 1, SWZ_X, 0);           /* arl a0, v1.x */
    put(prog[n], 1, 21, 4, 13);
    n++;
    src(prog[n], 0, C, 10, 0xE4 /* wzyx */, 1); /* mov oT1, -c[a0+10].wzyx */
    put(prog[n], 3, 1, 1, 1);
    mac(prog[n], 1, 0, 0, 10, 0xF);
    put(prog[n], 3, 0, 1, 1);
    n++;
    in[1][0] = 2.0f;
    cst[12][0] = 1; cst[12][1] = 2; cst[12][2] = 3; cst[12][3] = 4;
    nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0,
                 (const float (*)[4])in, &o);
    for (i = 0; i < n; i++)
        printf("  %2d: %s\n", i, nv2a_vsh_disasm(prog[i], buf, sizeof buf));
    CHECK_F("rel x", o.o[NV2A_VSH_O_T0 + 1][0], -4);
    CHECK_F("rel y", o.o[NV2A_VSH_O_T0 + 1][1], -3);
    CHECK_F("rel w", o.o[NV2A_VSH_O_T0 + 1][3], -1);

    /* oFog carried (nv2a_vsh_run_fog): a program that does not write oFog
     * leaves the value it started with; without one it is (0, 0, 0, 1). */
    {
        static const float carried[4] = {0.7f, 0.25f, 0.5f, 0.125f};
        nv2a_vsh_run_fog((const uint32_t (*)[4])prog, 0, cst, 0,
                         (const float (*)[4])in, carried, &o);
        CHECK_F("carried oFog.x", o.o[NV2A_VSH_O_FOG][0], 0.7f);
        CHECK_F("carried oFog.w", o.o[NV2A_VSH_O_FOG][3], 0.125f);
        CHECK_F("carry, oD0.x untouched", o.o[NV2A_VSH_O_D0][0], 0.0f);
        nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0,
                     (const float (*)[4])in, &o);
        CHECK_F("uncarried oFog.x", o.o[NV2A_VSH_O_FOG][0], 0.0f);
        CHECK_F("uncarried oFog.w", o.o[NV2A_VSH_O_FOG][3], 1.0f);
    }

    /* A MAC paired with an ILU: the MAC's temp write to R1 is dropped (the
     * ILU's goes there), one to another register stays. The instruction
     * words are abaire/nv2a_vsh_cpu #16's tests (89315e8e, Unlicense):
     * "MOV R1.x, v0 + MOV R1.y, v0" and "MOV R2.x, v0 + MOV R2.y, v0",
     * measured on hardware by nxdk_vsh_tests paired_ilu_non_r1_temp_out
     * [verified: the PR's citation]. Then mov oT0, R1 and mov oT1, R2. */
    {
        static const uint32_t pair_r1[4] = {0x00000000, 0x0220001B, 0x0836006C, 0x28140000};
        static const uint32_t pair_r2[4] = {0x00000000, 0x0220001B, 0x0836006C, 0x28240000};
        int k;
        for (k = 0; k < 2; k++) {
            memset(prog, 0, sizeof prog);
            memset(in, 0, sizeof in);
            n = 0;
            memcpy(prog[n++], k ? pair_r2 : pair_r1, 16);
            src(prog[n], 0, R, 1, SWZ_XYZW, 0);    /* mov oT0, R1 */
            mac(prog[n], 1, 0, 0, 9, 0xF);
            n++;
            src(prog[n], 0, R, 2, SWZ_XYZW, 0);    /* mov oT1, R2 */
            mac(prog[n], 1, 0, 0, 10, 0xF);
            put(prog[n], 3, 0, 1, 1);
            n++;
            in[0][0] = 0.75f; in[0][1] = 0.5f; in[0][2] = 2.0f; in[0][3] = 3.0f;
            nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0,
                         (const float (*)[4])in, &o);
            printf("  pair %d: %s\n", k, nv2a_vsh_disasm(prog[0], buf, sizeof buf));
            CHECK_F(k ? "pair R2: R1.x" : "pair R1: R1.x (MAC dropped)", o.o[NV2A_VSH_O_T0][0], 0.0f);
            CHECK_F("pair: R1.y (ILU)", o.o[NV2A_VSH_O_T0][1], 0.5f);
            CHECK_F(k ? "pair R2: R2.x (MAC)" : "pair R1: R2.x", o.o[NV2A_VSH_O_T0 + 1][0],
                    k ? 0.75f : 0.0f);
        }
    }

    /* The fixed-function transform as a program (nv2a_vsh_ff_program): a
     * composite in c[0..3] with a real w row, the position divided into
     * pixels with the clip w kept, fog from w, colours and texcoords
     * passed through. Worked by hand: pos (2, 3, 4, 1) through rows
     * (10 0 0 5) (0 -10 0 7) (0 0 100 1) (0 0 1 2) is (25, -23, 401, 6). */
    {
        uint32_t ff[NV2A_VSH_SLOTS][4];
        uint32_t len = nv2a_vsh_ff_program(ff, NV2A_VSH_SLOTS);
        static const float rows[4][4] = {
            { 10, 0, 0, 5 }, { 0, -10, 0, 7 }, { 0, 0, 100, 1 }, { 0, 0, 1, 2 } };
        memset(cst, 0, sizeof cst);
        memset(in, 0, sizeof in);
        memcpy(cst, rows, sizeof rows);
        cst[59][0] = 10; cst[59][1] = 20;     /* the viewport offset, added to x and y */
        in[0][0] = 2; in[0][1] = 3; in[0][2] = 4; in[0][3] = 1;
        in[3][0] = 0.25f; in[3][1] = 0.5f; in[3][2] = 0.75f; in[3][3] = 1;
        in[9][0] = 0.125f; in[9][1] = 0.875f;
        nv2a_vsh_run((const uint32_t (*)[4])ff, 0, cst, 0,
                     (const float (*)[4])in, &o);
        for (i = 0; i < (int)len; i++)
            printf("  ff %2d: %s\n", i, nv2a_vsh_disasm(ff[i], buf, sizeof buf));
        if (!len || !o.ok) { printf("FAIL: ff program did not finish\n"); failures++; }
        CHECK_F("ff x", o.o[NV2A_VSH_O_POS][0], 25.0f / 6.0f + 10.0f);
        CHECK_F("ff y", o.o[NV2A_VSH_O_POS][1], -23.0f / 6.0f + 20.0f);
        CHECK_F("ff z", o.o[NV2A_VSH_O_POS][2], 401.0f / 6.0f);
        CHECK_F("ff w", o.o[NV2A_VSH_O_POS][3], 6.0f);
        CHECK_F("ff fog", o.o[NV2A_VSH_O_FOG][0], 6.0f);
        CHECK_F("ff d0", o.o[NV2A_VSH_O_D0][1], 0.5f);
        CHECK_F("ff d0 w", o.o[NV2A_VSH_O_D0][3], 1.0f);
        CHECK_F("ff t0", o.o[NV2A_VSH_O_T0][1], 0.875f);
    }

    /* The fog distance the fixed-function program writes under each
     * SET_FOG_GEN_MODE (xemu vsh-ff.c; hw_goldens Fog_gen FF). Worked by
     * hand: pos (2, 3, 4, 1) through the modelview rows (1 0 0 10) (0 1 0
     * 20) (0 0 1 30) (0 0 0 1) is eye (12, 23, 34, 1); the fog plane (0, 0,
     * 2, 1) gives 69, (0, 0, -2, 1) -67 (ABS_PLANAR too: the hardware takes
     * no absolute value, Fog_eye_space_W); RADIAL |eye.xyz| =
     * sqrt(1829); SPEC_ALPHA v4.w clamped to 0..1; FOG_X v5.x. With the
     * modelview's last row (0 0 0 2) eye w is 2 and the eye position is
     * halved first (hw_goldens Fog_eye_space_W): planar 2 * 17 + 1 = 35,
     * radial sqrt(1829) / 2. */
    {
        static const struct { uint32_t gen; float plane_z, spec_a, ew, want; const char *what; } k[] = {
            { 2,  2.0f, 0.5f, 1, 69.0f,  "planar" },
            { 3, -2.0f, 0.5f, 1, -67.0f, "abs planar" },
            { 1,  2.0f, 0.5f, 1, 42.766809f, "radial" },
            { 0,  2.0f, 1.5f, 1, 1.0f,   "spec alpha over 1" },
            { 0,  2.0f, -0.5f, 1, 0.0f,  "spec alpha below 0" },
            { 0,  2.0f, 0.25f, 1, 0.25f, "spec alpha" },
            { 6,  2.0f, 0.5f, 1, 7.0f,   "fog x" },
            { 2,  2.0f, 0.5f, 2, 35.0f,  "planar, eye w 2" },
            { 1,  2.0f, 0.5f, 2, 21.383404f, "radial, eye w 2" },
        };
        static const float mv[4][4] = {
            { 1, 0, 0, 10 }, { 0, 1, 0, 20 }, { 0, 0, 1, 30 }, { 0, 0, 0, 1 } };
        static const float rows[4][4] = {
            { 10, 0, 0, 5 }, { 0, -10, 0, 7 }, { 0, 0, 100, 1 }, { 0, 0, 1, 2 } };
        int j;
        for (j = 0; j < (int)(sizeof k / sizeof k[0]); j++) {
            uint32_t ff[NV2A_VSH_SLOTS][4];
            Nv2aFfpConfig cfg;
            uint32_t len;
            char what[64];
            memset(&cfg, 0, sizeof cfg);
            cfg.fog_enable = 1;
            cfg.fog_gen = k[j].gen;
            len = nv2a_vsh_ff_program_cfg(ff, NV2A_VSH_SLOTS, &cfg);
            memset(cst, 0, sizeof cst);
            memset(in, 0, sizeof in);
            memcpy(cst, rows, sizeof rows);
            memcpy(&cst[8], mv, sizeof mv);
            cst[11][3] = k[j].ew;
            cst[0x39][2] = k[j].plane_z; cst[0x39][3] = 1;
            in[0][0] = 2; in[0][1] = 3; in[0][2] = 4; in[0][3] = 1;
            in[4][3] = k[j].spec_a;
            in[5][0] = 7;
            nv2a_vsh_run((const uint32_t (*)[4])ff, 0, cst, 0,
                         (const float (*)[4])in, &o);
            snprintf(what, sizeof what, "ff fog gen %s", k[j].what);
            if (!len || !o.ok) { printf("FAIL: %s: program did not finish\n", what); failures++; }
            CHECK_F(what, o.o[NV2A_VSH_O_FOG][0], k[j].want);
        }
    }

    /* Texture coordinates made by the fixed-function program: stage 0's
     * through its texture matrix, stage 1's S from the eye-space position
     * and T from the object-space one. Worked by hand: pos (2, 3, 4, 1); the
     * modelview's rows (1 0 0 10) (0 1 0 20) (0 0 1 30) (0 0 0 1) give eye
     * (12, 23, 34, 1); stage 1's S plane (1 0 0 0) gives 12, its T plane
     * (0 1 0 5) on the object position gives 8; stage 0's texcoord (0.5,
     * 0.25) through rows (2 0 0 0) (0 4 0 1) (0 0 1 0) (0 0 0 1) gives
     * (1, 2, 0, 1). */
    {
        uint32_t ff[NV2A_VSH_SLOTS][4];
        static const uint32_t gen[4][4] = { { 0, 0, 0, 0 }, { 0x2400, 0x2401, 0, 0 } };
        static const uint32_t mat[4] = { 1, 0, 0, 0 };
        uint32_t len = nv2a_vsh_ff_program_tex(ff, NV2A_VSH_SLOTS, gen, mat, 0);
        int r;
        memset(cst, 0, sizeof cst);
        memset(in, 0, sizeof in);
        for (r = 0; r < 4; r++) cst[r][r] = 1.0f;                 /* composite: identity rows */
        cst[3][3] = 1.0f;
        cst[8][0] = 1; cst[8][3] = 10; cst[9][1] = 1; cst[9][3] = 20;
        cst[10][2] = 1; cst[10][3] = 30; cst[11][3] = 1;         /* modelview */
        cst[0x48][0] = 1;                                          /* stage 1 S plane */
        cst[0x49][1] = 1; cst[0x49][3] = 5;                        /* stage 1 T plane */
        cst[0x44][0] = 2; cst[0x45][1] = 4; cst[0x45][3] = 1;
        cst[0x46][2] = 1; cst[0x47][3] = 1;                        /* stage 0 matrix */
        in[0][0] = 2; in[0][1] = 3; in[0][2] = 4; in[0][3] = 1;
        in[9][0] = 0.5f; in[9][1] = 0.25f; in[9][3] = 1;
        nv2a_vsh_run((const uint32_t (*)[4])ff, 0, cst, 0,
                     (const float (*)[4])in, &o);
        for (i = 0; i < (int)len; i++)
            printf("  fftex %2d: %s\n", i, nv2a_vsh_disasm(ff[i], buf, sizeof buf));
        if (!len || !o.ok) { printf("FAIL: ff texgen program did not finish\n"); failures++; }
        CHECK_F("tex0 s", o.o[NV2A_VSH_O_T0][0], 1.0f);
        CHECK_F("tex0 t", o.o[NV2A_VSH_O_T0][1], 2.0f);
        CHECK_F("tex1 s eye", o.o[NV2A_VSH_O_T0 + 1][0], 12.0f);
        CHECK_F("tex1 t obj", o.o[NV2A_VSH_O_T0 + 1][1], 8.0f);
        CHECK_F("pos x", o.o[NV2A_VSH_O_POS][0], 2.0f);
    }

    /* Reflection and normal maps: identity modelview and its inverse, the
     * position (3, 0, -4) and the normal (0, 0, 1). Worked by hand: u = e/|e|
     * = (0.6, 0, -0.8), n.u = -0.8, r = u - 2 (n.u) n = (0.6, 0, 0.8); the
     * normal map gives n = (0, 0, 1). */
    {
        uint32_t ff[NV2A_VSH_SLOTS][4];
        static const uint32_t gen[4][4] = { { 0x8512, 0x8512, 0x8512, 0 }, { 0x8511, 0x8511, 0x8511, 0 } };
        uint32_t len = nv2a_vsh_ff_program_tex(ff, NV2A_VSH_SLOTS, gen, NULL, 1);
        int r;
        memset(cst, 0, sizeof cst);
        memset(in, 0, sizeof in);
        for (r = 0; r < 4; r++) { cst[r][r] = 1.0f; cst[8 + r][r] = 1.0f; }
        /* The inverse modelview's rows dotted with the normal (xemu), not
         * its transpose: rows (0 1 0) (0 0 1) (1 0 0) take (1, 0, 0) to
         * (0, 0, 1); the transpose would give (0, 1, 0). */
        cst[12][1] = 1; cst[13][2] = 1; cst[14][0] = 1; cst[15][3] = 1;
        in[0][0] = 3; in[0][2] = -4; in[0][3] = 1;
        in[2][0] = 1;
        nv2a_vsh_run((const uint32_t (*)[4])ff, 0, cst, 0,
                     (const float (*)[4])in, &o);
        if (!len || !o.ok) { printf("FAIL: ff reflection program did not finish (len %u)\n", len); failures++; }
        CHECK_F("refl s", o.o[NV2A_VSH_O_T0][0], 0.6f);
        CHECK_F("refl t", o.o[NV2A_VSH_O_T0][1], 0.0f);
        CHECK_F("refl r", o.o[NV2A_VSH_O_T0][2], 0.8f);
        CHECK_F("normal s", o.o[NV2A_VSH_O_T0 + 1][0], 0.0f);
        CHECK_F("normal r", o.o[NV2A_VSH_O_T0 + 1][2], 1.0f);
        printf("  ff reflection program: %u slots\n", len);
    }

    /* The sphere map (xemu vsh-ff.c TEXGEN_SPHERE_MAP): the same vertex, so
     * r = (0.6, 0, 0.8); m = 2 |r + (0, 0, 1)| = 2 sqrt(3.6); S = r.x / m +
     * 0.5 = 0.658114, T = 0.5. On R or Q it is no mode: the vertex's own. */
    {
        uint32_t ff[NV2A_VSH_SLOTS][4];
        static const uint32_t gen[4][4] = { { 0 }, { 0 }, { 0x2402, 0x2402, 0, 0x2402 } };
        uint32_t len = nv2a_vsh_ff_program_tex(ff, NV2A_VSH_SLOTS, gen, NULL, 1);
        int r;
        memset(cst, 0, sizeof cst);
        memset(in, 0, sizeof in);
        for (r = 0; r < 4; r++) { cst[r][r] = 1.0f; cst[8 + r][r] = 1.0f; cst[12 + r][r] = 1.0f; }
        in[0][0] = 3; in[0][2] = -4; in[0][3] = 1;
        in[2][2] = 1;
        in[11][0] = 7; in[11][1] = 8; in[11][2] = 9; in[11][3] = 10;
        nv2a_vsh_run((const uint32_t (*)[4])ff, 0, cst, 0,
                     (const float (*)[4])in, &o);
        if (!len || !o.ok) { printf("FAIL: ff sphere program did not finish (len %u)\n", len); failures++; }
        CHECK_F("sphere s", o.o[NV2A_VSH_O_T0 + 2][0], 0.658114f);
        CHECK_F("sphere t", o.o[NV2A_VSH_O_T0 + 2][1], 0.5f);
        CHECK_F("sphere r own", o.o[NV2A_VSH_O_T0 + 2][2], 9.0f);
        CHECK_F("sphere q own", o.o[NV2A_VSH_O_T0 + 2][3], 10.0f);
        CHECK_F("sphere stage 0 own", o.o[NV2A_VSH_O_T0][0], 0.0f);
        printf("  ff sphere program: %u slots\n", len);
    }

    /* NV2A_FFP_EYE_DIST: oPts.x the eye-space position's length, w included
     * (xemu's d_e): (3, 0, -4, 1) under the identity modelview, sqrt(26). */
    {
        uint32_t ff[NV2A_VSH_SLOTS][4];
        uint32_t len = nv2a_vsh_ff_program_ex(ff, NV2A_VSH_SLOTS, NULL, NULL, 0,
                                              NV2A_FFP_EYE_DIST);
        int r;
        memset(cst, 0, sizeof cst);
        memset(in, 0, sizeof in);
        for (r = 0; r < 4; r++) { cst[r][r] = 1.0f; cst[8 + r][r] = 1.0f; }
        in[0][0] = 3; in[0][2] = -4; in[0][3] = 1;
        nv2a_vsh_run((const uint32_t (*)[4])ff, 0, cst, 0,
                     (const float (*)[4])in, &o);
        if (!len || !o.ok) { printf("FAIL: ff eye-distance program did not finish\n"); failures++; }
        CHECK_F("eye distance", o.o[NV2A_VSH_O_PTS][0], 5.0990195f);
    }

    /* Every texgen on every stage with its matrix: the longest program
     * still fits the 136 program slots (nv2a_pb_exec.c draw_primitive). */
    {
        uint32_t ff[NV2A_VSH_SLOTS][4];
        static const uint32_t gen[4][4] = {
            { 0x2402, 0x2402, 0x8512, 0x2400 }, { 0x2402, 0x2402, 0x8512, 0x2400 },
            { 0x2402, 0x2402, 0x8512, 0x2400 }, { 0x2402, 0x2402, 0x8512, 0x2400 } };
        static const uint32_t mat[4] = { 1, 1, 1, 1 };
        uint32_t len = nv2a_vsh_ff_program_ex(ff, NV2A_VSH_SLOTS, gen, mat, 1,
                                              NV2A_FFP_EYE_DIST);
        if (!len || len > NV2A_VSH_SLOTS) { printf("FAIL: longest ff program %u slots (want 1..136)\n", len); failures++; }
        else printf("  ff longest program: %u slots\n", len);
    }

    ff_skin_tests();
    ff_light_tests();

    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("nv2a_vsh: all passed\n");
    return 0;
}

/*
 * nv2a_ff_exec: fixed-function skinning and lighting through the executor
 * (nv2a_pb_exec.c draw_primitive, nv2a_vsh_ff_program_cfg).
 *
 *   light     SET_LIGHTING_ENABLE, SET_LIGHT_ENABLE_MASK, the material and
 *             SET_LIGHT_* methods (light 0 infinite, then light 1 local, so
 *             the 0x80 stride is read too) make a batch whose program,
 *             run on the constants the backend sees, lights the vertex as
 *             worked by hand from xemu's vsh-ff.c
 *   restore   the title's own constants at the light rows (c[0x60..]) are
 *             back after the batch, and the program slots too
 *   skin      SET_SKIN_MODE 2 blends MODELVIEW0 and 1 by v1
 *   off       RECOMP_DEBUG pb_ff_light / pb_ff_skin are read once, so not
 *             tested here; the default (on) is
 *
 * The backend runs the program it is handed with nv2a_vsh_run on inputs of
 * its own (the vertex attributes are not what is under test). Exit 0 when
 * all hold.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "kernel.h"
#include "nv2a_pb_state.h"
#include "nv2a_vsh_cpu.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

void nv2a_pb_exec_method(uint32_t subch, uint32_t method, uint32_t param);
void nv2a_pb_exec_report(void);

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

static int s_fails;
#define CHECK(c, ...) do { if (!(c)) { s_fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
#define NEAR(g, w) (fabsf((g) - (w)) <= 1e-4f * (1.0f + fabsf(w)))

/* ---- a backend that runs the batch's program on one vertex --------------- */
static float s_in[NV2A_VSH_INPUTS][4];
static Nv2aVshOut s_out;
static int s_draws, s_program;
static float s_c60[4];

static void t_draw(const struct nv2a_pb_draw *d)
{
    const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
    static float c[NV2A_VSH_CONSTANTS][4];
    s_draws++;
    s_program = d->program && (v->mode & 2u);
    memcpy(c, v->c, sizeof c);
    memcpy(s_c60, c[0x60], sizeof s_c60);
    nv2a_vsh_run((const uint32_t (*)[4])v->prog, v->start, c, 0,
                 (const float (*)[4])s_in, &s_out);
}
static const struct nv2a_pb_backend s_tb = { .on_draw = t_draw };

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void m(uint32_t method, uint32_t param) { nv2a_pb_exec_method(0, method, param); }
static void mf(uint32_t method, float f) { m(method, f2u(f)); }

/* A 4x4 matrix method block from its rows */
static void matrix(uint32_t base, const float r[4][4])
{
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            mf(base + 4u * (uint32_t)(i * 4 + j), r[i][j]);
}

static const float ident[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };
static const float scale2[4][4] = { { 2, 0, 0, 0 }, { 0, 2, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };

static void draw_tri(void)
{
    m(0x17FC, 5);                       /* SET_BEGIN_END: triangles */
    m(0x1810, 2u << 24);                /* DRAW_ARRAYS 0..2 */
    m(0x17FC, 0);
}

static void build_xbe(uint8_t *xbe, size_t n)
{
    uint32_t v;
    memset(xbe, 0, n);
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);   /* base address */
    v = (uint32_t)n; memcpy(xbe + 0x108, &v, 4);    /* header size */
    v = 0;           memcpy(xbe + 0x11C, &v, 4);    /* no sections */
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);    /* section headers */
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4); /* empty thunks */
}

int main(void)
{
    static uint8_t xbe[0x1000];
    int i;

    build_xbe(xbe, sizeof xbe);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe)) {
        printf("nv2a_ff_exec: no memory layout\n");
        return 2;
    }
    recomp_env_set(RENV_PB_EXEC, "1");
    recomp_env_set(RENV_DRAW_MERGE, "0");   /* each batch reaches the backend at its END, not at the next one */
    nv2a_pb_set_backend(&s_tb);
    m(0x0100, 0);                       /* the executor's first-call setup */

    /* Matrices: the composite scales x and y by 2 (not the identity, so the
     * batch is transformed), modelview and its inverse the identity. */
    matrix(0x0680, scale2);
    matrix(0x0480, ident);
    matrix(0x0580, ident);
    /* v0: three floats at 0x00100000 (what it holds does not matter) */
    m(0x1720, 0x00100000u);
    m(0x1760, 2u | 3u << 4 | 12u << 8);
    /* The title's own constant at c[0x60], where the light rows go */
    m(0x1EA4, 0x60);
    mf(0x0B80, 1); mf(0x0B84, 2); mf(0x0B88, 3); mf(0x0B8C, 4);

    /* Light 0 infinite, as tests/nv2a_vsh's: n.VP 1, n.H 0.8, pf 0.642857;
     * oD0 = 0.05 + (0.1, 0.2, 0.3) + (0.5, 0.25, 0.125) = (0.65, 0.5,
     * 0.475), alpha 0.75; oD1 = (1, 0.5, 0.25) * pf (separate specular). */
    m(0x0314, 1);                       /* SET_LIGHTING_ENABLE */
    m(0x03BC, 1);                       /* light 0 infinite */
    m(0x0298, 0);                       /* colours from the material */
    m(0x0294, 1);                       /* SET_LIGHT_CONTROL: separate specular */
    m(0x03B8, 1);                       /* SET_SPECULAR_ENABLE */
    mf(0x09E0, 0.1f); mf(0x09E4, 0.5f); mf(0x09E8, 1.0f);       /* L M N */
    for (i = 0; i < 3; i++) mf(0x0A10 + 4u * (uint32_t)i, 0.05f);
    mf(0x03B4, 0.75f);                  /* SET_MATERIAL_ALPHA */
    mf(0x1000, 0.1f); mf(0x1004, 0.2f); mf(0x1008, 0.3f);       /* ambient */
    mf(0x100C, 0.5f); mf(0x1010, 0.25f); mf(0x1014, 0.125f);    /* diffuse */
    mf(0x1018, 1.0f); mf(0x101C, 0.5f); mf(0x1020, 0.25f);      /* specular */
    mf(0x1028, 0); mf(0x102C, 0.6f); mf(0x1030, 0.8f);          /* half vector */
    mf(0x1034, 0); mf(0x1038, 0); mf(0x103C, 2);                 /* direction */
    memset(s_in, 0, sizeof s_in);
    s_in[0][3] = 1;
    s_in[2][2] = 1;                     /* normal (0, 0, 1) */
    s_in[4][3] = 0.4f;
    draw_tri();
    CHECK(s_draws == 1, "light: %d draws", s_draws);
    CHECK(s_program, "light: not drawn as a program");
    CHECK(s_out.ok, "light: program did not finish");
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D0][0], 0.65f), "light: oD0.r %g", s_out.o[NV2A_VSH_O_D0][0]);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D0][1], 0.5f), "light: oD0.g %g", s_out.o[NV2A_VSH_O_D0][1]);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D0][2], 0.475f), "light: oD0.b %g", s_out.o[NV2A_VSH_O_D0][2]);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D0][3], 0.75f), "light: oD0.a %g", s_out.o[NV2A_VSH_O_D0][3]);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D1][0], 0.9f / 1.4f), "light: oD1.r %g", s_out.o[NV2A_VSH_O_D1][0]);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D1][2], 0.25f * 0.9f / 1.4f), "light: oD1.b %g", s_out.o[NV2A_VSH_O_D1][2]);
    CHECK(s_c60[1] == 1.0f && s_c60[2] == 10000.0f, "light: c[0x60] at the draw (%g %g) is not the light block",
          s_c60[1], s_c60[2]);
    {
        const struct nv2a_pb_vsh *v = nv2a_pb_vsh_state();
        CHECK(v->c[0x60][0] == 1 && v->c[0x60][1] == 2 && v->c[0x60][2] == 3 && v->c[0x60][3] == 4,
              "restore: c[0x60] after the batch is %g %g %g %g",
              v->c[0x60][0], v->c[0x60][1], v->c[0x60][2], v->c[0x60][3]);
        CHECK((v->mode & 3u) == 0, "restore: mode 0x%X after the batch", v->mode);
    }

    /* Light 1 local (mask 2 << 2), light 0 off: at (0, 3, 4), attenuation
     * (1, 0.1, 0.02) at d 5 is 0.5, range 10; n.VP = n.H = 0.8. oD0 = 0.05
     * + 0.2 * 0.5 + (1, 0.5, 0) * 0.5 * 0.8 = (0.55, 0.35, 0.15); oD1 = 0.5
     * * 0.5 * pf. */
    m(0x03BC, 2u << 2);
    mf(0x1080, 0.2f); mf(0x1084, 0.2f); mf(0x1088, 0.2f);       /* ambient */
    mf(0x108C, 1.0f); mf(0x1090, 0.5f); mf(0x1094, 0.0f);       /* diffuse */
    mf(0x1098, 0.5f); mf(0x109C, 0.5f); mf(0x10A0, 0.5f);       /* specular */
    mf(0x10A4, 10);                                              /* range */
    mf(0x10DC, 0); mf(0x10E0, 3); mf(0x10E4, 4);                 /* position */
    mf(0x10E8, 1); mf(0x10EC, 0.1f); mf(0x10F0, 0.02f);         /* attenuation */
    draw_tri();
    CHECK(s_draws == 2, "local: %d draws", s_draws);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D0][0], 0.55f), "local: oD0.r %g", s_out.o[NV2A_VSH_O_D0][0]);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D0][1], 0.35f), "local: oD0.g %g", s_out.o[NV2A_VSH_O_D0][1]);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D0][2], 0.15f), "local: oD0.b %g", s_out.o[NV2A_VSH_O_D0][2]);
    CHECK(NEAR(s_out.o[NV2A_VSH_O_D1][0], 0.25f * 0.9f / 1.4f), "local: oD1.r %g", s_out.o[NV2A_VSH_O_D1][0]);

    /* Skinning, unlit: MODELVIEW0 a translation by (10, 0, 0), MODELVIEW1
     * a scale by 2, weights 0.25 and 0.75: (1, 2, 3, 1) goes to (4.25, 3.5,
     * 5.25, 1), the composite to (8.5, 7, 5.25); the colour the vertex's. */
    {
        static const float tr[4][4] = { { 1, 0, 0, 10 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0, 0, 0, 1 } };
        static const float sc[4][4] = { { 2, 0, 0, 0 }, { 0, 2, 0, 0 }, { 0, 0, 2, 0 }, { 0, 0, 0, 1 } };
        m(0x0314, 0);
        m(0x0328, 2);                   /* SET_SKIN_MODE 2 */
        matrix(0x0480, tr);
        matrix(0x04C0, sc);             /* MODELVIEW1 */
        memset(s_in, 0, sizeof s_in);
        s_in[0][0] = 1; s_in[0][1] = 2; s_in[0][2] = 3; s_in[0][3] = 1;
        s_in[1][0] = 0.25f; s_in[1][1] = 0.75f;
        s_in[3][0] = 0.125f;
        draw_tri();
        CHECK(s_draws == 3, "skin: %d draws", s_draws);
        CHECK(NEAR(s_out.o[NV2A_VSH_O_POS][0], 8.5f), "skin: x %g", s_out.o[NV2A_VSH_O_POS][0]);
        CHECK(NEAR(s_out.o[NV2A_VSH_O_POS][1], 7.0f), "skin: y %g", s_out.o[NV2A_VSH_O_POS][1]);
        CHECK(NEAR(s_out.o[NV2A_VSH_O_POS][2], 5.25f), "skin: z %g", s_out.o[NV2A_VSH_O_POS][2]);
        CHECK(NEAR(s_out.o[NV2A_VSH_O_D0][0], 0.125f), "skin: oD0.r %g", s_out.o[NV2A_VSH_O_D0][0]);
    }

    nv2a_pb_exec_report();
    if (s_fails) {
        printf("nv2a_ff_exec: %d failure(s)\n", s_fails);
        return 1;
    }
    printf("nv2a_ff_exec: PASS\n");
    return 0;
}

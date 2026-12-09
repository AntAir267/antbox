/**
 * NV2A vertex program interpreter, on the CPU.
 *
 * The pushbuffer executor (nv2a_pb_exec.c) rasterises in software, so the
 * vertex stage has to run in software too: a title drawing 3D geometry hands
 * the GPU object-space positions and a program that turns them into screen
 * space, and without running the program there is nothing to rasterise.
 *
 * This is deliberately free of D3D, Win32 and the executor's state, so it can
 * be unit-tested on its own (tests/nv2a_vsh). The microcode decode follows
 * xemu's hw/xbox/nv2a/pgraph/vsh.c field table, which is the reference the
 * D3D11 translator in src/d3d/d3d8_vsh.c also cites.
 *
 * Program memory is 136 slots of 128 bits; constants are 192 float4. XDK D3D
 * appends a viewport epilogue to every program it builds
 *
 *     mul oPos.xyz, R12, c[58]        ; viewport scale  (XDK c-38)
 *   + rcc R1.x, R12.w
 *     mad oPos.xyz, R12, R1.x, c[59]  ; viewport offset (XDK c-37)
 *
 * so what comes out of oPos is already divided by w and in surface pixels,
 * with the clip-space w left in oPos.w. That is exactly what the rasteriser
 * wants, and why no separate viewport transform appears here.
 */
#ifndef XBOXRECOMP_NV2A_VSH_CPU_H
#define XBOXRECOMP_NV2A_VSH_CPU_H

#include <stdint.h>

#define NV2A_VSH_SLOTS     136
#define NV2A_VSH_CONSTANTS 192
#define NV2A_VSH_INPUTS    16

/* Output registers, by the index the microcode's output address uses. */
enum {
    NV2A_VSH_O_POS  = 0,
    NV2A_VSH_O_D0   = 3,
    NV2A_VSH_O_D1   = 4,
    NV2A_VSH_O_FOG  = 5,
    NV2A_VSH_O_PTS  = 6,
    NV2A_VSH_O_B0   = 7,
    NV2A_VSH_O_B1   = 8,
    NV2A_VSH_O_T0   = 9,      /* T1..T3 follow */
    NV2A_VSH_O_COUNT = 13
};

typedef struct {
    float o[NV2A_VSH_O_COUNT][4];
    int   steps;               /* instructions executed */
    int   ok;                  /* reached a FINAL instruction */
} Nv2aVshOut;

/* Run the program in `prog` (4 dwords per slot) from slot `start` on one
 * vertex. `c` is the constant file, read and possibly written (programs may
 * write constants when the title enables it; the write is honoured only when
 * `const_write` is set, as on hardware with CXT_WRITE_EN). */
void nv2a_vsh_run(const uint32_t prog[NV2A_VSH_SLOTS][4], uint32_t start,
                  float c[NV2A_VSH_CONSTANTS][4], int const_write,
                  const float v[NV2A_VSH_INPUTS][4], Nv2aVshOut *out);

/* One instruction as text, for traces and tests. Returns `buf`. */
char *nv2a_vsh_disasm(const uint32_t insn[4], char *buf, int size);

/* The fixed-function transform as a vertex program, for a batch drawn from
 * vertex arrays in fixed-function mode (nv2a_pb_exec.c, ff_program_*): the
 * position through the composite matrix (c[0..3], context rows CMAT0..3:
 * world-view-projection-viewport, as XDK D3D loads it), divided by w into
 * surface pixels with the clip w kept, as the XDK epilogue leaves oPos; fog
 * from that w; colours and texture coordinates passed through (no lighting,
 * texgen or texture matrices). Each renderer then draws and clips it as any
 * program. Written into prog from slot 0; returns its length in slots. */
uint32_t nv2a_vsh_ff_program(uint32_t prog[][4], uint32_t max_slots);
/* The same with each stage's texture coordinates as the fixed-function unit
 * makes them: texgen[stage][S..Q] (GL enums: 0 the vertex's own, 0x2400 eye
 * linear: the eye-space position (MMAT0, c[8..11]) dotted with the stage's
 * plane (c[0x40 + 8 * stage + component]), 0x2401 object linear: the
 * object-space position dotted with it, 0x8511 the eye-space normal, 0x8512
 * the reflection vector, 0x2402 (S and T only) the sphere map, r.xy /
 * (2 |r + (0, 0, 1)|) + 0.5 of the reflection r), then the texture matrix (c[0x44 + 8 * stage ..]) when
 * texmat_en[stage]; the normal normalised when `normalize`
 * (SET_NORMALIZATION_ENABLE), as xemu's vsh-ff.c. NULL: as above. */
uint32_t nv2a_vsh_ff_program_tex(uint32_t prog[][4], uint32_t max_slots,
                                 const uint32_t texgen[4][4], const uint32_t texmat_en[4],
                                 int normalize);
/* The same with flags: NV2A_FFP_EYE_DIST writes oPts.x, the eye-space
 * position's length (w included, as xemu's d_e), for the point-size formula
 * of SET_POINT_PARAMS (the renderer applies it). */
#define NV2A_FFP_EYE_DIST 1u
uint32_t nv2a_vsh_ff_program_ex(uint32_t prog[][4], uint32_t max_slots,
                                const uint32_t texgen[4][4], const uint32_t texmat_en[4],
                                int normalize, uint32_t flags);

/* Skinning and lighting, as xemu's pgraph/glsl/vsh-ff.c does them.
 *
 * Skinning (SET_SKIN_MODE, 0x0328): the eye-space position and normal are
 * the vertex's through MODELVIEW0..n-1 (c[8 + 8i ..]) and INVERSE_MODELVIEW
 * 0..n-1 (c[12 + 8i ..]) blended by the weights in v1; the "G" modes make
 * the last weight 1 minus the others. The composite (c[0..3]) then takes the
 * eye-space position to the screen: XDK D3D loads it with projection and
 * viewport only while skinning.
 *
 * Lighting (SET_LIGHTING_ENABLE, 0x0314): eight lights, each off, infinite,
 * local or spot (SET_LIGHT_ENABLE_MASK, two bits each), colours from the
 * material or the vertex (SET_COLOR_MATERIAL), the specular sum in oD1 or,
 * without SEPARATE_SPECULAR, added to oD0 (SET_LIGHT_CONTROL). The light
 * colours, positions and factors are not context rows the methods write: the
 * caller lays them out with nv2a_vsh_ff_light_rows at constant row `lrow`
 * (NV2A_FFP_LIGHT_ROWS rows), which the program reads. */
#define NV2A_FFP_LIGHT_ROWS (4 + 9 * 8)
typedef struct {
    const uint32_t (*texgen)[4];   /* NULL: no texgen */
    const uint32_t *texmat_en;     /* NULL: no texture matrices */
    int      normalize;            /* SET_NORMALIZATION_ENABLE */
    uint32_t flags;                /* NV2A_FFP_* */
    uint32_t skin;                 /* SET_SKIN_MODE: 0 off, 1 2G, 2 2, 3 3G, 4 3, 5 4G, 6 4 */
    int      lighting;             /* SET_LIGHTING_ENABLE */
    uint32_t lights;               /* SET_LIGHT_ENABLE_MASK: 0 off 1 infinite 2 local 3 spot */
    uint32_t color_material;       /* SET_COLOR_MATERIAL: emission, ambient, diffuse,
                                    * specular, two bits each from bit 0; 0 material,
                                    * 1 vertex diffuse, 2 vertex specular */
    uint32_t light_ctl;            /* SET_LIGHT_CONTROL: bit 0 separate specular, bit 16 local eye */
    int      specular_enable;      /* SET_SPECULAR_ENABLE */
    uint32_t lrow;                 /* first constant row of the light block */
} Nv2aFfpConfig;
/* The program for cfg; 0 if it does not fit max_slots. */
uint32_t nv2a_vsh_ff_program_cfg(uint32_t prog[][4], uint32_t max_slots,
                                 const Nv2aFfpConfig *cfg);

/* The light state as the methods leave it (xemu pgraph.c keeps the same:
 * ltctxa/ltctxb/ltc1 and the light_* arrays). Colours are what D3D sends,
 * the light's colour already times the material's. */
typedef struct {
    float amb[8][3], dif[8][3], spc[8][3];      /* SET_LIGHT_{AMBIENT,DIFFUSE,SPECULAR}_COLOR */
    float range[8];                             /* SET_LIGHT_LOCAL_RANGE */
    float half[8][3], dir[8][3];                /* SET_LIGHT_INFINITE_HALF_VECTOR / _DIRECTION */
    float falloff[8][3];                        /* SET_LIGHT_SPOT_FALLOFF: L, M, N */
    float spot_dir[8][4];                       /* SET_LIGHT_SPOT_DIRECTION */
    float pos[8][3], atten[8][3];               /* SET_LIGHT_LOCAL_POSITION / _ATTENUATION */
    float scene_amb[3], emission[3], mat_alpha; /* SET_SCENE_AMBIENT_COLOR, SET_MATERIAL_EMISSION/_ALPHA */
    float spec_params[6];                       /* SET_SPECULAR_PARAMS: L, M, N used */
} Nv2aFfpLights;
/* The rows the lit program reads, NV2A_FFP_LIGHT_ROWS of them, into rows:
 * four shared ((0, 1, 10000, 0), the specular factors as (M, 1, N, L), the
 * scene ambient with the material alpha, the material emission), then nine
 * per light: direction (normalised, as xemu does in the shader), half
 * vector, position, attenuation with the range in w, ambient, diffuse,
 * specular, spot direction, spot falloff as (M, 1, N, L). */
void nv2a_vsh_ff_light_rows(const Nv2aFfpLights *l, float rows[][4]);
/* xemu's reset values (pgraph.c): the spot falloffs and specular params
 * (0, -0.494592, 1.494592), the rest zero. */
void nv2a_vsh_ff_lights_reset(Nv2aFfpLights *l);

#endif

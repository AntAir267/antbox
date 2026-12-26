/**
 * NV2A vertex program interpreter -- see nv2a_vsh_cpu.h.
 *
 * Fields come from nv2a_vsh_fields.h, the one copy of xemu's vsh.c table
 * that the shader translators' parser (src/d3d/d3d8_vsh_parse.c) reads too.
 *
 * Semantics worth stating, because each one is a way to be silently wrong:
 *
 *  - MAC and ILU issue together and read the registers as they were before
 *    the instruction; both results are computed before either is written.
 *  - When both units are active, the ILU's temp write goes to R1, not to the
 *    instruction's R field (the XDK epilogue's `+rcc R1.x, R12.w` is that),
 *    and a MAC temp write to R1 is dropped (abaire/nv2a_vsh_cpu #16, from
 *    nxdk_vsh_tests paired_ilu_non_r1_temp_out [verified: their hardware
 *    test]; d3d8_vsh_parse.c the same).
 *  - R12 *is* oPos. The XDK epilogue only produces screen coordinates if a
 *    write to oPos is visible to the next instruction's read of R12.
 *  - Masks are xyzw = bits 3..0.
 *
 * The loop is shaped after upstream's nv2a_vsh_interp.c (sp00nznet/xboxrecomp
 * 5dc1e34): each source is read as a vec4 value, swizzled straight from its
 * swizzle byte, and the MAC and ILU units are small functions returning
 * their result. It runs once per vertex for every 3D batch the CPU path
 * draws, so its shape is its speed. The arithmetic is the hardware's, from
 * nv2a_vsh_alu.h (zero times anything is +0, denormals flush, overflow
 * saturates, sign-magnitude MIN/MAX), checked bit for bit against results
 * measured on a real Xbox by tests/nv2a_vsh (nv2a-vsh-hw).
 */
#include "nv2a_vsh_cpu.h"
#include "nv2a_vsh_fields.h"
#include "nv2a_vsh_alu.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

enum {
    MAC_NOP = NV2A_MAC_NOP, MAC_MOV = NV2A_MAC_MOV, MAC_MUL = NV2A_MAC_MUL,
    MAC_ADD = NV2A_MAC_ADD, MAC_MAD = NV2A_MAC_MAD, MAC_DP3 = NV2A_MAC_DP3,
    MAC_DPH = NV2A_MAC_DPH, MAC_DP4 = NV2A_MAC_DP4, MAC_DST = NV2A_MAC_DST,
    MAC_MIN = NV2A_MAC_MIN, MAC_MAX = NV2A_MAC_MAX, MAC_SLT = NV2A_MAC_SLT,
    MAC_SGE = NV2A_MAC_SGE, MAC_ARL = NV2A_MAC_ARL
};
enum { ILU_RCP = NV2A_ILU_RCP, ILU_RCC = NV2A_ILU_RCC, ILU_RSQ = NV2A_ILU_RSQ, ILU_EXP = NV2A_ILU_EXP };

typedef struct { float v[4]; } vec4;

static const float k_zero[4] = { 0, 0, 0, 0 };

/* Source `which` of instruction w. r[12] is oPos. */
static inline vec4 read_src(const uint32_t *w, int which,
                            const float (*r)[4],
                            const float c[NV2A_VSH_CONSTANTS][4],
                            const float v[NV2A_VSH_INPUTS][4], int a0)
{
    struct nv2a_vsh_src s;
    const float *p = k_zero;
    vec4 o;

    nv2a_vsh_src_decode(w, which, &s);
    if (s.mux == NV2A_VSH_MUX_R) {
        if (s.reg <= 12)
            p = r[s.reg];
    } else if (s.mux == NV2A_VSH_MUX_V) {
        p = v[NV2A_VSH_INPUT(w)];
    } else if (s.mux == NV2A_VSH_MUX_C) {
        int idx = (int)NV2A_VSH_CONST(w);
        if (NV2A_VSH_A0X(w))
            idx += a0;
        if (idx >= 0 && idx < NV2A_VSH_CONSTANTS)
            p = c[idx];
    }
    o.v[0] = p[NV2A_VSH_SWZ(s.swz, 0)];
    o.v[1] = p[NV2A_VSH_SWZ(s.swz, 1)];
    o.v[2] = p[NV2A_VSH_SWZ(s.swz, 2)];
    o.v[3] = p[NV2A_VSH_SWZ(s.swz, 3)];
    if (s.neg) {
        o.v[0] = -o.v[0]; o.v[1] = -o.v[1];
        o.v[2] = -o.v[2]; o.v[3] = -o.v[3];
    }
    return o;
}

/* The MAC unit's result for op (ARL, NOP: none, *wr stays 0). */
static inline vec4 run_mac(uint32_t op, const vec4 *a, const vec4 *b,
                           const vec4 *c, int *wr)
{
    vec4 r = *a;                        /* NOP, ARL: unwritten */
    *wr = nv2a_vsh_alu_mac(op, a->v, b->v, c->v, r.v);
    return r;
}

/* The ILU unit's result for op, from source C (NOP: none, *wr stays 0). */
static inline vec4 run_ilu(uint32_t op, const vec4 *cc, int *wr)
{
    vec4 r = *cc;
    *wr = nv2a_vsh_alu_ilu(op, cc->v, r.v);
    return r;
}

static inline void write_masked(float *d, const vec4 *s, uint32_t mask)
{
    if (mask & 8) d[0] = s->v[0];
    if (mask & 4) d[1] = s->v[1];
    if (mask & 2) d[2] = s->v[2];
    if (mask & 1) d[3] = s->v[3];
}

/* Unit result `res` to its output register (orb) or constant. */
static inline void write_out(float (*o)[4], float c[NV2A_VSH_CONSTANTS][4],
                             int const_write, const uint32_t *w, const vec4 *res)
{
    uint32_t addr = NV2A_VSH_O_ADDR(w), mask = NV2A_VSH_O_MASK(w);
    if (NV2A_VSH_ORB(w)) {
        if (addr < NV2A_VSH_O_COUNT)
            write_masked(o[addr], res, mask);
        /* Any masked write to oFog puts the result's x in oFog.x, which
         * the fog unit reads [verified: hw_goldens Fog_coord_vec4; xemu
         * glsl/vsh-prog.c fog_mask_str]; d3d8_vsh_glsl.c the same. */
        if (addr == NV2A_VSH_O_FOG && mask)
            o[addr][0] = res->v[0];
    } else if (const_write && addr < NV2A_VSH_CONSTANTS) {
        write_masked(c[addr], res, mask);
    }
}

/* One instruction: both units read, then both write. regs: R0..R11, then the
 * outputs (R12 is o[0], oPos). */
static inline void run_slot(const uint32_t *w, float (*regs)[4],
                            float c[NV2A_VSH_CONSTANTS][4], int const_write,
                            const float v[NV2A_VSH_INPUTS][4], int *a0)
{
    float (*o)[4] = &regs[12];
    uint32_t mac = NV2A_VSH_MAC(w), ilu = NV2A_VSH_ILU(w);
    const float (*rr)[4] = (const float (*)[4])regs;
    const float (*cr)[4] = (const float (*)[4])c;
    vec4 a = read_src(w, 0, rr, cr, v, *a0);
    vec4 b = read_src(w, 1, rr, cr, v, *a0);
    vec4 cc = read_src(w, 2, rr, cr, v, *a0);
    vec4 mr, ir;
    int mac_wr = 0, ilu_wr = 0;

    mr = run_mac(mac, &a, &b, &cc, &mac_wr);
    ir = run_ilu(ilu, &cc, &ilu_wr);

    /* Writes, after every read. */
    if (mac == MAC_ARL)
        *a0 = nv2a_vsh_arl(a.v[0]);
    if (mac_wr) {
        uint32_t r = NV2A_VSH_OUT_R(w), mask = NV2A_VSH_MAC_MASK(w);
        if (mask && r <= 12 && !(r == 1 && ilu != NV2A_ILU_NOP))
            write_masked(regs[r], &mr, mask);
        if (NV2A_VSH_O_MUX(w) == 0 && NV2A_VSH_O_MASK(w))
            write_out(o, c, const_write, w, &mr);
    }
    if (ilu_wr) {
        uint32_t r = mac != MAC_NOP ? 1 : NV2A_VSH_OUT_R(w);
        uint32_t mask = NV2A_VSH_ILU_MASK(w);
        if (mask && r <= 12)
            write_masked(regs[r], &ir, mask);
        if (NV2A_VSH_O_MUX(w) == 1 && NV2A_VSH_O_MASK(w))
            write_out(o, c, const_write, w, &ir);
    }
}

void nv2a_vsh_run(const uint32_t prog[NV2A_VSH_SLOTS][4], uint32_t start,
                  float c[NV2A_VSH_CONSTANTS][4], int const_write,
                  const float v[NV2A_VSH_INPUTS][4], Nv2aVshOut *out)
{
    nv2a_vsh_run_fog(prog, start, c, const_write, v, NULL, out);
}

void nv2a_vsh_run_fog(const uint32_t prog[NV2A_VSH_SLOTS][4], uint32_t start,
                      float c[NV2A_VSH_CONSTANTS][4], int const_write,
                      const float v[NV2A_VSH_INPUTS][4], const float fog_in[4],
                      Nv2aVshOut *out)
{
    /* R0..R11, then R12, which is o[0] (oPos): the temps live right before
     * the outputs so a temp index of 12 lands on oPos. */
    float regs[12 + NV2A_VSH_O_COUNT][4];
    float (*o)[4] = &regs[12];
    uint32_t pc;
    int a0 = 0, i, steps = 0;

    memset(regs, 0, 12 * sizeof regs[0]);
    for (i = 0; i < NV2A_VSH_O_COUNT; i++) {
        o[i][0] = o[i][1] = o[i][2] = 0.0f;
        o[i][3] = 1.0f;
    }
    /* oFog as the previous program left it (nv2a_vsh_cpu.h) */
    if (fog_in)
        memcpy(o[NV2A_VSH_O_FOG], fog_in, sizeof o[NV2A_VSH_O_FOG]);
    out->ok = 0;

    for (pc = start; pc < NV2A_VSH_SLOTS; pc++) {
        const uint32_t *w = prog[pc];

        steps++;
        run_slot(w, regs, c, const_write, v, &a0);
        if (NV2A_VSH_FINAL(w)) {
            out->ok = 1;
            break;
        }
    }
    memcpy(out->o, o, sizeof out->o);
    out->steps = steps;
}

int nv2a_vsh_fog_slice(const uint32_t prog[NV2A_VSH_SLOTS][4], uint32_t start,
                       uint8_t slot[NV2A_VSH_SLOTS])
{
    /* The sources each MAC op computes with: bit 0 A, 1 B, 2 C. */
    static const uint8_t mac_src[16] = {
        0, 1, 3, 5, 7, 3, 3, 3, 3, 3, 3, 3, 3, 1, 7, 7
    };
    uint32_t end, pc, live = 0;         /* live: R0..R12 whole, bit 13 a0 */
    int n = 0, k;

    for (end = start; end < NV2A_VSH_SLOTS && !NV2A_VSH_FINAL(prog[end]); end++)
        ;
    if (end >= NV2A_VSH_SLOTS)
        return -1;
    for (pc = end + 1; pc-- > start; ) {
        const uint32_t *w = prog[pc];
        uint32_t mac = NV2A_VSH_MAC(w), ilu = NV2A_VSH_ILU(w), r, mask, src = 0, kill = 0;
        int out = NV2A_VSH_ORB(w) && NV2A_VSH_O_MASK(w), need_m = 0, need_i = 0;
        uint32_t oa = NV2A_VSH_O_ADDR(w);

        if (mac == MAC_ARL) {
            need_m = (live >> 13) & 1u;
            kill |= 1u << 13;
        } else if (mac != MAC_NOP) {
            r = NV2A_VSH_OUT_R(w);
            mask = NV2A_VSH_MAC_MASK(w);
            if (mask && r <= 12 && !(r == 1 && ilu != NV2A_ILU_NOP)) {
                need_m |= (live >> r) & 1u;
                kill |= mask == 0xFu ? 1u << r : 0u;
            }
            if (out && NV2A_VSH_O_MUX(w) == 0)
                need_m |= oa == NV2A_VSH_O_FOG || (oa == 0 && (live >> 12 & 1u));
        }
        if (ilu != NV2A_ILU_NOP) {
            r = mac != MAC_NOP ? 1 : NV2A_VSH_OUT_R(w);
            mask = NV2A_VSH_ILU_MASK(w);
            if (mask && r <= 12) {
                need_i |= (live >> r) & 1u;
                kill |= mask == 0xFu ? 1u << r : 0u;
            }
            if (out && NV2A_VSH_O_MUX(w) == 1)
                need_i |= oa == NV2A_VSH_O_FOG || (oa == 0 && (live >> 12 & 1u));
        }
        if (!need_m && !need_i)
            continue;
        /* mac 14 and 15 write nothing (nv2a_vsh_alu_mac): nothing killed. */
        if (mac <= MAC_ARL)
            live &= ~kill;
        if (need_m)
            src |= mac_src[mac];
        if (need_i)
            src |= 4u;
        for (k = 0; k < 3; k++) {
            struct nv2a_vsh_src s;
            if (!(src >> k & 1u))
                continue;
            nv2a_vsh_src_decode(w, k, &s);
            if (s.mux == NV2A_VSH_MUX_R && s.reg <= 12)
                live |= 1u << s.reg;
            else if (s.mux == NV2A_VSH_MUX_C && NV2A_VSH_A0X(w))
                live |= 1u << 13;
        }
        slot[n++] = (uint8_t)pc;
    }
    for (k = 0; k < n / 2; k++) {       /* found last first; run first first */
        uint8_t t = slot[k];
        slot[k] = slot[n - 1 - k];
        slot[n - 1 - k] = t;
    }
    return n;
}

int nv2a_vsh_fog_slice_at(struct nv2a_vsh_fog_slices *s, const uint32_t prog[NV2A_VSH_SLOTS][4],
                          uint32_t start, const uint8_t **slot)
{
    if (s->at[start].gen != s->gen) {
        s->at[start].n = nv2a_vsh_fog_slice(prog, start, s->at[start].slot);
        s->at[start].gen = s->gen;
    }
    *slot = s->at[start].slot;
    return s->at[start].n;
}

void nv2a_vsh_run_fog_slice(const uint32_t prog[NV2A_VSH_SLOTS][4], const uint8_t *slot, int n,
                            float c[NV2A_VSH_CONSTANTS][4],
                            const float v[NV2A_VSH_INPUTS][4], float fog[4])
{
    float regs[12 + NV2A_VSH_O_COUNT][4];
    int a0 = 0, i;

    memset(regs, 0, sizeof regs);
    for (i = 12; i < 12 + NV2A_VSH_O_COUNT; i++)
        regs[i][3] = 1.0f;
    memcpy(regs[12 + NV2A_VSH_O_FOG], fog, 4 * sizeof(float));
    for (i = 0; i < n; i++)
        run_slot(prog[slot[i]], regs, c, 0, v, &a0);
    memcpy(fog, regs[12 + NV2A_VSH_O_FOG], 4 * sizeof(float));
}

/* ---- disassembly ------------------------------------------------------ */

static const char *const MAC_NAMES[16] = {
    "nop", "mov", "mul", "add", "mad", "dp3", "dph", "dp4",
    "dst", "min", "max", "slt", "sge", "arl", "mac?", "mac?"
};
static const char *const ILU_NAMES[8] = {
    "nop", "mov", "rcp", "rcc", "rsq", "exp", "log", "lit"
};
static const char *const OUT_NAMES[16] = {
    "oPos", "o1?", "o2?", "oD0", "oD1", "oFog", "oPts", "oB0", "oB1",
    "oT0", "oT1", "oT2", "oT3", "o13?", "o14?", "o15?"
};

static int put_mask(char *b, int n, int size, uint32_t m)
{
    if (m == 0xF)
        return n;
    return n + snprintf(b + n, size > n ? (size_t)(size - n) : 0, ".%s%s%s%s",
                        (m & 8) ? "x" : "", (m & 4) ? "y" : "",
                        (m & 2) ? "z" : "", (m & 1) ? "w" : "");
}

static int put_src(char *b, int n, int size, const uint32_t *w, int which)
{
    static const char xyzw[] = "xyzw";
    struct nv2a_vsh_src s;
    char swz[6] = { 0 };
    uint32_t c[4];
    int k;

    nv2a_vsh_src_decode(w, which, &s);
    for (k = 0; k < 4; k++) c[k] = NV2A_VSH_SWZ(s.swz, k);
    if (c[0] == 0 && c[1] == 1 && c[2] == 2 && c[3] == 3)
        swz[0] = 0;
    else if (c[0] == c[1] && c[1] == c[2] && c[2] == c[3]) {
        swz[0] = '.'; swz[1] = xyzw[c[0]];
    } else {
        swz[0] = '.';
        for (k = 0; k < 4; k++) swz[1 + k] = xyzw[c[k]];
    }
#define ROOM (size > n ? (size_t)(size - n) : 0)
    switch (s.mux) {
    case NV2A_VSH_MUX_R: n += snprintf(b + n, ROOM, ", %sR%d%s", s.neg ? "-" : "", (int)s.reg, swz); break;
    case NV2A_VSH_MUX_V: n += snprintf(b + n, ROOM, ", %sv%u%s", s.neg ? "-" : "", NV2A_VSH_INPUT(w), swz); break;
    case NV2A_VSH_MUX_C:
        n += snprintf(b + n, ROOM, ", %sc[%s%u]%s", s.neg ? "-" : "",
                      NV2A_VSH_A0X(w) ? "a0+" : "", NV2A_VSH_CONST(w), swz);
        break;
    default: n += snprintf(b + n, ROOM, ", ?"); break;
    }
    return n;
}

char *nv2a_vsh_disasm(const uint32_t w[4], char *b, int size)
{
    uint32_t mac = NV2A_VSH_MAC(w), ilu = NV2A_VSH_ILU(w);
    uint32_t out_r = NV2A_VSH_OUT_R(w);
    uint32_t mac_mask = NV2A_VSH_MAC_MASK(w), ilu_mask = NV2A_VSH_ILU_MASK(w);
    uint32_t o_mask = NV2A_VSH_O_MASK(w), orb = NV2A_VSH_ORB(w);
    uint32_t addr = NV2A_VSH_O_ADDR(w), omux = NV2A_VSH_O_MUX(w);
    int n = 0;

    b[0] = 0;
    if (mac) {
        n += snprintf(b + n, ROOM, "%s ", MAC_NAMES[mac]);
        if (mac_mask) {
            n += snprintf(b + n, ROOM, "R%u", out_r);
            n = put_mask(b, n, size, mac_mask);
        }
        if (omux == 0 && o_mask) {
            n += snprintf(b + n, ROOM, "%s", mac_mask ? "+" : "");
            if (orb) n += snprintf(b + n, ROOM, "%s", OUT_NAMES[addr & 15]);
            else     n += snprintf(b + n, ROOM, "c[%u]", addr);
            n = put_mask(b, n, size, o_mask);
        }
        if (mac == MAC_ARL) n += snprintf(b + n, ROOM, "a0");
        if (mac != MAC_NOP) n = put_src(b, n, size, w, 0);
        if (mac == MAC_MUL || mac == MAC_MAD || (mac >= MAC_DP3 && mac <= MAC_SGE))
            n = put_src(b, n, size, w, 1);
        if (mac == MAC_ADD || mac == MAC_MAD)
            n = put_src(b, n, size, w, 2);
    }
    if (ilu) {
        n += snprintf(b + n, ROOM, "%s%s ", mac ? " + " : "", ILU_NAMES[ilu]);
        if (ilu_mask) {
            n += snprintf(b + n, ROOM, "R%u", mac ? 1u : out_r);
            n = put_mask(b, n, size, ilu_mask);
        }
        if (omux == 1 && o_mask) {
            n += snprintf(b + n, ROOM, "%s", ilu_mask ? "+" : "");
            if (orb) n += snprintf(b + n, ROOM, "%s", OUT_NAMES[addr & 15]);
            else     n += snprintf(b + n, ROOM, "c[%u]", addr);
            n = put_mask(b, n, size, o_mask);
        }
        n = put_src(b, n, size, w, 2);
    }
    if (!mac && !ilu)
        n += snprintf(b + n, ROOM, "nop");
    if (NV2A_VSH_FINAL(w))
        n += snprintf(b + n, ROOM, "  ; final");
#undef ROOM
    return b;
}

/* ---- the fixed-function transform as a program (nv2a_vsh_ff_program) -- */

static void ffp_put(uint32_t *w, int word, int shift, int bits, uint32_t v)
{
    w[word] &= ~(((1u << bits) - 1u) << shift);
    w[word] |= (v & ((1u << bits) - 1u)) << shift;
}

/* Source `which` (0 A, 1 B, 2 C): mux (NV2A_VSH_MUX_*), register, swizzle
 * byte (x in its top two bits). Inputs and constants use the instruction's
 * one V and CONST field. */
static void ffp_src(uint32_t *w, int which, uint32_t mux, uint32_t reg, uint32_t swz)
{
    if (which == 0) {
        ffp_put(w, 1, 0, 8, swz); ffp_put(w, 2, 26, 2, mux);
        if (mux == NV2A_VSH_MUX_R) ffp_put(w, 2, 28, 4, reg);
    } else if (which == 1) {
        ffp_put(w, 2, 17, 8, swz); ffp_put(w, 2, 11, 2, mux);
        if (mux == NV2A_VSH_MUX_R) ffp_put(w, 2, 13, 4, reg);
    } else {
        ffp_put(w, 2, 2, 8, swz); ffp_put(w, 3, 28, 2, mux);
        if (mux == NV2A_VSH_MUX_R) { ffp_put(w, 2, 0, 2, reg >> 2); ffp_put(w, 3, 30, 2, reg & 3u); }
    }
    if (mux == NV2A_VSH_MUX_V) ffp_put(w, 1, 9, 4, reg);
    if (mux == NV2A_VSH_MUX_C) ffp_put(w, 1, 13, 8, reg);
}

/* Source `which` negated (the NEG bit of A, B or C). */
static void ffp_neg(uint32_t *w, int which)
{
    if (which == 0) ffp_put(w, 1, 8, 1, 1);
    else if (which == 1) ffp_put(w, 2, 25, 1, 1);
    else ffp_put(w, 2, 10, 1, 1);
}

/* MAC op into output register addr under mask (xyzw = bits 3..0). */
static void ffp_mac_out(uint32_t *w, uint32_t op, uint32_t addr, uint32_t mask)
{
    ffp_put(w, 1, 21, 4, op);
    ffp_put(w, 3, 12, 4, mask); ffp_put(w, 3, 11, 1, 1);
    ffp_put(w, 3, 3, 8, addr);  ffp_put(w, 3, 2, 1, 0);
}

uint32_t nv2a_vsh_ff_program(uint32_t prog[][4], uint32_t max_slots)
{
    return nv2a_vsh_ff_program_tex(prog, max_slots, NULL, NULL, 0);
}

/* MAC op into temp register r under mask. */
static void ffp_mac_temp(uint32_t *w, uint32_t op, uint32_t r, uint32_t mask)
{
    ffp_put(w, 1, 21, 4, op);
    ffp_put(w, 3, 24, 4, mask); ffp_put(w, 3, 20, 4, r);
}

uint32_t nv2a_vsh_ff_program_tex(uint32_t prog[][4], uint32_t max_slots,
                                 const uint32_t texgen[4][4], const uint32_t texmat_en[4],
                                 int normalize)
{
    return nv2a_vsh_ff_program_ex(prog, max_slots, texgen, texmat_en, normalize, 0);
}


uint32_t nv2a_vsh_ff_program_ex(uint32_t prog[][4], uint32_t max_slots,
                                const uint32_t texgen[4][4], const uint32_t texmat_en[4],
                                int normalize, uint32_t flags)
{
    Nv2aFfpConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.texgen = texgen;
    cfg.texmat_en = texmat_en;
    cfg.normalize = normalize;
    cfg.flags = flags;
    return nv2a_vsh_ff_program_cfg(prog, max_slots, &cfg);
}

/* An emitter: one instruction per call, built from a source list. Every
 * source of one instruction shares the instruction's one V and one CONST
 * field, so two different inputs or constants in one instruction are a
 * builder bug: `bad` is set and the program refused rather than run with
 * the wrong operand. */
typedef struct { uint8_t mux, reg, swz, neg; } FfpSrc;
typedef struct {
    uint32_t (*p)[4];
    uint32_t n, max;
    int      over, bad;
} Ffp;

#define SW(a, b, c, d) ((uint8_t)(((a) << 6) | ((b) << 4) | ((c) << 2) | (d)))
#define XYZW SW(0, 1, 2, 3)
static FfpSrc fR(uint32_t r, uint8_t swz) { FfpSrc s = { NV2A_VSH_MUX_R, (uint8_t)r, swz, 0 }; return s; }
static FfpSrc fV(uint32_t v, uint8_t swz) { FfpSrc s = { NV2A_VSH_MUX_V, (uint8_t)v, swz, 0 }; return s; }
static FfpSrc fC(uint32_t c, uint8_t swz) { FfpSrc s = { NV2A_VSH_MUX_C, (uint8_t)c, swz, 0 }; return s; }
static FfpSrc fneg(FfpSrc s) { s.neg = 1; return s; }
static const FfpSrc f0 = { 0, 0, 0, 0 };
/* One component broadcast */
static uint8_t S1(int c) { return SW(c, c, c, c); }

static uint32_t *ffp_next(Ffp *f)
{
    static uint32_t sink[4];
    if (f->n >= f->max) {
        f->over = 1;
        memset(sink, 0, sizeof sink);
        return sink;
    }
    memset(f->p[f->n], 0, sizeof f->p[0]);
    return f->p[f->n++];
}

static void ffp_srcs(Ffp *f, uint32_t *w, FfpSrc a, FfpSrc b, FfpSrc c)
{
    const FfpSrc *s[3] = { &a, &b, &c };
    int v = -1, k = -1, i;
    for (i = 0; i < 3; i++) {
        if (!s[i]->mux)
            continue;
        if (s[i]->mux == NV2A_VSH_MUX_V) {
            if (v >= 0 && v != s[i]->reg) f->bad = 1;
            v = s[i]->reg;
        }
        if (s[i]->mux == NV2A_VSH_MUX_C) {
            if (k >= 0 && k != s[i]->reg) f->bad = 1;
            k = s[i]->reg;
        }
        ffp_src(w, i, s[i]->mux, s[i]->reg, s[i]->swz);
        if (s[i]->neg)
            ffp_neg(w, i);
    }
}

/* MAC op into temp r under mask: A, B, C as the op reads them (MOV A; MUL
 * A B; ADD A C; MAD A B C; DP*, MIN, MAX, SLT, SGE A B). */
static void e_mac(Ffp *f, uint32_t op, uint32_t r, uint32_t mask, FfpSrc a, FfpSrc b, FfpSrc c)
{
    uint32_t *w = ffp_next(f);
    ffp_mac_temp(w, op, r, mask);
    ffp_srcs(f, w, a, b, c);
}

/* MAC op into output register addr under mask. */
static void e_out(Ffp *f, uint32_t op, uint32_t addr, uint32_t mask, FfpSrc a, FfpSrc b, FfpSrc c)
{
    uint32_t *w = ffp_next(f);
    ffp_mac_out(w, op, addr, mask);
    ffp_srcs(f, w, a, b, c);
}

/* ILU op on source C into temp r under mask, alone. */
static void e_ilu(Ffp *f, uint32_t op, uint32_t r, uint32_t mask, FfpSrc c)
{
    uint32_t *w = ffp_next(f);
    ffp_put(w, 1, 25, 3, op);
    ffp_put(w, 3, 16, 4, mask); ffp_put(w, 3, 20, 4, r);
    ffp_srcs(f, w, f0, f0, c);
}

/* A MAC op into temp r (A, B) paired with an ILU op on C, whose result
 * goes to R1 under ilu_mask: both units issue together and read the
 * registers as they were (nv2a_vsh_run). */
static void e_pair(Ffp *f, uint32_t op, uint32_t r, uint32_t mask, FfpSrc a, FfpSrc b,
                   uint32_t iop, uint32_t ilu_mask, FfpSrc c)
{
    uint32_t *w = ffp_next(f);
    ffp_mac_temp(w, op, r, mask);
    ffp_put(w, 1, 25, 3, iop);
    ffp_put(w, 3, 16, 4, ilu_mask);
    ffp_srcs(f, w, a, b, c);
}

/* Material source (SET_COLOR_MATERIAL, two bits): the vertex input it
 * names, 3 for diffuse (v3), 4 for specular (v4), or 0 for the material
 * (xemu MATERIAL_COLOR_SRC_*; 3, which names nothing, taken as the
 * material [guess]). */
static uint32_t cm_src(uint32_t cm, int shift)
{
    uint32_t s = (cm >> shift) & 3u;
    return s == 1 ? 3u : s == 2 ? 4u : 0u;
}

/* The lighting of xemu's pgraph/glsl/vsh-ff.c, into R4 (oD0) and R5 (oD1).
 * In: R6 the eye-space position, R7 the eye-space normal. Scratch: R0, R2,
 * R3, R8..R11 (texgen runs after and makes its own). Constant rows from
 * lrow as nv2a_vsh_ff_light_rows lays them out. back: the back side into
 * oB0/oB1 (two-sided lighting, Nv2aFfpConfig): the normal negated, the back
 * rows (nv2a_vsh_ff_back_row) and SET_COLOR_MATERIAL's back fields. Returns
 * 0 when a light's back rows have no room. */
static int ffp_lighting(Ffp *f, const Nv2aFfpConfig *cfg, int back)
{
    enum { MASK_X = 8, MASK_Y = 4, MASK_Z = 2, MASK_W = 1, MASK_XYZ = 0xE };
    const uint32_t K = cfg->lrow, BK = K + NV2A_FFP_LIGHT_ROWS;
    const uint32_t SPEC = back ? BK : K + 1, SCENE = back ? BK + 1 : K + 2;
    const uint32_t EMI = back ? BK + 2 : K + 3;
    const uint32_t EYEP = 0x38;                       /* NV_IGRAPH_XF_XFCTX_EYEP */
    const uint32_t OD0 = back ? NV2A_VSH_O_B0 : NV2A_VSH_O_D0;
    const uint32_t OD1 = back ? NV2A_VSH_O_B1 : NV2A_VSH_O_D1;
    const FfpSrc N = back ? fneg(fR(7, XYZW)) : fR(7, XYZW);
    uint32_t cm = back ? cfg->color_material >> 8 : cfg->color_material;
    uint32_t emi = cm_src(cm, 0), amb = cm_src(cm, 2), dif = cm_src(cm, 4), spc = cm_src(cm, 6);
    int local_eye = (cfg->light_ctl >> 16) & 1, any_local = 0, i;

    for (i = 0; i < 8; i++)
        if (((cfg->lights >> (2 * i)) & 3u) >= 2u)
            any_local = 1;

    /* oD0 to start: the scene ambient, or what xemu rebuilds it from when
     * both emission and ambient come from the vertex, plus the vertex colour
     * that one of them names times the material emission (xemu's
     * use_scene_ambient); its alpha the material's or the vertex's. */
    if (emi == 0 || amb == 0) {
        uint32_t added = emi ? emi : amb;
        e_mac(f, MAC_MOV, 4, 0xF, fC(SCENE, XYZW), f0, f0);
        if (added)
            e_mac(f, MAC_MAD, 4, MASK_XYZ, fV(added, XYZW), fC(EMI, XYZW), fR(4, XYZW));
        if (dif)
            e_mac(f, MAC_MOV, 4, MASK_W, fV(dif, XYZW), f0, f0);
    } else {
        e_mac(f, MAC_MUL, 4, MASK_XYZ, fV(amb, XYZW), fC(EMI, XYZW), f0);
        e_mac(f, MAC_ADD, 4, MASK_XYZ, fR(4, XYZW), f0, fV(emi, XYZW));
        if (dif)
            e_mac(f, MAC_MOV, 4, MASK_W, fV(dif, XYZW), f0, f0);
        else
            e_mac(f, MAC_MOV, 4, MASK_W, fC(SCENE, XYZW), f0, f0);
    }
    /* oD1 to start: (0, 0, 0, specular.a) */
    e_mac(f, MAC_MUL, 5, 0xF, fV(4, XYZW), fC(K, SW(0, 0, 0, 1)), f0);

    if (any_local || local_eye) {                    /* R0: tPosition.xyz / w */
        e_ilu(f, ILU_RCP, 1, MASK_X, fR(6, S1(3)));
        e_mac(f, MAC_MUL, 0, MASK_XYZ, fR(6, XYZW), fR(1, S1(0)), f0);
    }
    if (local_eye) {                                 /* R3: VPeye */
        e_ilu(f, ILU_RCP, 1, MASK_X, fC(EYEP, S1(3)));
        e_mac(f, MAC_MAD, 3, MASK_XYZ, fC(EYEP, XYZW), fR(1, S1(0)), fneg(fR(0, XYZW)));
        e_mac(f, MAC_DP3, 8, MASK_X, fR(3, XYZW), fR(3, XYZW), f0);
        e_ilu(f, ILU_RSQ, 1, MASK_X, fR(8, S1(0)));
        e_mac(f, MAC_MUL, 3, MASK_XYZ, fR(3, XYZW), fR(1, S1(0)), f0);
    }

    for (i = 0; i < 8; i++) {
        uint32_t type = (cfg->lights >> (2 * i)) & 3u;
        uint32_t L = K + 4 + 9 * (uint32_t)i;
        uint32_t DIR = L, HALF = L + 1, POS = L + 2, ATT = L + 3;
        uint32_t AMB = L + 4, DIF = L + 5, SPC = L + 6, SPOT = L + 7, FALL = L + 8;
        int local = type >= 2;
        if (!type)
            continue;
        if (back) {
            int r = nv2a_vsh_ff_back_row(cfg->lights, i);
            if (r < 0)
                return 0;
            AMB = K + (uint32_t)r;
            DIF = AMB + 1;
            SPC = AMB + 2;
        }
        /* R8.x n.VP, R8.y n.H (both before the clamp); R10.x the
         * attenuation (local lights only; infinite ones have 1) */
        if (!local) {
            e_mac(f, MAC_DP3, 8, MASK_X, N, fC(DIR, XYZW), f0);
            if (local_eye) {                          /* H = normalize(dir + VPeye) */
                e_mac(f, MAC_ADD, 9, MASK_XYZ, fC(DIR, XYZW), f0, fR(3, XYZW));
                e_mac(f, MAC_DP3, 10, MASK_X, fR(9, XYZW), fR(9, XYZW), f0);
                e_ilu(f, ILU_RSQ, 1, MASK_X, fR(10, S1(0)));
                e_mac(f, MAC_MUL, 9, MASK_XYZ, fR(9, XYZW), fR(1, S1(0)), f0);
                e_mac(f, MAC_DP3, 8, MASK_Y, N, fR(9, XYZW), f0);
            } else {                                  /* the half vector D3D sent */
                e_mac(f, MAC_DP3, 8, MASK_Y, N, fC(HALF, XYZW), f0);
            }
        } else {
            /* R9: VP, normalised; R10.y d; attenuation 1 / (a0 + a1 d +
             * a2 d^2), 0 beyond the range (xemu: d <= range, else the
             * light adds nothing at all, ambient included). */
            e_mac(f, MAC_ADD, 9, MASK_XYZ, fC(POS, XYZW), f0, fneg(fR(0, XYZW)));
            e_mac(f, MAC_DP3, 10, MASK_X, fR(9, XYZW), fR(9, XYZW), f0);
            e_ilu(f, ILU_RSQ, 1, MASK_X, fR(10, S1(0)));
            e_mac(f, MAC_MUL, 9, MASK_XYZ, fR(9, XYZW), fR(1, S1(0)), f0);
            e_mac(f, MAC_MUL, 10, MASK_Y, fR(10, S1(0)), fR(1, S1(0)), f0);
            e_mac(f, MAC_MAD, 10, MASK_Z, fR(10, S1(1)), fC(ATT, S1(2)), fC(ATT, S1(1)));
            e_mac(f, MAC_MAD, 10, MASK_Z, fR(10, S1(2)), fR(10, S1(1)), fC(ATT, S1(0)));
            e_pair(f, MAC_SGE, 10, MASK_W, fC(ATT, S1(3)), fR(10, S1(1)),
                   ILU_RCP, MASK_X, fR(10, S1(2)));
            e_mac(f, MAC_MUL, 10, MASK_X, fR(1, S1(0)), fR(10, S1(3)), f0);
            e_mac(f, MAC_DP3, 8, MASK_X, N, fR(9, XYZW), f0);
            if (local_eye) {                          /* H = normalize(VP + VPeye) */
                e_mac(f, MAC_ADD, 11, MASK_XYZ, fR(9, XYZW), f0, fR(3, XYZW));
                e_mac(f, MAC_DP3, 2, MASK_X, fR(11, XYZW), fR(11, XYZW), f0);
                e_ilu(f, ILU_RSQ, 1, MASK_X, fR(2, S1(0)));
                e_mac(f, MAC_MUL, 11, MASK_XYZ, fR(11, XYZW), fR(1, S1(0)), f0);
                e_mac(f, MAC_DP3, 8, MASK_Y, N, fR(11, XYZW), f0);
            } else {                                  /* xemu: normalize(VP + 0) */
                e_mac(f, MAC_DP3, 8, MASK_Y, N, fR(9, XYZW), f0);
            }
            if (type == 3) {
                /* The spot factor (xemu, after US6417851B1): s = spot.xyz
                 * . VP + spot.w; 0 when s <= 0, 1 when s >= 1, between
                 * them clamp((s + L) / (M s + N), 0, 1) while s + L > 0
                 * (a zero denominator 1, a negative one 0). R2.x s, R2.z
                 * the denominator, R2.w the numerator. */
                e_mac(f, MAC_DPH, 2, MASK_X, fR(9, XYZW), fC(SPOT, XYZW), f0);
                e_mac(f, MAC_MAD, 2, MASK_Z | MASK_W, fR(2, S1(0)),
                      fC(FALL, SW(0, 1, 0, 1)), fC(FALL, SW(2, 3, 2, 3)));
                e_pair(f, MAC_SLT, 11, MASK_X | MASK_W, fC(K, S1(0)), fR(2, XYZW),
                       ILU_RCP, MASK_X, fR(2, S1(2)));
                e_mac(f, MAC_MUL, 2, MASK_Z, fR(2, S1(3)), fR(1, S1(0)), f0);
                e_mac(f, MAC_MAX, 2, MASK_Z, fR(2, XYZW), fC(K, S1(0)), f0);
                e_mac(f, MAC_MIN, 2, MASK_Z, fR(2, XYZW), fC(K, S1(1)), f0);
                e_mac(f, MAC_MUL, 2, MASK_Z, fR(2, XYZW), fR(11, S1(3)), f0);
                e_mac(f, MAC_SGE, 11, MASK_Y, fR(2, S1(0)), fC(K, S1(1)), f0);
                e_mac(f, MAC_MAX, 2, MASK_Z, fR(2, XYZW), fR(11, S1(1)), f0);
                e_mac(f, MAC_MUL, 2, MASK_Z, fR(2, XYZW), fR(11, S1(0)), f0);
                e_mac(f, MAC_MUL, 10, MASK_X, fR(10, XYZW), fR(2, S1(2)), f0);
            }
        }
        /* n.VP and n.H clamped at 0; the specular factor pf = clamp((h +
         * L) / (M h + N), 0, 10000) when n.VP > 0 and h + L > 0, else 0
         * (xemu; a zero denominator gives 10000, as 1/0 here is +inf). */
        e_mac(f, MAC_MAX, 8, MASK_X | MASK_Y, fR(8, XYZW), fC(K, S1(0)), f0);
        e_mac(f, MAC_MAD, 8, MASK_Z | MASK_W, fR(8, S1(1)),
              fC(SPEC, SW(0, 1, 0, 1)), fC(SPEC, SW(2, 3, 2, 3)));
        e_pair(f, MAC_SLT, 11, MASK_X | MASK_W, fC(K, S1(0)), fR(8, XYZW),
               ILU_RCP, MASK_X, fR(8, S1(2)));
        e_mac(f, MAC_MUL, 8, MASK_Y, fR(8, S1(3)), fR(1, S1(0)), f0);
        e_mac(f, MAC_MAX, 8, MASK_Y, fR(8, XYZW), fC(K, S1(0)), f0);
        e_mac(f, MAC_MIN, 8, MASK_Y, fR(8, XYZW), fC(K, S1(2)), f0);
        e_mac(f, MAC_MUL, 8, MASK_Y, fR(8, XYZW), fR(11, S1(0)), f0);
        e_mac(f, MAC_MUL, 8, MASK_Y, fR(8, XYZW), fR(11, S1(3)), f0);
        if (local)
            e_mac(f, MAC_MUL, 8, MASK_X | MASK_Y, fR(8, XYZW), fR(10, S1(0)), f0);
        /* The light's ambient * attenuation, diffuse * attenuation * n.VP
         * into oD0 and specular * attenuation * pf into oD1, each times
         * the vertex colour SET_COLOR_MATERIAL names for it. */
        if (amb) {
            if (local) {
                e_mac(f, MAC_MUL, 2, MASK_XYZ, fV(amb, XYZW), fC(AMB, XYZW), f0);
                e_mac(f, MAC_MAD, 4, MASK_XYZ, fR(2, XYZW), fR(10, S1(0)), fR(4, XYZW));
            } else {
                e_mac(f, MAC_MAD, 4, MASK_XYZ, fV(amb, XYZW), fC(AMB, XYZW), fR(4, XYZW));
            }
        } else if (local) {
            e_mac(f, MAC_MAD, 4, MASK_XYZ, fC(AMB, XYZW), fR(10, S1(0)), fR(4, XYZW));
        } else {
            e_mac(f, MAC_ADD, 4, MASK_XYZ, fR(4, XYZW), f0, fC(AMB, XYZW));
        }
        if (dif) {
            e_mac(f, MAC_MUL, 2, MASK_XYZ, fV(dif, XYZW), fC(DIF, XYZW), f0);
            e_mac(f, MAC_MAD, 4, MASK_XYZ, fR(2, XYZW), fR(8, S1(0)), fR(4, XYZW));
        } else {
            e_mac(f, MAC_MAD, 4, MASK_XYZ, fC(DIF, XYZW), fR(8, S1(0)), fR(4, XYZW));
        }
        if (spc) {
            e_mac(f, MAC_MUL, 2, MASK_XYZ, fV(spc, XYZW), fC(SPC, XYZW), f0);
            e_mac(f, MAC_MAD, 5, MASK_XYZ, fR(2, XYZW), fR(8, S1(1)), fR(5, XYZW));
        } else {
            e_mac(f, MAC_MAD, 5, MASK_XYZ, fC(SPC, XYZW), fR(8, S1(1)), fR(5, XYZW));
        }
    }

    /* Specular on but not separate: the sum goes into oD0 and oD1 is the
     * vertex's specular (xemu). Specular off: oD1 is (0, 0, 0, 1) after
     * the program (the executor's rule for every program), and oD0 is
     * left without it. */
    if (cfg->specular_enable && !(cfg->light_ctl & 1u)) {
        e_mac(f, MAC_ADD, 4, MASK_XYZ, fR(4, XYZW), f0, fR(5, XYZW));
        e_out(f, MAC_MOV, OD1, 0xF, fV(4, XYZW), f0, f0);
    } else {
        e_out(f, MAC_MOV, OD1, 0xF, fR(5, XYZW), f0, f0);
    }
    e_out(f, MAC_MOV, OD0, 0xF, fR(4, XYZW), f0, f0);
    return 1;
}

uint32_t nv2a_vsh_passthrough_program(uint32_t prog[][4], uint32_t max_slots)
{
    static const uint32_t regs[] = { NV2A_VSH_O_POS, NV2A_VSH_O_D0, NV2A_VSH_O_D1,
                                     NV2A_VSH_O_FOG, NV2A_VSH_O_PTS, NV2A_VSH_O_B0,
                                     NV2A_VSH_O_B1, NV2A_VSH_O_T0, NV2A_VSH_O_T0 + 1,
                                     NV2A_VSH_O_T0 + 2, NV2A_VSH_O_T0 + 3 };
    Ffp f;
    uint32_t i;

    f.p = prog; f.n = 0; f.max = max_slots; f.over = 0; f.bad = 0;
    for (i = 0; i < sizeof regs / sizeof regs[0]; i++)
        e_out(&f, MAC_MOV, regs[i], 0xF, fV(regs[i], XYZW), f0, f0);
    if (f.over || f.bad || !f.n)
        return 0;
    ffp_put(prog[f.n - 1], 3, 0, 1, 1);                           /* final */
    return f.n;
}

uint32_t nv2a_vsh_ff_program_cfg(uint32_t prog[][4], uint32_t max_slots,
                                 const Nv2aFfpConfig *cfg)
{
    enum { SWZ_W = 0xFF, SWZ_X = 0x00 };
    static const uint32_t mask_of[4] = { 8, 4, 2, 1 };
    /* SET_SKIN_MODE to xemu's (count, mix): the matrices blended, and
     * whether the last weight is 1 minus the others (the "G" modes)
     * [verified: xemu vsh-ff.c, SKINNING_* in vsh_regs.h in method order] */
    static const struct { int count, mix; } skin_of[7] = {
        { 0, 0 }, { 2, 1 }, { 2, 0 }, { 3, 1 }, { 3, 0 }, { 4, 1 }, { 4, 0 } };
    const uint32_t (*texgen)[4] = cfg->texgen;
    const uint32_t *texmat_en = cfg->texmat_en;
    uint32_t flags = cfg->flags;
    Ffp f;
    uint32_t k;
    int eye = 0, nrm = 0, refl = 0, sph = 0, st, c, i;
    int count = cfg->skin < 7 ? skin_of[cfg->skin].count : 0;
    int mix = cfg->skin < 7 ? skin_of[cfg->skin].mix : 0;
    int lit = cfg->lighting != 0, any_light = 0, local_pos = 0;

    f.p = prog; f.n = 0; f.max = max_slots; f.over = 0; f.bad = 0;
    if (lit) {
        if (cfg->lrow + NV2A_FFP_LIGHT_ROWS > NV2A_VSH_CONSTANTS)
            return 0;
        if (cfg->two_side && cfg->lrow + NV2A_FFP_LIGHT_ROWS + 20u > NV2A_VSH_CONSTANTS)
            return 0;
        for (i = 0; i < 8; i++) {
            uint32_t t = (cfg->lights >> (2 * i)) & 3u;
            if (t)
                any_light = 1;
            if (t >= 2)
                local_pos = 1;
        }
        if (cfg->light_ctl & 0x10000u)
            local_pos = 1;
    }
    for (st = 0; texgen && st < 4; st++)
        for (c = 0; c < 4; c++) {
            uint32_t m = texgen[st][c];
            /* The sphere map makes S and T only [verified: xemu
             * vsh-ff.c asserts j < 2]; on R or Q it keeps the
             * vertex's own, as before. */
            int sm = m == 0x2402u && c < 2;
            if (m == 0x2400u || m == 0x8512u || sm)
                eye = 1;
            if (m == 0x8511u || m == 0x8512u || sm)
                nrm = 1;
            if (m == 0x8512u || sm)
                refl = 1;
            if (sm)
                sph = 1;
        }
    if ((flags & NV2A_FFP_EYE_DIST) || count || local_pos)
        eye = 1;
    if (cfg->fog_enable && cfg->fog_gen >= 1 && cfg->fog_gen <= 3)
        eye = 1;
    if (any_light)
        nrm = 1;

    /* R6: the eye-space position, tPosition. Skinned, the sum over the
     * matrices of (v0 * MODELVIEW_i) * weight_i; the weights are v1's
     * components, the "G" modes' last one 1 minus the rest, made in R3.x
     * (the 1 is EXP's w, as for the sphere map). R0: one matrix's result. */
    if (count) {
        if (mix) {
            e_ilu(&f, ILU_EXP, 3, 1, fV(1, S1(0)));           /* expp R3.w: 1 */
            e_mac(&f, MAC_ADD, 3, 8, fR(3, S1(3)), f0, fneg(fV(1, S1(0))));
            for (i = 1; i < count - 1; i++)
                e_mac(&f, MAC_ADD, 3, 8, fR(3, S1(0)), f0, fneg(fV(1, S1(i))));
        }
        for (i = 0; i < count; i++) {
            FfpSrc wt = (mix && i == count - 1) ? fR(3, S1(0)) : fV(1, S1(i));
            for (c = 0; c < 4; c++)
                e_mac(&f, MAC_DP4, i ? 0 : 6, mask_of[c], fV(0, XYZW),
                      fC(8u + 8u * (uint32_t)i + (uint32_t)c, XYZW), f0);
            if (!i)
                e_mac(&f, MAC_MUL, 6, 0xF, fR(6, XYZW), wt, f0);
            else
                e_mac(&f, MAC_MAD, 6, 0xF, fR(0, XYZW), wt, fR(6, XYZW));
        }
    } else if (eye) {
        for (c = 0; c < 4; c++)                               /* dp4 R6.c, v0, c[8 + c] */
            e_mac(&f, MAC_DP4, 6, mask_of[c], fV(0, XYZW), fC(8u + (uint32_t)c, XYZW), f0);
    }
    /* R7: the eye-space normal, (normal, 0) times the inverse modelview,
     * each component its row dotted with the normal (IMMAT0, c[12..14])
     * [verified: xemu vsh-ff.c, vec4(normal, 0.0) * invModelViewMat0,
     * GLSL_C_MAT4 the rows as columns]; skinned, blended by the same
     * weights through INVERSE_MODELVIEW_i; then normalised when
     * SET_NORMALIZATION_ENABLE is on. */
    if (nrm && count) {
        for (i = 0; i < count; i++) {
            FfpSrc wt = (mix && i == count - 1) ? fR(3, S1(0)) : fV(1, S1(i));
            for (c = 0; c < 3; c++)
                e_mac(&f, MAC_DP3, i ? 0 : 7, mask_of[c], fV(2, XYZW),
                      fC(12u + 8u * (uint32_t)i + (uint32_t)c, XYZW), f0);
            if (!i)
                e_mac(&f, MAC_MUL, 7, 0xE, fR(7, XYZW), wt, f0);
            else
                e_mac(&f, MAC_MAD, 7, 0xE, fR(0, XYZW), wt, fR(7, XYZW));
        }
    } else if (nrm) {
        for (c = 0; c < 3; c++)                               /* dp3 R7.c, v2, c[12 + c] */
            e_mac(&f, MAC_DP3, 7, mask_of[c], fV(2, XYZW), fC(12u + (uint32_t)c, XYZW), f0);
    }
    if (nrm && cfg->normalize) {
        e_mac(&f, MAC_DP3, 8, 8, fR(7, XYZW), fR(7, XYZW), f0);
        e_ilu(&f, ILU_RSQ, 1, 8, fR(8, SWZ_X));
        e_mac(&f, MAC_MUL, 7, 0xE, fR(7, XYZW), fR(1, SWZ_X), f0);
    }

    /* dp4 oPos.{x,y,z,w}, v0, c[0..3]; skinned, the eye-space position
     * through them (xemu: oPos = tPosition * compositeMat, tPosition the
     * position itself when skinning is off) */
    for (k = 0; k < 4; k++)
        e_out(&f, MAC_DP4, NV2A_VSH_O_POS, 8u >> k,
              count ? fR(6, XYZW) : fV(0, XYZW), fC(k, XYZW), f0);
    /* rcc R1.x, R12.w */
    e_ilu(&f, ILU_RCC, 1, 8, fR(12, SWZ_W));
    /* mad oPos.xy, R12, R1.x, c[59]; mul oPos.z, R12, R1.x: x and y over w
     * plus the viewport offset (SET_VIEWPORT_OFFSET, XFCTX_VPOFF = c[59]),
     * z over w [verified: xemu pgraph/glsl/vsh-ff.c, oPos.xy /= oPos.w;
     * oPos.xy += c[VPOFF].xy]. Without the offset Maximum Chase's world sat
     * its letterbox's 64 pixels high. */
    e_out(&f, MAC_MAD, NV2A_VSH_O_POS, 0xC, fR(12, XYZW), fR(1, SWZ_X), fC(59, XYZW));
    e_out(&f, MAC_MUL, NV2A_VSH_O_POS, 0x2, fR(12, XYZW), fR(1, SWZ_X), f0);
    /* oFog.x: the fog distance SET_FOG_GEN_MODE asks for [verified: xemu
     * pgraph/glsl/vsh-ff.c, from NV_fog_distance; hw_goldens Fog_gen FF]:
     * the specular input's alpha clamped to 0..1, the eye-space position's
     * length (RADIAL), the fog plane (context row FOG, SET_FOG_PLANE 0x09D0)
     * dotted with the eye-space position's xyz plus the plane's w (PLANAR
     * and ABS_PLANAR alike: no absolute value is taken, unlike xemu's
     * [verified: hw_goldens Fog_eye_space_W MVZeroW-abs_planar-*, eye w
     * -1e-6 draws unfogged as PLANAR does; nxdk_pgraph_tests' ConstEyePos
     * notes the same readback for both at eye z -10]), or the vertex's fog
     * coordinate (FOG_X, v5.x). The eye-space position is divided by its w
     * first, unlike
     * xemu's [verified: hw_goldens Fog_eye_space_W: a model-view scaled by
     * k, or a vertex w, changes nothing; w 1e-6 fogs fully, w 0 gives
     * PLANAR the infinite distance's factor and RADIAL distance 0 (its w 0
     * strips unfogged under LINEAR, EXP and EXP2 alike), a projective w
     * column bends the ramp]. With
     * fog off, or a mode that names none of these, the clip w as before (no
     * factor is taken of it then). */
    if (cfg->fog_enable && cfg->fog_gen == 0) {
        e_ilu(&f, ILU_EXP, 1, 1, fV(4, S1(3)));                   /* expp R1.w: 1 */
        e_mac(&f, MAC_SLT, 8, 4, fR(1, SWZ_W), fR(1, SWZ_W), f0); /* slt R8.y: 0 */
        e_mac(&f, MAC_MAX, 8, 8, fV(4, S1(3)), fR(8, S1(1)), f0);
        e_out(&f, MAC_MIN, NV2A_VSH_O_FOG, 8, fR(8, SWZ_X), fR(1, SWZ_W), f0);
    } else if (cfg->fog_enable && cfg->fog_gen >= 1 && cfg->fog_gen <= 3) {
        /* R8.xyz: the eye-space position over its w (rcp: w 0 gives the
         * infinities and NaN the goldens show) */
        e_ilu(&f, ILU_RCP, 1, 8, fR(6, S1(3)));
        e_mac(&f, MAC_MUL, 8, 0xE, fR(6, XYZW), fR(1, SWZ_X), f0);
        if (cfg->fog_gen == 1) {
            /* |p| as (p.p) * rsq(p.p), not 1 / rsq(p.p): a finite p.p
             * gives sqrt(p.p), the eye's 0 times rsq's inf gives 0, and a
             * w 0 position's inf times rsq's 0 gives the 0 distance the
             * hardware draws [verified: hw_goldens Fog_eye_space_W
             * MVZeroW-radial-exp2: w 0 strips unfogged]. */
            e_mac(&f, MAC_DP3, 8, 1, fR(8, XYZW), fR(8, XYZW), f0);
            e_ilu(&f, ILU_RSQ, 1, 8, fR(8, SWZ_W));
            e_out(&f, MAC_MUL, NV2A_VSH_O_FOG, 8, fR(8, SWZ_W), fR(1, SWZ_X), f0);
        } else {
            e_out(&f, MAC_DPH, NV2A_VSH_O_FOG, 8, fR(8, XYZW), fC(0x39, XYZW), f0);
        }
    } else if (cfg->fog_enable && cfg->fog_gen == 6) {
        e_out(&f, MAC_MOV, NV2A_VSH_O_FOG, 8, fV(5, SWZ_X), f0, f0);
    } else {
        e_out(&f, MAC_MOV, NV2A_VSH_O_FOG, 8, fR(12, SWZ_W), f0, f0);
    }

    /* Colours: lit, or the vertex's own; the back colours lit too under
     * two-sided lighting, else the vertex's back colours passed through
     * (xemu has no two-sided lighting: "TODO"). */
    if (lit)
        (void)ffp_lighting(&f, cfg, 0);
    else {
        e_out(&f, MAC_MOV, NV2A_VSH_O_D0, 0xF, fV(3, XYZW), f0, f0);
        e_out(&f, MAC_MOV, NV2A_VSH_O_D1, 0xF, fV(4, XYZW), f0, f0);
    }
    if (lit && cfg->two_side) {
        if (!ffp_lighting(&f, cfg, 1))
            return 0;
    } else {
        e_out(&f, MAC_MOV, NV2A_VSH_O_B0, 0xF, fV(7, XYZW), f0, f0);
        e_out(&f, MAC_MOV, NV2A_VSH_O_B1, 0xF, fV(8, XYZW), f0, f0);
    }

    /* Texture coordinates, stage by stage. R2: a stage's coordinate in the
     * making. The matrices' rows as for the composite: out.j = row j dotted
     * with the input [guess: the composite's convention, which is verified,
     * carried over]. */
    if (flags & NV2A_FFP_EYE_DIST) {
        /* oPts.x: the eye-space position's length, w included, as xemu's
         * d_e = length(position * modelViewMat0) [verified:
         * pgraph/glsl/vsh-ff.c]: MODELVIEW0's even when skinned (R9 then);
         * the renderer applies the point parameters to it. */
        uint32_t e = 6;
        if (count) {
            e = 9;
            for (c = 0; c < 4; c++)
                e_mac(&f, MAC_DP4, 9, mask_of[c], fV(0, XYZW), fC(8u + (uint32_t)c, XYZW), f0);
        }
        e_mac(&f, MAC_DP4, 8, 8, fR(e, XYZW), fR(e, XYZW), f0);
        e_ilu(&f, ILU_RSQ, 1, 8, fR(8, SWZ_X));
        e_out(&f, MAC_MUL, NV2A_VSH_O_PTS, 8, fR(8, SWZ_X), fR(1, SWZ_X), f0);
    }
    if (refl) {
        /* R11: the reflection vector, u - 2 (n.u) n, u the eye-space
         * position normalised (R9), n the normal (R7). An infinite viewer
         * (SET_TEXGEN_VIEW_MODEL 1) takes u as the view axis, (0, 0, 1),
         * for every vertex (nxdk_pgraph_tests Texgen SphereMap_InfiniteViewer
         * / ReflectionMap_InfiniteViewer [verified: the goldens: one flat
         * colour over the quad, where the local viewer is a gradient];
         * xemu #3087 [idea]; the axis's sign [guess: D3D's +z forward eye
         * space, as the local u of a vertex straight ahead]). The 1 is
         * EXP's w, the 0 it minus itself. */
        if (cfg->infinite_viewer) {
            e_ilu(&f, ILU_EXP, 1, 1, fR(6, SWZ_X));                    /* expp R1.w: 1 */
            e_mac(&f, MAC_ADD, 9, 0xC, fR(1, S1(3)), f0, fneg(fR(1, S1(3))));
            e_mac(&f, MAC_MOV, 9, 0x2, fR(1, S1(3)), f0, f0);
        } else {
            e_mac(&f, MAC_DP3, 8, 8, fR(6, XYZW), fR(6, XYZW), f0);
            e_ilu(&f, ILU_RSQ, 1, 8, fR(8, SWZ_X));
            e_mac(&f, MAC_MUL, 9, 0xE, fR(6, XYZW), fR(1, SWZ_X), f0);
        }
        e_mac(&f, MAC_DP3, 8, 8, fR(7, XYZW), fR(9, XYZW), f0);
        e_mac(&f, MAC_MUL, 10, 0xE, fR(7, XYZW), fR(8, SWZ_X), f0);
        e_mac(&f, MAC_ADD, 10, 0xE, fR(10, XYZW), f0, fR(10, XYZW));
        e_mac(&f, MAC_ADD, 11, 0xE, fR(9, XYZW), f0, fneg(fR(10, XYZW)));
    }
    if (sph) {
        /* R3.xy: the sphere map's S and T, r.xy / (2 |r + (0, 0, 1)|)
         * + 0.5, r the reflection vector (R11) [verified: xemu
         * pgraph/glsl/vsh-ff.c TEXGEN_SPHERE_MAP, here with the
         * reflection map's local viewer]. No constant slot is free, so
         * the 1 is EXP's w (always 1.0) and the 0.5 the reciprocal of
         * 1 + 1. */
        e_ilu(&f, ILU_EXP, 1, 1, fR(11, SWZ_X));                  /* expp R1.w, R11.x */
        e_mac(&f, MAC_ADD, 5, 8, fR(1, SWZ_W), f0, fR(1, SWZ_W)); /* add R5.x, R1.w, R1.w */
        e_ilu(&f, ILU_RCP, 1, 4, fR(5, SWZ_X));                   /* rcp R1.y, R5.x */
        e_mac(&f, MAC_MOV, 3, 0xE, fR(11, XYZW), f0, f0);
        e_mac(&f, MAC_ADD, 3, 2, fR(11, XYZW), f0, fR(1, SWZ_W)); /* add R3.z, R11, R1.w */
        e_mac(&f, MAC_DP3, 8, 8, fR(3, XYZW), fR(3, XYZW), f0);
        for (k = 0; k < 2; k++)                                   /* x4 */
            e_mac(&f, MAC_ADD, 8, 8, fR(8, SWZ_X), f0, fR(8, SWZ_X));
        e_ilu(&f, ILU_RSQ, 1, 8, fR(8, SWZ_X));                   /* 1 / (2 |.|) */
        e_mac(&f, MAC_MAD, 3, 0xC, fR(11, XYZW), fR(1, SWZ_X), fR(1, 0x55u));
    }
    for (st = 0; st < 4; st++) {
        uint32_t out = 9u + (uint32_t)st, in = 9u + (uint32_t)st;
        int gen = 0, mat = texmat_en && texmat_en[st];
        for (c = 0; texgen && c < 4; c++)
            if (texgen[st][c] == 0x2400u || texgen[st][c] == 0x2401u
                    || texgen[st][c] == 0x8511u || texgen[st][c] == 0x8512u
                    || (texgen[st][c] == 0x2402u && c < 2))
                gen = 1;
        if (!gen && !mat) {                                       /* mov oTn, v(9+n) */
            e_out(&f, MAC_MOV, out, 0xF, fV(in, XYZW), f0, f0);
            continue;
        }
        /* R2 = the vertex's own, then the generated components over it */
        e_mac(&f, MAC_MOV, 2, 0xF, fV(in, XYZW), f0, f0);
        for (c = 0; texgen && c < 4; c++) {
            uint32_t m = texgen[st][c];
            if (m == 0x8511u || m == 0x8512u || (m == 0x2402u && c < 2)) {
                /* mov R2.c, R7 (normal), R11 (reflection) or R3 (sphere) */
                e_mac(&f, MAC_MOV, 2, mask_of[c],
                      fR(m == 0x8512u ? 11u : m == 0x2402u ? 3u : 7u, XYZW), f0, f0);
                continue;
            }
            if (m != 0x2400u && m != 0x2401u)
                continue;
            /* eye linear: the eye-space position (tPosition: skinned when
             * skinning is on, as xemu); object linear: v0 */
            e_mac(&f, MAC_DP4, 2, mask_of[c],
                  m == 0x2400u ? fR(6, XYZW) : fV(0, XYZW),
                  fC(0x40u + 8u * (uint32_t)st + (uint32_t)c, XYZW), f0);
        }
        if (mat) {                                                /* dp4 oTn.c, R2, c[0x44 + 8n + c] */
            for (c = 0; c < 4; c++)
                e_out(&f, MAC_DP4, out, mask_of[c], fR(2, XYZW),
                      fC(0x44u + 8u * (uint32_t)st + (uint32_t)c, XYZW), f0);
        } else {
            e_out(&f, MAC_MOV, out, 0xF, fR(2, XYZW), f0, f0);
        }
    }
    if (f.over || f.bad || !f.n)
        return 0;
    ffp_put(prog[f.n - 1], 3, 0, 1, 1);                           /* final */
    return f.n;
}

/* ---- the light block (nv2a_vsh_ff_light_rows) ------------------------- */

void nv2a_vsh_ff_lights_reset(Nv2aFfpLights *l)
{
    int i;
    memset(l, 0, sizeof *l);
    /* [verified: xemu pgraph.c pgraph_init: pf_1_l/m/n] */
    for (i = 0; i < 8; i++) {
        l->falloff[i][0] = 0.0f;
        l->falloff[i][1] = -0.494592f;
        l->falloff[i][2] = 1.494592f;
    }
    l->spec_params[0] = 0.0f;
    l->spec_params[1] = -0.494592f;
    l->spec_params[2] = 1.494592f;
    l->bspec_params[0] = 0.0f;                 /* as the front [guess] */
    l->bspec_params[1] = -0.494592f;
    l->bspec_params[2] = 1.494592f;
}

static void row4(float *r, float x, float y, float z, float w)
{
    r[0] = x; r[1] = y; r[2] = z; r[3] = w;
}

void nv2a_vsh_ff_light_rows(const Nv2aFfpLights *l, float rows[][4])
{
    int i;
    row4(rows[0], 0.0f, 1.0f, 10000.0f, 0.0f);
    row4(rows[1], l->spec_params[1], 1.0f, l->spec_params[2], l->spec_params[0]);
    row4(rows[2], l->scene_amb[0], l->scene_amb[1], l->scene_amb[2], l->mat_alpha);
    row4(rows[3], l->emission[0], l->emission[1], l->emission[2], 0.0f);
    for (i = 0; i < 8; i++) {
        float (*r)[4] = &rows[4 + 9 * i];
        const float *d = l->dir[i];
        float len2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
        /* xemu normalises the infinite direction in the shader
         * (normalize(lightInfiniteDirection[i])); once here is the same */
        float s = len2 > 0.0f ? 1.0f / sqrtf(len2) : 0.0f;
        row4(r[0], d[0] * s, d[1] * s, d[2] * s, 0.0f);
        row4(r[1], l->half[i][0], l->half[i][1], l->half[i][2], 0.0f);
        row4(r[2], l->pos[i][0], l->pos[i][1], l->pos[i][2], 1.0f);
        row4(r[3], l->atten[i][0], l->atten[i][1], l->atten[i][2], l->range[i]);
        row4(r[4], l->amb[i][0], l->amb[i][1], l->amb[i][2], 0.0f);
        row4(r[5], l->dif[i][0], l->dif[i][1], l->dif[i][2], 0.0f);
        row4(r[6], l->spc[i][0], l->spc[i][1], l->spc[i][2], 0.0f);
        row4(r[7], l->spot_dir[i][0], l->spot_dir[i][1], l->spot_dir[i][2], l->spot_dir[i][3]);
        row4(r[8], l->falloff[i][1], 1.0f, l->falloff[i][2], l->falloff[i][0]);
    }
}

int nv2a_vsh_ff_back_row(uint32_t lights, int i)
{
    int k = 0, j, d = 0;
    if (i < 0 || i > 7 || !((lights >> (2 * i)) & 3u))
        return -1;
    if (i < 5)
        return NV2A_FFP_LIGHT_ROWS + NV2A_FFP_BACK_SHARED + 3 * i;
    for (j = 5; j < i; j++)                    /* the spilled lights before i */
        k += ((lights >> (2 * j)) & 3u) != 0;
    for (j = 0; j < 8; j++) {                  /* the k / 3-th light left off */
        if ((lights >> (2 * j)) & 3u)
            continue;
        if (d++ == k / 3)
            return 4 + 9 * j + 3 * (k % 3);
    }
    return -1;
}

void nv2a_vsh_ff_back_rows(const Nv2aFfpLights *l, uint32_t lights, float rows[][4])
{
    const int B = NV2A_FFP_LIGHT_ROWS;
    int i;
    row4(rows[B], l->bspec_params[1], 1.0f, l->bspec_params[2], l->bspec_params[0]);
    row4(rows[B + 1], l->bscene_amb[0], l->bscene_amb[1], l->bscene_amb[2], l->bmat_alpha);
    row4(rows[B + 2], l->bemission[0], l->bemission[1], l->bemission[2], 0.0f);
    for (i = 0; i < 8; i++) {
        int r = nv2a_vsh_ff_back_row(lights, i);
        if (r < 0)
            continue;
        row4(rows[r], l->bamb[i][0], l->bamb[i][1], l->bamb[i][2], 0.0f);
        row4(rows[r + 1], l->bdif[i][0], l->bdif[i][1], l->bdif[i][2], 0.0f);
        row4(rows[r + 2], l->bspc[i][0], l->bspc[i][1], l->bspc[i][2], 0.0f);
    }
}

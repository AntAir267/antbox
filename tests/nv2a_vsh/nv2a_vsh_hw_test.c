/*
 * nv2a_vsh_hw - the CPU vertex program interpreter against results measured
 * on a real Xbox (hw/expectations.json, see hw/README.md).
 *
 * Every record is run as microcode through nv2a_vsh_run, in the shape of the
 * hardware test program that measured it (hw/hw_programs.h, shared with the
 * GPU's run in tests/nv2a_backend_smoke/vsh_hw_gpu.c), and compared bit for
 * bit with what the hardware wrote.
 *
 * LIT's and RSQ's outputs are checked within a tolerance: see k_approx in
 * hw/hw_programs.h. Then abaire's rounding probes (hw/rounding.h) and the
 * Rugby 2005 projection chain, bit for bit.
 *
 *   nv2a-vsh-hw [-v]     -v lists every unexpected mismatch
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nv2a_vsh_alu.h"
#include "nv2a_vsh_cpu.h"
#include "hw/hw_programs.h"

/* ---- running a record ------------------------------------------------- */

static Nv2aVshOut out;

/* Runs record e through the interpreter; *got gets the output bits. 0 if
 * no program fits it. */
static int run_record(const HwRecord *e, uint32_t *got)
{
    HwWhere w;
    if (!hw_build(e, &w))
        return 0;
    nv2a_vsh_run((const uint32_t (*)[4])hw_prog, 0, hw_cst, 1,
                 (const float (*)[4])hw_in, &out);
    memcpy(got, w.is_out ? &out.o[w.idx][w.comp] : &hw_cst[w.idx][w.comp], 4);
    return 1;
}

/* ---- the compares' vector form against the scalar rule ----------------
 * MIN, MAX, SLT and SGE run four lanes at once (SSE2 or vector extensions);
 * over random vec4s of edge values they must agree with the sign-magnitude
 * rule bit for bit. The arithmetic ops have one form only. */

static const uint32_t k_pool[] = {
    0x00000000, 0x80000000, 0x00000001, 0x80000001, 0x00400000, 0x80400000,
    0x007FFFFF, 0x00800000, 0x80800000, 0x00C00000, 0x3F800000, 0xBF800000,
    0x3FC00000, 0xBFC00000, 0x40000000, 0x3F000000, 0x7F7FFFFF, 0xFF7FFFFF,
    0x7F000000, 0x7F800000, 0xFF800000, 0x7FFFFFFF, 0x7FC00000, 0xFFC00000,
    0x7FA5A5A5, 0x1C800000, 0x62800000, 0x1F800000, 0x20000000, 0xA0000000,
};

static uint64_t s_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    s_rng ^= s_rng << 13; s_rng ^= s_rng >> 7; s_rng ^= s_rng << 17;
    return (uint32_t)s_rng;
}

static float rnd_val(void)
{
    uint32_t r = rnd(), u;
    if (r & 1)
        u = k_pool[(r >> 1) % (sizeof k_pool / sizeof k_pool[0])];
    else                                         /* any float, often tiny */
        u = (r & 0x80000000u) | ((r >> 8) % 0x7F800000u) >> ((r >> 4) & 7 ? 0 : 20);
    return nv2a_vsh_float(u);
}

static int check_compares(long iters)
{
    long it, bad = 0;
    for (it = 0; it < iters; it++) {
        float a[4], b[4], c[4] = { 0, 0, 0, 0 }, got[4], want[4];
        uint32_t op = NV2A_MAC_MIN + rnd() % (NV2A_MAC_SGE - NV2A_MAC_MIN + 1);
        int k;
        for (k = 0; k < 4; k++) {
            a[k] = rnd_val(); b[k] = rnd_val();
        }
        nv2a_vsh_alu_mac(op, a, b, c, got);
        for (k = 0; k < 4; k++) {
            int lt = nv2a_vsh_key(a[k]) < nv2a_vsh_key(b[k]);
            int gt = nv2a_vsh_key(a[k]) > nv2a_vsh_key(b[k]);
            want[k] = op == NV2A_MAC_MIN ? (lt ? a[k] : b[k])
                    : op == NV2A_MAC_MAX ? (gt ? a[k] : b[k])
                    : op == NV2A_MAC_SLT ? (lt ? 1.0f : 0.0f) : (lt ? 0.0f : 1.0f);
        }
        if (memcmp(got, want, sizeof got) && bad++ < 5)
            printf("FAIL: compare op %u differs from the rule (a.x 0x%08X b.x 0x%08X)\n",
                   op, nv2a_vsh_bits(a[0]), nv2a_vsh_bits(b[0]));
    }
    printf("compares: %ld random ops, %ld mismatches\n", iters, bad);
    return bad != 0;
}

/* ---- the rounding probes (hw/rounding.h) ---------------------------------
 * Measured MAC and ILU results a few ulps from their neighbours: the MAC's
 * truncation and window, RCP's truncation, the ILU tables. RCP and RCC of
 * the probes in k_rcp_short come out one ulp under the truncated quotient
 * on hardware; the interpreter truncates (nv2a_vsh_rcp). */
#include "hw/rounding.h"

static const char *const k_rcp_short[] = {
    "1.0_p1ulp", "1.0_p2ulp", "1.0_p3ulp", "1.0_p4ulp", "1.0_p16ulp",
    "frac_0.001_a", "frac_0.001_b", "frac_0.001_c", "frac_0.25_b", NULL
};

static int check_rounding(int verbose)
{
    static const struct { const char *name; uint32_t op; int mac; } k_ops[] = {
        { "MUL", NV2A_MAC_MUL, 1 }, { "DST", NV2A_MAC_DST, 1 }, { "ADD", NV2A_MAC_ADD, 1 },
        { "MAD", NV2A_MAC_MAD, 1 }, { "DP3", NV2A_MAC_DP3, 1 }, { "DPH", NV2A_MAC_DPH, 1 },
        { "DP4", NV2A_MAC_DP4, 1 }, { "RCP", NV2A_ILU_RCP, 0 }, { "RCC", NV2A_ILU_RCC, 0 },
        { "EXP", NV2A_ILU_EXP, 0 }, { "LOG", NV2A_ILU_LOG, 0 }, { "LIT", NV2A_ILU_LIT, 0 },
    };
    size_t i, k, n = sizeof k_round_probes / sizeof k_round_probes[0];
    int bad = 0, known = 0, stale = 0;
    for (i = 0; i < n; i++) {
        const RoundProbe *p = &k_round_probes[i];
        float a[4], b[4], c[4], r[4] = { 0, 0, 0, 0 };
        int comp = 0, is_known = 0;
        uint32_t got;
        memcpy(a, p->a, sizeof a);
        memcpy(b, p->b, sizeof b);
        memcpy(c, p->c, sizeof c);
        for (k = 0; k < sizeof k_ops / sizeof k_ops[0]; k++)
            if (!strncmp(p->op, k_ops[k].name, 3))
                break;
        if (k_ops[k].mac)
            nv2a_vsh_alu_mac(k_ops[k].op, a, b, c, r);
        else
            nv2a_vsh_alu_ilu(k_ops[k].op, a, r);
        if (k_ops[k].op == NV2A_MAC_DST && k_ops[k].mac)
            comp = 1;
        else if (p->op[3])
            comp = p->op[3] - 'x';
        got = nv2a_vsh_bits(r[comp]);
        if (!k_ops[k].mac && (k_ops[k].op == NV2A_ILU_RCP || k_ops[k].op == NV2A_ILU_RCC)) {
            const char *const *s;
            for (s = k_rcp_short; *s; s++)
                if (!strcmp(*s, p->label))
                    is_known = 1;
        }
        if (got == p->hw) {
            if (is_known) {
                printf("FAIL: %s [%s] now matches; drop it from k_rcp_short\n", p->op, p->label);
                stale++;
            }
            continue;
        }
        if (is_known && got - 1 == p->hw) {
            known++;
            continue;
        }
        bad++;
        if (verbose || bad <= 10)
            printf("FAIL: %s [%s]: got 0x%08X, hw 0x%08X\n", p->op, p->label, got, p->hw);
    }
    printf("rounding  %4zu probes: %4zu exact, %d known (RCP/RCC one ulp under), %d unexpected\n",
           n, n - bad - known, known, bad);
    return bad + stale;
}

/* Rugby 2005's projection epilogue (xemu #2388; nxdk_low_level_nv2a_tests
 * test_vsh_rugby_projection.cpp): DP4 z, MUL by the viewport scale, RCC of w
 * and the final MAD, every step as measured. Rounded arithmetic gives z
 * 0xB6000000 for 0xB6800000. */
static int check_rugby(void)
{
    static const uint32_t row2[4] = { 0, 0, 0xBF80309E, 0xC2203CC6 };
    float v[4] = { 100.0f, 50.0f, -40.0f, 1.0f }, m[4][4] = {
        { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0 }, { 0, 0, -1, 0 } };
    float c58[4] = { 320.0f, -240.0f, 16777215.0f, 0.0f };
    float c59[4] = { 319.53125f, 239.53125f, 0.0f, 0.0f };
    float r12[4], t[4], r1[4], fin[4], zero[4] = { 0, 0, 0, 0 };
    static const uint32_t want_r12[4] = { 0x42C80000, 0x42480000, 0xB6800000, 0x42200000 };
    static const uint32_t want_mul[3] = { 0x46FA0000, 0xC63B8000, 0xC27FFFFF };
    static const uint32_t want_fin[3] = { 0x448BF0FF, 0xC271DFF8, 0xBFCCCCCB };
    int i, bad = 0;
    memcpy(m[2], row2, sizeof row2);
    for (i = 0; i < 4; i++) {
        nv2a_vsh_alu_mac(NV2A_MAC_DP4, v, m[i], zero, t);
        r12[i] = t[0];
    }
    for (i = 0; i < 4; i++)
        bad += nv2a_vsh_bits(r12[i]) != want_r12[i];
    nv2a_vsh_alu_mac(NV2A_MAC_MUL, r12, c58, zero, t);      /* oPos.xyz */
    t[3] = r12[3];
    for (i = 0; i < 3; i++)
        bad += nv2a_vsh_bits(t[i]) != want_mul[i];
    {
        float w[4] = { t[3], t[3], t[3], t[3] }, s[4];
        nv2a_vsh_alu_ilu(NV2A_ILU_RCC, w, r1);                  /* r1.x */
        bad += nv2a_vsh_bits(r1[0]) != 0x3CCCCCCCu;
        s[0] = s[1] = s[2] = s[3] = r1[0];
        nv2a_vsh_alu_mac(NV2A_MAC_MAD, t, s, c59, fin);
    }
    for (i = 0; i < 3; i++)
        bad += nv2a_vsh_bits(fin[i]) != want_fin[i];
    printf("rugby      DP4 z 0x%08X, RCC 0x%08X, final 0x%08X 0x%08X 0x%08X: %s\n",
           nv2a_vsh_bits(r12[2]), nv2a_vsh_bits(r1[0]), nv2a_vsh_bits(fin[0]),
           nv2a_vsh_bits(fin[1]), nv2a_vsh_bits(fin[2]), bad ? "FAIL" : "ok");
    return bad != 0;
}

int main(int argc, char **argv)
{
    static const char *const groups[] = { "mov", "mac", "ilu", "paths", "fog_chain" };
    const size_t n = sizeof k_hw_records / sizeof k_hw_records[0];
    int verbose = argc > 1 && !strcmp(argv[1], "-v");
    int bad = 0, total_fail = 0, total_known = 0;
    size_t g, i;

    for (g = 0; g < sizeof groups / sizeof groups[0]; g++) {
        int count = 0, fail = 0, kn = 0, ap = 0;
        for (i = 0; i < n; i++) {
            const HwRecord *e = &k_hw_records[i];
            uint32_t got = 0, want = hw_expected(e);
            if (strcmp(e->group, groups[g]))
                continue;
            count++;
            if (!run_record(e, &got)) {
                printf("FAIL: no program for %s %s\n", e->group, e->op);
                bad++;
                continue;
            }
            if (got == want) {
                if (hw_known(e)) {
                    printf("FAIL: %s [%s].%c now matches; drop it from k_known\n",
                           e->op, e->case_name, "xyzw"[e->component]);
                    bad++;
                }
                continue;
            }
            if (hw_approx(e, got, want)) {
                ap++;
                continue;
            }
            fail++;
            if (hw_known(e)) {
                kn++;
                continue;
            }
            if (verbose)
                printf("  %s [%s].%c: got 0x%08X, hw 0x%08X\n", e->op,
                       e->case_name, "xyzw"[e->component], got, want);
        }
        printf("%-10s %4d records: %4d exact, %3d approximate, %d known, %d unexpected\n",
               groups[g], count, count - fail - ap, ap, kn, fail - kn);
        total_fail += fail - kn;
        total_known += kn;
    }
    printf("nv2a_vsh_hw: %zu records, %d unexpected mismatches, %d known\n",
           n, total_fail, total_known);
    /* ARL just below an integer (k_arl_rule: the XDK's floor, no bias). */
    for (i = 0; i < sizeof k_arl_rule / sizeof k_arl_rule[0]; i++) {
        const HwRecord *e = &k_arl_rule[i];
        uint32_t got = 0, want = hw_expected(e);
        if (!run_record(e, &got) || got != want) {
            printf("FAIL: ARL [%s]: got 0x%08X, want c[%d] 0x%08X\n", e->case_name, got,
                   e->hw_addr, want);
            bad++;
        }
    }
    printf("arl_rule   %4zu records\n", sizeof k_arl_rule / sizeof k_arl_rule[0]);
    bad += check_compares(2000000);
    bad += check_rounding(verbose);
    bad += check_rugby();
    return bad || total_fail;
}

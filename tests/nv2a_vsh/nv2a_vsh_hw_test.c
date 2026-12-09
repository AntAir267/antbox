/*
 * nv2a_vsh_hw - the CPU vertex program interpreter against results measured
 * on a real Xbox (hw/expectations.json, see hw/README.md).
 *
 * Every record is run as microcode through nv2a_vsh_run, in the shape of the
 * hardware test program that measured it (hw/hw_programs.h, shared with the
 * GPU's run in tests/nv2a_backend_smoke/vsh_hw_gpu.c), and compared bit for
 * bit with what the hardware wrote.
 *
 * The ILU's transcendental outputs are checked within a tolerance, and two
 * overflow-edge LIT records are listed as unmatched: see k_approx, k_known in
 * hw/hw_programs.h.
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

/* ---- the fast paths against the exact scalar rules -------------------
 * nv2a_vsh_alu_mac runs a branch-free (SSE2, or scalar integer) form that
 * redoes an op exactly only when it sees an inf or NaN; the hardware records
 * above reach few of its branches. Over random vec4s of edge values, every
 * MAC op and the scalar fast forms must agree with the exact rules bit for
 * bit. */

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

static int check_fast_paths(long iters)
{
    long it, bad = 0;
    for (it = 0; it < iters; it++) {
        float a[4], b[4], c[4], got[4], want[4];
        uint32_t op = NV2A_MAC_MUL + rnd() % (NV2A_MAC_SGE - NV2A_MAC_MUL + 1);
        uint32_t e1 = 0, e2 = 0;
        int k;
        for (k = 0; k < 4; k++) {
            a[k] = rnd_val(); b[k] = rnd_val(); c[k] = rnd_val();
        }
        nv2a_vsh_alu_mac(op, a, b, c, got);
        memcpy(want, got, sizeof want);
        if (op <= NV2A_MAC_DST) {
            nv2a_vsh_mac_exact(op, a, b, c, want);
        } else {
            for (k = 0; k < 4; k++) {
                int lt = nv2a_vsh_key(a[k]) < nv2a_vsh_key(b[k]);
                int gt = nv2a_vsh_key(a[k]) > nv2a_vsh_key(b[k]);
                want[k] = op == NV2A_MAC_MIN ? (lt ? a[k] : b[k])
                        : op == NV2A_MAC_MAX ? (gt ? a[k] : b[k])
                        : op == NV2A_MAC_SLT ? (lt ? 1.0f : 0.0f) : (lt ? 0.0f : 1.0f);
            }
        }
        if (memcmp(got, want, sizeof got) && bad++ < 5)
            printf("FAIL: fast MAC op %u differs from exact (a.x 0x%08X b.x 0x%08X)\n",
                   op, nv2a_vsh_bits(a[0]), nv2a_vsh_bits(b[0]));
        /* the scalar fast forms (the build's path without SSE2) */
        {
            float m = nv2a_vsh_mul_fast(a[0], b[0], &e1);
            float s = nv2a_vsh_add_fast(a[0], b[0], &e2);
            if ((!e1 && nv2a_vsh_bits(m) != nv2a_vsh_bits(nv2a_vsh_mul(a[0], b[0])))
                    || (!e2 && nv2a_vsh_bits(s) != nv2a_vsh_bits(nv2a_vsh_add(a[0], b[0])))) {
                if (bad++ < 5)
                    printf("FAIL: scalar fast mul/add of 0x%08X, 0x%08X\n",
                           nv2a_vsh_bits(a[0]), nv2a_vsh_bits(b[0]));
            }
        }
    }
    printf("fast paths: %ld random ops, %ld mismatches\n", iters, bad);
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
    bad += check_fast_paths(2000000);
    return bad || total_fail;
}

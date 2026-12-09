/* Portable x87 maths: every host computes the same bits.
 *
 * Generated code calls recomp_sin, recomp_cos, recomp_tan, recomp_atan2,
 * recomp_log2, recomp_log1p and recomp_expm1 (recomp_types.h), and the x87
 * helpers built on them (FSIN, FCOS, FSINCOS, FPTAN with the 66-bit-pi
 * correction). With RECOMP_PORTABLE_MATH they are musl's
 * (third_party/musl-math), so a title's state does not depend on the host's
 * libm. This hashes each function over 1M fixed inputs (portable_math_inputs.h)
 * and checks the hash checked in below: a host that differs in one bit of one
 * result fails. Linux and Windows (MSVC/UCRT and MinGW) must all pass.
 *
 * NaN results hash as one value: the default NaN's sign differs by CPU
 * (x86 makes 0xFFF8..., ARM 0x7FF8...), which is the CPU's, not the maths'.
 *
 *   portable-math-test           check
 *   portable-math-test --print   print the table (to update it deliberately)
 *   portable-math-test --dump F  print input and result bits of function F,
 *                                to diff two hosts that disagree */
#include "recomp_types.h"
#include "portable_math_inputs.h"
#include <stdio.h>
#include <stdlib.h>

#ifndef RECOMP_PORTABLE_MATH
#error "build with RECOMP_PORTABLE_MATH and link recomp_musl_math"
#endif

#define PM_COUNT 1000000u

typedef struct { uint64_t h; } pm_hash;
static void pm_mix(pm_hash *h, uint64_t v) { /* FNV-1a, a byte at a time */
    int i;
    for (i = 0; i < 8; i++) { h->h ^= (v >> (8 * i)) & 0xFF; h->h *= 0x100000001B3ull; }
}
static void pm_mix_d(pm_hash *h, double d) {
    pm_mix(h, d != d ? 0x7FF8000000000000ull : pm_bits(d));
}

static FILE *g_dump;
static void dump(double x, double y, double r) {
    if (g_dump) fprintf(g_dump, "%016llx %016llx %016llx\n", (unsigned long long)pm_bits(x),
                        (unsigned long long)pm_bits(y), (unsigned long long)pm_bits(r));
}

/* One seed per function, so each sees a different stream. */
static uint64_t run(const char *name) {
    pm_hash h = { 0xCBF29CE484222325ull };
    uint64_t seed = 0;
    const char *c;
    uint32_t i;
    for (c = name; *c; c++) seed = seed * 131u + (unsigned char)*c;
    for (i = 0; i < PM_COUNT; i++) {
        double x = pm_input(seed, i), y = 0.0, r;
        if (!strcmp(name, "sin")) r = recomp_sin(x);
        else if (!strcmp(name, "cos")) r = recomp_cos(x);
        else if (!strcmp(name, "tan")) r = recomp_tan(x);
        else if (!strcmp(name, "atan2")) {
            y = pm_input(seed ^ 0xA5A5A5A5A5A5A5A5ull, i);
            r = recomp_atan2(y, x);
        }
        else if (!strcmp(name, "log2")) r = recomp_log2(x);
        else if (!strcmp(name, "log1p")) r = recomp_log1p(x);
        else if (!strcmp(name, "expm1")) r = recomp_expm1(x);
        else {
            /* The x87 helpers: result, the pushed value and C2 all count. */
            uint16_t cc = 0;
            double st = x, push = 0.0;
            int ok;
            if (!strcmp(name, "x87_fsin")) ok = recomp_x87_fsin(&st, &cc);
            else if (!strcmp(name, "x87_fcos")) ok = recomp_x87_fcos(&st, &cc);
            else if (!strcmp(name, "x87_fsincos")) ok = recomp_x87_fsincos(&st, &push, &cc);
            else ok = recomp_x87_fptan(&st, &push, &cc);
            pm_mix(&h, (uint64_t)ok | ((uint64_t)cc << 8));
            pm_mix_d(&h, push);
            y = push;
            r = st;
        }
        pm_mix_d(&h, r);
        dump(x, y, r);
    }
    return h.h;
}

static const struct { const char *name; uint64_t want; } k_table[] = {
    /* portable-math-test --print, Linux x86-64 gcc 15.2 glibc, 2026-12-01; the
     * same at -O0, -O2, -Os and -O3 -march=native */
    { "sin", 0xE6C3792ACC4E84A2ull },
    { "cos", 0x48A861B338707591ull },
    { "tan", 0xF419CCE2FEE37942ull },
    { "atan2", 0x7AD915D78C66848Aull },
    { "log2", 0x2FE221256200CE80ull },
    { "log1p", 0x5947BA64ECEBD8EFull },
    { "expm1", 0x826D5EA4E85EF0ACull },
    { "x87_fsin", 0xE171D795253F1D02ull },
    { "x87_fcos", 0x7DB2C2A10DC6E0EAull },
    { "x87_fsincos", 0xDA0E6C627114F9A7ull },
    { "x87_fptan", 0x3B221992A26EDF45ull },
};
#define K_COUNT (sizeof k_table / sizeof k_table[0])

int main(int argc, char **argv) {
    size_t i;
    int failures = 0;
    if (argc == 3 && !strcmp(argv[1], "--dump")) {
        g_dump = stdout;
        run(argv[2]);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--print")) {
        for (i = 0; i < K_COUNT; i++)
            printf("    { \"%s\", 0x%016llXull },\n", k_table[i].name,
                   (unsigned long long)run(k_table[i].name));
        return 0;
    }
    for (i = 0; i < K_COUNT; i++) {
        uint64_t got = run(k_table[i].name);
        int ok = got == k_table[i].want;
        printf("%-12s %016llx %s\n", k_table[i].name, (unsigned long long)got,
               ok ? "ok" : "DIFFERS");
        if (!ok) {
            fprintf(stderr, "FAIL %s: got %016llx, want %016llx; this host's portable maths"
                    " is not bit-identical (--dump %s and diff against a passing host)\n",
                    k_table[i].name, (unsigned long long)got,
                    (unsigned long long)k_table[i].want, k_table[i].name);
            ++failures;
        }
    }
    return failures ? 1 : 0;
}

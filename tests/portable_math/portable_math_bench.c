/* Portable (musl) against host libm: time per call and how often they differ.
 * Not a ctest; run by hand to decide whether portable maths can stay the
 * default (it is, unless it costs a title measurably).
 *
 *   portable-math-bench [rounds]
 *
 * Two input sets per function: "game", the range titles feed it (angles
 * within a few turns, positive logs, small exponents), and "stream", the
 * vector test's inputs, which spend more time on large-argument reduction. */
#include "recomp_types.h"
#include "portable_math_inputs.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifndef RECOMP_PORTABLE_MATH
#error "build with RECOMP_PORTABLE_MATH and link recomp_musl_math"
#endif

#define N 1000000u

static double now_s(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

typedef double (*fn1)(double);
typedef double (*fn2)(double, double);
static double h_sin(double x) { return sin(x); }
static double h_cos(double x) { return cos(x); }
static double h_tan(double x) { return tan(x); }
static double h_log2(double x) { return log2(x); }
static double h_log1p(double x) { return log1p(x); }
static double h_expm1(double x) { return expm1(x); }
static double h_atan2(double y, double x) { return atan2(y, x); }

static double *xs, *ys;
static volatile double sink;

static double time1(fn1 f, int rounds) {
    double best = 1e30, t, s;
    int r; uint32_t i;
    for (r = 0; r < rounds; r++) {
        s = 0.0; t = now_s();
        for (i = 0; i < N; i++) s += f(xs[i]);
        t = now_s() - t; sink = s;
        if (t < best) best = t;
    }
    return best * 1e9 / N;
}
static double time2(fn2 f, int rounds) {
    double best = 1e30, t, s;
    int r; uint32_t i;
    for (r = 0; r < rounds; r++) {
        s = 0.0; t = now_s();
        for (i = 0; i < N; i++) s += f(ys[i], xs[i]);
        t = now_s() - t; sink = s;
        if (t < best) best = t;
    }
    return best * 1e9 / N;
}
static uint32_t differ1(fn1 a, fn1 b) {
    uint32_t i, n = 0;
    for (i = 0; i < N; i++) {
        double p = a(xs[i]), q = b(xs[i]);
        if (pm_bits(p) != pm_bits(q) && !(p != p && q != q)) n++;
    }
    return n;
}

/* Fill xs (and ys) for one function and set. */
static void fill(const char *fn, int game) {
    uint32_t i;
    for (i = 0; i < N; i++) {
        double u = pm_input(0x1234, i + 64), v = pm_input(0x5678, i + 64);
        if (game) {
            /* fold the stream into the everyday range */
            double f = (double)(pm_bits(u) >> 11) * pm_double(0x3CB0000000000000ull); /* [0,1) */
            double g = (double)(pm_bits(v) >> 11) * pm_double(0x3CB0000000000000ull);
            if (!strcmp(fn, "log2")) u = f * 1000.0 + 1e-3;
            else if (!strcmp(fn, "log1p")) u = f * 2.0 - 0.5;
            else if (!strcmp(fn, "expm1")) u = f * 2.0 - 1.0;       /* f2xm1 takes |x| <= 1 */
            else u = (f - 0.5) * 50.0;                              /* angles, a few turns */
            v = (g - 0.5) * 50.0;
        }
        xs[i] = u; ys[i] = v;
    }
}

int main(int argc, char **argv) {
    static const struct { const char *name; fn1 host, port; } k1[] = {
        { "sin", h_sin, recomp_sin }, { "cos", h_cos, recomp_cos }, { "tan", h_tan, recomp_tan },
        { "log2", h_log2, recomp_log2 }, { "log1p", h_log1p, recomp_log1p },
        { "expm1", h_expm1, recomp_expm1 },
    };
    int rounds = argc > 1 ? atoi(argv[1]) : 5, game;
    size_t k;
    xs = malloc(N * sizeof *xs); ys = malloc(N * sizeof *ys);
    if (!xs || !ys) return 1;
    printf("%-6s %-6s %10s %10s %7s %10s\n", "fn", "set", "host ns", "musl ns", "ratio", "differ");
    for (game = 1; game >= 0; game--) {
        for (k = 0; k < sizeof k1 / sizeof k1[0]; k++) {
            double h, p;
            fill(k1[k].name, game);
            h = time1(k1[k].host, rounds); p = time1(k1[k].port, rounds);
            printf("%-6s %-6s %10.2f %10.2f %7.2f %10u\n", k1[k].name, game ? "game" : "stream",
                   h, p, p / h, differ1(k1[k].host, k1[k].port));
        }
        {
            double h, p;
            uint32_t i, n = 0;
            fill("atan2", game);
            h = time2(h_atan2, rounds); p = time2(recomp_atan2, rounds);
            for (i = 0; i < N; i++) {
                double a = atan2(ys[i], xs[i]), b = recomp_atan2(ys[i], xs[i]);
                if (pm_bits(a) != pm_bits(b) && !(a != a && b != b)) n++;
            }
            printf("%-6s %-6s %10.2f %10.2f %7.2f %10u\n", "atan2", game ? "game" : "stream",
                   h, p, p / h, n);
        }
    }
    return 0;
}

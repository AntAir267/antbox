/*
 * nv2a_vsh_bench - interpreter throughput, not a test.
 *
 * Runs two programs over N vertices (default 1M; argv[1] overrides) and
 * prints ns per vertex, the best of 5 passes:
 *   ff:   nv2a_vsh_ff_program (dp4 transform, rcc/mad/mul epilogue, movs),
 *   tex:  the same with a normalised normal, a reflection texgen and texture
 *         matrices (adds dp3, rsq, add, more dp4).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nv2a_vsh_cpu.h"

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static uint32_t prog[NV2A_VSH_SLOTS][4];
static float cst[NV2A_VSH_CONSTANTS][4];
static float verts[1024][NV2A_VSH_INPUTS][4];

static double bench(const char *name, long n)
{
    Nv2aVshOut o;
    double best = 1e30, sink = 0;
    int pass;
    long i;

    for (pass = 0; pass < 5; pass++) {
        double t0 = now(), dt;
        for (i = 0; i < n; i++) {
            nv2a_vsh_run((const uint32_t (*)[4])prog, 0, cst, 0,
                         (const float (*)[4])verts[i & 1023], &o);
            sink += o.o[0][0];
        }
        dt = now() - t0;
        if (dt < best) best = dt;
    }
    printf("%-4s %ld vertices: %.1f ns/vertex (%.3f s)%s\n", name, n,
           best * 1e9 / (double)n, best, sink == 12345.678 ? " " : "");
    return best;
}

int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 1000000;
    uint32_t texgen[4][4] = { { 0 } }, texmat[4] = { 1, 1, 0, 0 };
    uint32_t s = 12345;
    int i, k, j;

    for (i = 0; i < NV2A_VSH_CONSTANTS; i++)
        for (k = 0; k < 4; k++) {
            s = s * 1103515245u + 12345u;
            cst[i][k] = (float)((s >> 16) % 2000) / 1000.0f - 1.0f;
        }
    for (j = 0; j < 1024; j++)
        for (i = 0; i < NV2A_VSH_INPUTS; i++)
            for (k = 0; k < 4; k++) {
                s = s * 1103515245u + 12345u;
                verts[j][i][k] = (float)((s >> 16) % 2000) / 100.0f - 10.0f;
            }
    for (j = 0; j < 1024; j++)
        verts[j][0][3] = 1.0f;

    nv2a_vsh_ff_program(prog, NV2A_VSH_SLOTS);
    bench("ff", n);

    texgen[0][0] = texgen[0][1] = texgen[0][2] = 0x8512u;   /* reflection */
    texgen[1][0] = texgen[1][1] = 0x2400u;                  /* eye linear */
    nv2a_vsh_ff_program_tex(prog, NV2A_VSH_SLOTS,
                            (const uint32_t (*)[4])texgen, texmat, 1);
    bench("tex", n);
    return 0;
}

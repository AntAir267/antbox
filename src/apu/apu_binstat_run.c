/*
 * apu_binstat_run.c - RECOMP_TRACE=apu_binstat: the switches and the file
 * for the per-mixbin levels (apu_binstat.h).
 *
 * Called from the APU's frame (one thread); off, one load and a branch.
 * MIT, AntBox's own; the idea is LegendaryXP's MechAssault2-recomp
 * RECOMP_APU_BINSTAT (MIT, (c) 2026 thebe).
 */
#include "apu_binstat.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_on = -1;
static FILE *s_csv;
static ApuBinStat s_stat;

static void at_exit(void)
{
    apu_binstat_summary(&s_stat, stderr);
    if (s_csv) {
        fclose(s_csv);
        s_csv = NULL;
    }
}

int apu_binstat_on(void)
{
    if (s_on < 0) {
        const char *v = recomp_env(RENV_APU_BINSTAT);
        const char *n = recomp_env(RENV_APU_BINSTAT_FRAMES);
        s_on = 0;
        if (v && *v && strcmp(v, "0")) {
            const char *path = strcmp(v, "1") ? v : "apu_binstat.csv";
            apu_binstat_init(&s_stat, n && *n ? (unsigned)strtoul(n, NULL, 0) : 25);
            s_csv = fopen(path, "w");
            if (s_csv)
                apu_binstat_header(s_csv);
            fprintf(stderr, "[APU-BINSTAT] mixbin levels every %u APU frames to %s%s\n",
                    s_stat.frames_per_row, path, s_csv ? "" : " (cannot write it: exit summary only)");
            atexit(at_exit);
            s_on = 1;
        }
    }
    return s_on;
}

void apu_binstat_frame(const float bins[APU_BINSTAT_BINS][APU_BINSTAT_SAMPLES])
{
    if (s_on > 0)
        apu_binstat_add(&s_stat, bins, s_csv);
}

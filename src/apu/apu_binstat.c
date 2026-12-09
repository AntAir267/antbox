/*
 * apu_binstat.c - per-mixbin level accounting; see apu_binstat.h.
 *
 * Idea from LegendaryXP's MechAssault2-recomp RECOMP_APU_BINSTAT (MIT,
 * (c) 2026 thebe); written here. MIT, like the rest of AntBox's own code.
 */
#include "apu_binstat.h"

#include <math.h>
#include <string.h>

void apu_binstat_init(ApuBinStat *s, unsigned frames_per_row)
{
    memset(s, 0, sizeof *s);
    s->frames_per_row = frames_per_row ? frames_per_row : 1;
}

double apu_binstat_db(double sq, double n)
{
    return sq > 0 && n > 0 ? 10.0 * log10(sq / n) : APU_BINSTAT_SILENT;
}

static double peak_db(float p)
{
    return p > 0 ? 20.0 * log10(p) : APU_BINSTAT_SILENT;
}

void apu_binstat_header(FILE *f)
{
    int b;
    fprintf(f, "row,apu_frame,t_ms");
    for (b = 0; b < APU_BINSTAT_BINS; b++)
        fprintf(f, ",peak%d", b);
    for (b = 0; b < APU_BINSTAT_BINS; b++)
        fprintf(f, ",rms%d", b);
    fprintf(f, ",clipped\n");
}

static void acc_add(ApuBinAcc *a, const float *x)
{
    int i;
    for (i = 0; i < APU_BINSTAT_SAMPLES; i++) {
        float v = x[i], m = v < 0 ? -v : v;
        a->sq += (double)v * v;
        if (m > a->peak)
            a->peak = m;
        if (m > 1.0f)
            a->clips++;
    }
}

int apu_binstat_add(ApuBinStat *s, const float bins[APU_BINSTAT_BINS][APU_BINSTAT_SAMPLES], FILE *f)
{
    int b;
    uint64_t start;
    double n;
    uint64_t clips = 0;

    for (b = 0; b < APU_BINSTAT_BINS; b++) {
        acc_add(&s->row[b], bins[b]);
        acc_add(&s->run[b], bins[b]);
    }
    s->frame_no++;
    s->run_frames++;
    if (++s->frames < s->frames_per_row)
        return 0;
    start = s->frame_no - s->frames;
    n = (double)s->frames * APU_BINSTAT_SAMPLES;
    if (f) {
        fprintf(f, "%llu,%llu,%.2f", (unsigned long long)s->rows, (unsigned long long)start,
                start * (APU_BINSTAT_SAMPLES * 1000.0 / 48000.0));
        for (b = 0; b < APU_BINSTAT_BINS; b++)
            fprintf(f, ",%.1f", peak_db(s->row[b].peak));
        for (b = 0; b < APU_BINSTAT_BINS; b++) {
            fprintf(f, ",%.1f", apu_binstat_db(s->row[b].sq, n));
            clips += s->row[b].clips;
        }
        fprintf(f, ",%llu\n", (unsigned long long)clips);
    }
    s->rows++;
    s->frames = 0;
    memset(s->row, 0, sizeof s->row);
    return 1;
}

void apu_binstat_summary(const ApuBinStat *s, FILE *f)
{
    double n = (double)s->run_frames * APU_BINSTAT_SAMPLES;
    int b, any = 0;

    fprintf(f, "[APU-BINSTAT] %llu APU frames (%.1f s), %llu rows; per bin peak / RMS dBFS, clipped samples:\n",
            (unsigned long long)s->run_frames, n / 48000.0, (unsigned long long)s->rows);
    for (b = 0; b < APU_BINSTAT_BINS; b++) {
        const ApuBinAcc *a = &s->run[b];
        if (a->peak <= 0)
            continue;
        any = 1;
        fprintf(f, "[APU-BINSTAT]   bin %2d  peak %6.1f  rms %6.1f  clipped %llu\n", b,
                peak_db(a->peak), apu_binstat_db(a->sq, n), (unsigned long long)a->clips);
    }
    if (!any)
        fprintf(f, "[APU-BINSTAT]   every bin silent\n");
    fflush(f);
}

/*
 * apu_binstat.h - RECOMP_TRACE=apu_binstat: the level of every mixbin, frame
 * by frame, to a CSV file; and each bin's whole-run peak, RMS and clipped
 * samples at exit. Off by default.
 *
 * The voice processor sums every voice into 32 mixbins per 32-sample APU
 * frame (1500 a second); what happens to the bins next (the effects image,
 * the speaker fold) decides what is heard. A title too loud, too quiet or
 * lopsided is first a question of which bins carry what; this answers it
 * over time, where RECOMP_TRACE=audio_channels gives one line a second.
 *
 *   RECOMP_TRACE=apu_binstat=<file.csv>   (=1: apu_binstat.csv)
 *   RECOMP_TRACE=apu_binstat_frames=<n>   APU frames per row (default 25,
 *                                         about one 60 Hz video frame)
 *
 * A row: the row number, the APU frame it starts at, its time in ms, then
 * peak and RMS in dBFS for bins 0..31 (-120 for silence) and the samples
 * above full scale. The [APU-BINSTAT] exit lines give the whole run for the
 * bins that carried anything.
 *
 * Adapted from the RECOMP_APU_BINSTAT idea of LegendaryXP's
 * MechAssault2-recomp (MIT, (c) 2026 thebe), which printed peak and RMS per
 * bin every 5 s. apu_binstat.c is the accounting (C library only, tested by
 * tests/apu_binstat); apu_binstat_run.c reads the switches and owns the file.
 */
#ifndef XBOXRECOMP_APU_BINSTAT_H
#define XBOXRECOMP_APU_BINSTAT_H

#include <stdint.h>
#include <stdio.h>

#define APU_BINSTAT_BINS    32
#define APU_BINSTAT_SAMPLES 32       /* per APU frame */
#define APU_BINSTAT_SILENT  (-120.0)

typedef struct {
    double sq;                       /* sum of squares */
    float peak;
    uint64_t clips;                  /* samples above full scale */
} ApuBinAcc;

typedef struct {
    unsigned frames_per_row;
    unsigned frames;                 /* in the current row */
    uint64_t frame_no;               /* APU frames seen */
    uint64_t rows;
    ApuBinAcc row[APU_BINSTAT_BINS];
    ApuBinAcc run[APU_BINSTAT_BINS];
    uint64_t run_frames;
} ApuBinStat;

void   apu_binstat_init(ApuBinStat *s, unsigned frames_per_row);
double apu_binstat_db(double sq, double n);
void   apu_binstat_header(FILE *f);
/* Add one APU frame; when the row is complete, write it to f (if any) and
 * start the next. Returns 1 when a row was written. */
int    apu_binstat_add(ApuBinStat *s, const float bins[APU_BINSTAT_BINS][APU_BINSTAT_SAMPLES], FILE *f);
/* The whole run, one line per bin that carried anything. */
void   apu_binstat_summary(const ApuBinStat *s, FILE *f);

/* The runtime side (apu_binstat_run.c). */
int    apu_binstat_on(void);
void   apu_binstat_frame(const float bins[APU_BINSTAT_BINS][APU_BINSTAT_SAMPLES]);

#endif

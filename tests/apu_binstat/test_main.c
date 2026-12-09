/* Per-mixbin levels (src/apu/apu_binstat.c): rows every n APU frames with
 * each bin's peak and RMS in dBFS and the clipped samples; the exit summary. */
#include "apu_binstat.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static float bins[APU_BINSTAT_BINS][APU_BINSTAT_SAMPLES];

static char *slurp(FILE *f)
{
    static char buf[65536];
    size_t n;
    rewind(f);
    n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = 0;
    return buf;
}

/* the field'th comma-separated field of line row+1 (after the header) */
static double field(const char *text, int row, int col)
{
    const char *p = text;
    int i;
    for (i = 0; i <= row && p; i++) {
        p = strchr(p, '\n');
        if (p)
            p++;
    }
    for (i = 0; i < col && p; i++) {
        p = strchr(p, ',');
        if (p)
            p++;
    }
    return p ? atof(p) : NAN;
}

int main(void)
{
    ApuBinStat s;
    FILE *f = tmpfile(), *g = tmpfile();
    const char *text;
    int i, rows = 0;

    if (!f || !g)
        return 1;
    apu_binstat_init(&s, 2);
    apu_binstat_header(f);
    memset(bins, 0, sizeof bins);
    for (i = 0; i < APU_BINSTAT_SAMPLES; i++) {
        bins[0][i] = 0.5f;                       /* constant 0.5: peak = rms = -6.0 dBFS */
        bins[3][i] = (i & 1) ? 1.5f : -1.5f;    /* over full scale every sample */
    }
    rows += apu_binstat_add(&s, (const float (*)[APU_BINSTAT_SAMPLES])bins, f);
    CHECK(rows == 0);
    rows += apu_binstat_add(&s, (const float (*)[APU_BINSTAT_SAMPLES])bins, f);
    CHECK(rows == 1 && s.rows == 1 && s.frames == 0);
    memset(bins, 0, sizeof bins);
    rows += apu_binstat_add(&s, (const float (*)[APU_BINSTAT_SAMPLES])bins, f);
    rows += apu_binstat_add(&s, (const float (*)[APU_BINSTAT_SAMPLES])bins, f);
    CHECK(rows == 2);

    text = slurp(f);
    CHECK(!strncmp(text, "row,apu_frame,t_ms,peak0,", 25));
    /* row 0: frame 0, bin 0 peak and RMS -6.0, bin 3 +3.5, 64 clipped */
    CHECK(field(text, 0, 0) == 0 && field(text, 0, 1) == 0);
    CHECK(fabs(field(text, 0, 3 + 0) - (-6.0)) < 0.05);
    CHECK(fabs(field(text, 0, 3 + 32 + 0) - (-6.0)) < 0.05);
    CHECK(fabs(field(text, 0, 3 + 3) - 3.5) < 0.05);
    CHECK(field(text, 0, 3 + 1) == APU_BINSTAT_SILENT);
    CHECK(field(text, 0, 3 + 64) == 64);
    /* row 1: frames 2-3, silent, at 2 * 32 / 48 kHz = 1.33 ms */
    CHECK(field(text, 1, 1) == 2 && fabs(field(text, 1, 2) - 1.33) < 0.01);
    CHECK(field(text, 1, 3) == APU_BINSTAT_SILENT && field(text, 1, 3 + 64) == 0);

    apu_binstat_summary(&s, g);
    text = slurp(g);
    CHECK(strstr(text, "4 APU frames") != NULL);
    CHECK(strstr(text, "bin  0  peak   -6.0  rms   -9.0") != NULL);   /* half the run silent */
    CHECK(strstr(text, "bin  3") != NULL && strstr(text, "clipped 64") != NULL);
    CHECK(strstr(text, "bin  1 ") == NULL);

    fclose(f);
    fclose(g);
    if (failures) {
        fprintf(stderr, "%d failures\n", failures);
        return 1;
    }
    printf("apu_binstat: ok\n");
    return 0;
}

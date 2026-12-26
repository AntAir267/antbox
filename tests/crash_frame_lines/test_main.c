/* crash_frame_lines test: see CMakeLists.txt. About 11 s. */
#include "xbox_crash.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern volatile uint32_t g_xbox_flip_count;
extern int g_xr_log_diag;

/* The runtime links against the title's dispatch; nothing here calls it. */
void *recomp_lookup(unsigned long address) { (void)address; abort(); }
void *recomp_lookup_manual(unsigned long address) { (void)address; abort(); }

static void ms(int n)
{
    struct timespec t = { n / 1000, (n % 1000) * 1000000L };
    nanosleep(&t, NULL);
}

int main(void)
{
    char dir[] = "/tmp/xr_frame_lines_XXXXXX", log[64], line[256];
    unsigned flips[8], at;
    int n = 0, saved, hang = 0;
    FILE *f;

    if (!mkdtemp(dir))
        return 2;
    snprintf(log, sizeof log, "%s/log", dir);
    fflush(stderr);
    saved = dup(2);
    if (!freopen(log, "w", stderr))
        return 2;
    setvbuf(stderr, NULL, _IONBF, 0);
    g_xr_log_diag = 1;
    xbox_crash_watchdog_start();
    for (int i = 0; i < 40; i++) {      /* 4 s of frames, then a freeze */
        g_xbox_flip_count++;
        ms(100);
    }
    ms(7000);                           /* under the 15 s a hang report needs */
    fflush(stderr);
    dup2(saved, 2);

    f = fopen(log, "r");
    while (f && fgets(line, sizeof line, f)) {
        if (n < 8 && sscanf(line, "[FRAME] flip %u at %u s", &flips[n], &at) == 2)
            n++;
        hang |= strstr(line, "[HANG]") != NULL;
    }
    if (f)
        fclose(f);
    unlink(log);
    rmdir(dir);
    if (n != 3 || flips[0] > 5 || flips[1] != 40 || flips[2] != 40 || hang) {
        printf("FAIL: %d lines, flips %u %u %u, hang %d (want 3 lines: a few, 40, 40; no hang yet)\n",
               n, n > 0 ? flips[0] : 0, n > 1 ? flips[1] : 0, n > 2 ? flips[2] : 0, hang);
        return 1;
    }
    puts("PASS: the frame count is in the log every 5 s, and stands still in a freeze");
    return 0;
}

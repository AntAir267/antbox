/*
 * guest_memscan.c - RECOMP_DEBUG=memscan=<file>: the memory value scanner
 * (memscan.h) on the running title's RAM, driven by lines appended to a file.
 *
 * AntBox has no debug console, so this works like pad_live: a thread looks
 * at the file four times a second and runs each line appended to it since
 * (lines already there at start are skipped). Answers go to <file>.out and
 * to stderr. While the title runs:
 *
 *   echo "find u32 3" >> scan.txt      (3 lives left)
 *   ... lose a life ...
 *   echo "next eq 2" >> scan.txt
 *   echo "list" >> scan.txt
 *
 * The region is guest RAM from 0x10000 to the top of RAM. Reads race the
 * title's writes, as any debugger's do; nothing is written to guest memory.
 * "dump <path>" writes the region for tools/memscan_diff.py.
 *
 * The idea is LegendaryXP's MechAssault2-recomp RECOMP_MEMSCAN (MIT,
 * (c) 2026 thebe); written here.
 */
#include "kernel.h"
#include "memscan.h"
#include "recomp_env.h"
#include "xbox_memory_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern ptrdiff_t g_xbox_mem_offset;

#define MEMSCAN_LO 0x00010000u

static char s_path[1024], s_out_path[1040];

static void run_line(MemScan *s, const char *line)
{
    const uint8_t *mem = (const uint8_t *)((uintptr_t)MEMSCAN_LO + g_xbox_mem_offset);
    size_t len = g_xbox_total_ram > MEMSCAN_LO ? g_xbox_total_ram - MEMSCAN_LO : 0;
    FILE *tmp = tmpfile(), *out;
    char buf[4096];
    size_t n;

    if (!tmp)
        return;
    fprintf(tmp, "[MEMSCAN] > %s\n", line);
    memscan_command(s, mem, MEMSCAN_LO, len, line, tmp);
    rewind(tmp);
    out = fopen(s_out_path, "a");
    while ((n = fread(buf, 1, sizeof buf, tmp)) > 0) {
        fwrite(buf, 1, n, stderr);
        if (out)
            fwrite(buf, 1, n, out);
    }
    if (out)
        fclose(out);
    fclose(tmp);
    fflush(stderr);
}

static DWORD WINAPI memscan_thread(LPVOID arg)
{
    MemScan s;
    long pos = -1;
    char pending[1024];
    size_t have = 0;

    (void)arg;
    memscan_init(&s);
    for (;;) {
        FILE *f = fopen(s_path, "rb");
        if (f) {
            int c;
            if (pos < 0) {                     /* skip what was there at start */
                fseek(f, 0, SEEK_END);
                pos = ftell(f);
            } else if (fseek(f, pos, SEEK_SET) == 0) {
                while ((c = fgetc(f)) != EOF) {
                    pos++;
                    if (c == '\n' || c == '\r') {
                        pending[have] = 0;
                        if (have)
                            run_line(&s, pending);
                        have = 0;
                    } else if (have < sizeof pending - 1) {
                        pending[have++] = (char)c;
                    }
                }
            }
            fclose(f);
        } else if (pos < 0) {
            pos = 0;                           /* made later: read it all */
        }
        Sleep(250);
    }
    return 0;
}

void xbox_MemScanStart(void)
{
    static int started;
    const char *p = recomp_env(RENV_MEMSCAN);
    HANDLE h;

    if (started || !p || !*p || !strcmp(p, "0"))
        return;
    started = 1;
    snprintf(s_path, sizeof s_path, "%s", strcmp(p, "1") ? p : "memscan.txt");
    snprintf(s_out_path, sizeof s_out_path, "%s.out", s_path);
    h = CreateThread(NULL, 0, memscan_thread, NULL, 0, NULL);
    if (h) {
        CloseHandle(h);
        fprintf(stderr, "[MEMSCAN] running the lines appended to %s on guest RAM "
                        "0x%08X-0x%08X; answers also in %s\n", s_path, MEMSCAN_LO,
                (unsigned)g_xbox_total_ram, s_out_path);
    }
}

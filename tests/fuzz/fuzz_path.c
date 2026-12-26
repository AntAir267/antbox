/*
 * fuzz_path - the kernel's file name translation (src/kernel/kernel_path.c,
 * POSIX): any name a title passes to NtCreateFile and friends ("D:\...",
 * "\Device\Harddisk0\Partition1\...", "T:\...", "Z:\...", anything) into a
 * host path in a MAX_PATH buffer and a smaller one. Game and save roots are
 * scratch folders under /tmp.
 *
 */
#include "fuzz.h"
#include "kernel.h"

#include <stdarg.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* What the kernel library has elsewhere. */
void xbox_log(int level, const char *subsystem, const char *fmt, ...)
{
    (void)level; (void)subsystem; (void)fmt;
}
const char *xbox_LookupSymbolicLink(const char *link) { (void)link; return NULL; }

static int s_init;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static char game[256], save[256];
    char *name, out[MAX_PATH], small[24];

    if (!s_init) {
        snprintf(game, sizeof game, "/tmp/fuzz_path.%d/game", (int)getpid());
        snprintf(save, sizeof save, "/tmp/fuzz_path.%d/save", (int)getpid());
        mkdir(game, 0700);
        {
            char top[256];
            snprintf(top, sizeof top, "/tmp/fuzz_path.%d", (int)getpid());
            mkdir(top, 0700);
        }
        mkdir(game, 0700);
        mkdir(save, 0700);
        xbox_path_init(game, save);
        s_init = 1;
    }
    if (size > 4096)
        return 0;
    name = (char *)malloc(size + 1);
    if (!name)
        return 0;
    memcpy(name, data, size);
    name[size] = 0;
    (void)xbox_translate_path(name, out, sizeof out);
    (void)xbox_translate_path(name, small, sizeof small);
    (void)xbox_path_tree(name);
    (void)xbox_path_cache_partition(name);
    free(name);
    return 0;
}

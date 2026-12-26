/*
 * The stub game's host program: the runtime brought up as a game's main.c brings it up (the order
 * of the Linux ports' main.c), then the recompiled stub (stub.asm) run from its XBE entry point.
 * tests/stubgame/run.sh builds and checks it; tools/ci/win.sh builds it for Windows.
 *
 *   stubgame --game-dir DIR --save-dir DIR
 *
 * DIR/default.xbe is the stub's XBE (tests/stubgame/mkxbe.py). The stub writes its result to
 * <save dir>/TDATA/stub_result.txt and ends with HalReturnToFirmware.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>                 /* _mkdir */
#include "platform/recomp_utf8_args.h"
#endif

#include <xbox/xboxrecomp.h>
#include "video/video_player.h"     /* xbox_HostWindowMain */
#include "platform/recomp_restart.h" /* recomp_restart_init */

extern RECOMP_TLS uint32_t g_esp;
extern ptrdiff_t g_xbox_mem_offset;
extern void xbe_entry_point(void);
int recomp_dispatch_init(void);

static char s_game_dir[PATH_MAX];
static char s_save_dir[PATH_MAX];
static char s_xbe_path[PATH_MAX + 16];

/* POSIX's names for what the Windows C library spells differently. */
static void make_dir(const char *path)
{
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0755);
#endif
}

static void env_default(const char *name, const char *value)
{
#ifdef _WIN32
    if (!getenv(name))
        _putenv_s(name, value);
#else
    setenv(name, value, 0);
#endif
}

static int is_absolute(const char *path)
{
#ifdef _WIN32
    if (path[0] == '\\' || (path[0] && path[1] == ':'))
        return 1;
#endif
    return path[0] == '/';
}

static void *load_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    void *data = NULL;
    long n;

    if (!f) {
        fprintf(stderr, "stubgame: cannot open %s (%s)\n", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0
            && (data = malloc((size_t)n)) && fread(data, 1, (size_t)n, f) == (size_t)n) {
        *size = (size_t)n;
    } else {
        free(data);
        data = NULL;
    }
    fclose(f);
    return data;
}

static int boot_and_run(void)
{
    size_t xbe_size = 0;
    void *xbe = load_file(s_xbe_path, &xbe_size);

    if (!xbe)
        return 1;
    if (!xbox_MemoryLayoutInit(xbe, xbe_size)) {
        fprintf(stderr, "stubgame: memory layout init failed\n");
        free(xbe);
        return 1;
    }
    g_xbox_mem_offset = xbox_GetMemoryOffset();
    xbox_kernel_init();
    make_dir(s_save_dir);
    xbox_path_init(s_game_dir, s_save_dir);
    xbox_kernel_bridge_init();
    g_esp = XBOX_STACK_TOP;
    if (!recomp_dispatch_init())
        fprintf(stderr, "stubgame: flat dispatch unavailable, using the binary search\n");

    fprintf(stderr, "stubgame: starting the XBE entry point\n");
    xbe_entry_point();

    /* Not reached: the stub ends with HalReturnToFirmware, which exits. */
    fprintf(stderr, "stubgame: the entry point returned\n");
    xbox_kernel_shutdown();
    xbox_MemoryLayoutShutdown();
    free(xbe);
    return 3;
}

static void absolute(char *out, size_t n, const char *path)
{
    char cwd[PATH_MAX];

    if (is_absolute(path) || !getcwd(cwd, sizeof cwd))
        snprintf(out, n, "%s", path);
    else
        snprintf(out, n, "%s/%s", cwd, path);
}

int main(int argc, char **argv)
{
    const char *game = ".", *save = "save";
    int i;

#ifdef _WIN32
    recomp_win_utf8_args(&argc, &argv);
#endif
    recomp_restart_init(argc, argv);
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--game-dir") && i + 1 < argc)
            game = argv[++i];
        else if (!strcmp(argv[i], "--save-dir") && i + 1 < argc)
            save = argv[++i];
        else {
            fprintf(stderr, "usage: %s [--game-dir DIR] [--save-dir DIR]\n", argv[0]);
            return 2;
        }
    }
    absolute(s_game_dir, sizeof s_game_dir, game);
    absolute(s_save_dir, sizeof s_save_dir, save);
    snprintf(s_xbe_path, sizeof s_xbe_path, "%s/default.xbe", s_game_dir);

    /* The push-buffer executor draws the frames; no window unless asked for. */
    env_default("RECOMP_PB_EXEC", "1");
    env_default("RECOMP_HEADLESS", "1");
    return xbox_HostWindowMain(boot_and_run);
}

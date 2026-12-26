/*
 * recomp_restart.c - see recomp_restart.h.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE                     /* cpu_set_t */
#endif
#include "recomp_restart.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <limits.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <sched.h>
#define RESTART_AFFINITY 1
static cpu_set_t s_cpus;                /* the process's, before any pin */
static int       s_have_cpus;
#endif
extern char **environ;
#endif

static int    s_argc;
static char **s_argv;
static char **s_envp;
static char   s_cwd[2048];
static int    s_ready;
static volatile int s_requested;
static void (*s_hook)(void);
static int    s_out_fd = -1, s_err_fd = -1;  /* recomp_restart_stdio */
/* The window's display: told by the video layer, passed to the next run in
 * RECOMP_RESTART_DISPLAY (recomp_restart_setenv), and taken out again at the
 * start. */
#define RESTART_DISPLAY "RECOMP_RESTART_DISPLAY"
static int    s_prev_display = -1;      /* the last run's, in a restart */
/* recomp_restart_set_program / recomp_restart_setenv: another program to
 * start, and entries on top of the environment as given. */
static char  *s_program;
#define RESTART_EXTRA_MAX 8
static char  *s_extra[RESTART_EXTRA_MAX];
static int    s_nextra;
#if defined(_WIN32)
static wchar_t *s_wenv;                 /* the environment block as given */
static wchar_t  s_wcwd[2048];
#define RESTART_PARENT_W L"RECOMP_RESTART_PARENT"
static unsigned long s_waited_ms;       /* for the parent of a restart */
static int s_waited = -1;               /* -1 not a restart, 1 gone, 0 still there */
#endif

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d)
        memcpy(d, s, n);
    return d;
}

static char **dup_vec(char **v, int n)
{
    char **d = (char **)calloc((size_t)n + 1, sizeof *d);
    int i;
    if (!d)
        return NULL;
    for (i = 0; i < n; i++)
        if (!(d[i] = dup_str(v[i] ? v[i] : "")))
            return NULL;
    return d;
}

#if !defined(_WIN32) && !defined(__ANDROID__)
/* The executable itself: argv[0] may be a bare name found on PATH. Read once,
 * at the start (recomp_restart_init): once the file is replaced, the link
 * names "<path> (deleted)", while the path as it was has the new file. */
static const char *exe_path(void)
{
    static char path[PATH_MAX];
    if (path[0])
        return path;
#if defined(__APPLE__)
    uint32_t n = sizeof path;
    if (_NSGetExecutablePath(path, &n) == 0)
        return path;
    path[0] = 0;
#else
    ssize_t n = readlink("/proc/self/exe", path, sizeof path - 1);
    if (n > 0) {
        path[n] = 0;
        return path;
    }
#endif
    return s_argv[0];
}
#endif

#if !defined(_WIN32) && !defined(__ANDROID__)
/* An AppImage (Linux): the program runs from the image's mount
 * (/tmp/.mount_XXX/usr/bin/...), which the image's runtime keeps only while
 * the process it started lives on unchanged. After an exec of the program
 * itself the mount is gone (the first restart works, the files it reads
 * later and a second restart do not: /proc/self/exe then names a path that
 * is not there). So a restart starts the image file again, in place: the
 * runtime mounts it afresh. Its arguments as the runtime got them (ARGV0
 * for the name), and the environment without what the runtime and AppRun
 * set for the old mount: APPIMAGE, APPDIR, ARGV0, OWD, and every entry of a
 * list (LD_LIBRARY_PATH, PATH, XDG_DATA_DIRS, ...) under the old APPDIR;
 * they set them again. */
static const char *s_exe;               /* NULL: the program itself */
static char **s_exec_argv, **s_exec_envp;

static int under(const char *path, const char *dir, size_t n)
{
    return n && !strncmp(path, dir, n) && (path[n] == '/' || path[n] == 0);
}

static char *drop_entries(const char *kv, const char *dir)
{
    const char *eq = strchr(kv, '='), *p;
    size_t n = strlen(dir), keep = 0;
    char *out;

    if (!eq || !strstr(eq + 1, dir))
        return dup_str(kv);
    out = (char *)malloc(strlen(kv) + 1);
    if (!out)
        return NULL;
    memcpy(out, kv, (size_t)(eq - kv) + 1);
    keep = (size_t)(eq - kv) + 1;
    for (p = eq + 1; ; ) {
        const char *end = strchr(p, ':');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        char item[4096];
        if (len < sizeof item) {
            memcpy(item, p, len);
            item[len] = 0;
            if (len && !under(item, dir, n)) {
                if (keep > (size_t)(eq - kv) + 1)
                    out[keep++] = ':';
                memcpy(out + keep, item, len);
                keep += len;
            }
        }
        if (!end)
            break;
        p = end + 1;
    }
    out[keep] = 0;
    if (keep == (size_t)(eq - kv) + 1) {    /* nothing left: the variable goes */
        free(out);
        return dup_str("");
    }
    return out;
}

static void plan_appimage(void)
{
    const char *img = getenv("APPIMAGE"), *dir = getenv("APPDIR"), *a0 = getenv("ARGV0");
    int i, n = 0;

    if (!img || !*img || access(img, X_OK) != 0)
        return;
    s_exec_argv = (char **)calloc((size_t)s_argc + 1, sizeof *s_exec_argv);
    while (s_envp[n])
        n++;
    s_exec_envp = (char **)calloc((size_t)n + 1, sizeof *s_exec_envp);
    if (!s_exec_argv || !s_exec_envp)
        return;
    s_exec_argv[0] = dup_str(a0 && *a0 ? a0 : img);
    for (i = 1; i < s_argc; i++)
        s_exec_argv[i] = s_argv[i];
    for (i = 0, n = 0; s_envp[i]; i++) {
        const char *kv = s_envp[i];
        char *v;
        if (!strncmp(kv, "APPIMAGE=", 9) || !strncmp(kv, "APPDIR=", 7) || !strncmp(kv, "ARGV0=", 6)
            || !strncmp(kv, "OWD=", 4))
            continue;
        v = dir && *dir ? drop_entries(kv, dir) : dup_str(kv);
        if (v && *v)
            s_exec_envp[n++] = v;
    }
    s_exe = dup_str(img);
    {
        /* A working folder inside the old mount is gone too: the one the
         * image was started from (OWD), as the runtime gives it. */
        const char *owd = getenv("OWD");
        if (dir && *dir && under(s_cwd, dir, strlen(dir)) && owd && *owd)
            snprintf(s_cwd, sizeof s_cwd, "%s", owd);
    }
}
#endif

/* The length of a "NAME=value" entry's name (to the '='). */
static size_t env_name_len(const char *kv)
{
    const char *eq = strchr(kv, '=');
    return eq ? (size_t)(eq - kv) : strlen(kv);
}

#if !defined(_WIN32) && !defined(__ANDROID__)
/* An entry of the environment as given that an added one replaces. */
static int env_replaced(const char *kv)
{
    size_t n = env_name_len(kv);
    int i;
    for (i = 0; i < s_nextra; i++)
        if (env_name_len(s_extra[i]) == n && !strncmp(kv, s_extra[i], n))
            return 1;
    return 0;
}

/* What the exec starts: the program (this one, the AppImage, or the program
 * set by recomp_restart_set_program), its arguments and its environment with
 * the added entries. Built once, at the restart or for the tests. */
static const char *s_built_exe;
static char **s_built_argv, **s_built_envp;

static void build_exec(void)
{
    char **argv = s_exe ? s_exec_argv : s_argv;
    char **envp = s_exe ? s_exec_envp : s_envp;
    int i, n = 0, argc = 0;

    s_built_exe = s_exe ? s_exe : exe_path();
    s_built_argv = argv;
    if (s_program && *s_program && !s_exe) {
        while (argv && argv[argc])
            argc++;
        s_built_argv = (char **)calloc((size_t)argc + 2, sizeof *s_built_argv);
        if (s_built_argv) {
            s_built_argv[0] = s_program;
            for (i = 1; i < argc; i++)
                s_built_argv[i] = argv[i];
        } else {
            s_built_argv = argv;
        }
        s_built_exe = s_program;
    } else if (s_program && *s_program && s_exe) {
        /* The AppImage starts again and its AppRun picks the program. */
        static char pick[512];
        const char *base = strrchr(s_program, '/');
        snprintf(pick, sizeof pick, "RECOMP_LAUNCH_PROGRAM=%s", base ? base + 1 : s_program);
        recomp_restart_setenv(pick);
    }
    s_built_envp = envp;
    if (s_nextra) {
        while (envp && envp[n])
            n++;
        s_built_envp = (char **)calloc((size_t)n + (size_t)s_nextra + 1, sizeof *s_built_envp);
        if (s_built_envp) {
            int k = 0;
            for (i = 0; i < n; i++)
                if (!env_replaced(envp[i]))
                    s_built_envp[k++] = envp[i];
            for (i = 0; i < s_nextra; i++)
                if (s_extra[i][env_name_len(s_extra[i])] == '=' &&
                    s_extra[i][env_name_len(s_extra[i]) + 1])
                    s_built_envp[k++] = s_extra[i];
        } else {
            s_built_envp = envp;
        }
    }
}
#endif

/* The last atexit handler to run (the first registered). */
static void restart_at_exit(void)
{
#if defined(_WIN32)
    static volatile LONG started;
#endif
    if (!s_requested || !s_ready)
        return;
#if defined(_WIN32)
    /* Once: recomp_restart_before_exit_process may have done it already. */
    if (InterlockedExchange(&started, 1))
        return;
#endif
    fflush(NULL);
#if defined(_WIN32)
    {
        /* No handle of this run goes along (as the exec's close-on-exec
         * elsewhere): an inherited log file kept the new run from moving the
         * last run's log aside, and nothing of the title's should outlive it.
         * The new process is told this one's id (RECOMP_RESTART_PARENT,
         * added to the environment as given and taken out again by
         * recomp_restart_init) and waits for it to be gone before it looks
         * at anything: Windows has no exec in place, and this process is
         * still there, with its files, until the last handler returns. */
        STARTUPINFOW si;
        PROCESS_INFORMATION pi;
        wchar_t *cmd = _wcsdup(GetCommandLineW());
        wchar_t *env = NULL, var[128];
        size_t len = 0, vlen;

        wchar_t wprog[MAX_PATH], wextra[RESTART_EXTRA_MAX][1024];
        size_t extra_len = 0;
        int i;

        swprintf(var, 64, L"%ls=%lu", RESTART_PARENT_W, (unsigned long)GetCurrentProcessId());
        vlen = wcslen(var) + 1;
        /* recomp_restart_setenv's entries, wide; a variable they name is
         * left out of the block as given. */
        for (i = 0; i < s_nextra; i++) {
            if (!MultiByteToWideChar(CP_UTF8, 0, s_extra[i], -1, wextra[i], 1024))
                wextra[i][0] = 0;
            extra_len += wcslen(wextra[i]) + 1;
        }
        if (s_wenv) {
            const wchar_t *p = s_wenv;
            while (*p)
                p += wcslen(p) + 1;
            len = (size_t)(p - s_wenv);
        }
        env = (wchar_t *)malloc((len + vlen + extra_len + 1) * sizeof *env);
        if (env) {
            size_t at = 0;
            const wchar_t *p = s_wenv;
            while (p && *p) {
                size_t pl = wcslen(p) + 1, j;
                int drop = 0;
                for (j = 0; j < (size_t)s_nextra && !drop; j++) {
                    const wchar_t *eq = wcschr(wextra[j], L'=');
                    size_t nl = eq ? (size_t)(eq - wextra[j]) : 0;
                    drop = nl && !_wcsnicmp(p, wextra[j], nl) && p[nl] == L'=';
                }
                if (!drop) {
                    memcpy(env + at, p, pl * sizeof *env);
                    at += pl;
                }
                p += pl;
            }
            for (i = 0; i < s_nextra; i++) {
                const wchar_t *eq = wcschr(wextra[i], L'=');
                if (eq && eq[1]) {
                    size_t el = wcslen(wextra[i]) + 1;
                    memcpy(env + at, wextra[i], el * sizeof *env);
                    at += el;
                }
            }
            memcpy(env + at, var, vlen * sizeof *env);
            env[at + vlen] = 0;
        }
        if (!s_program || !MultiByteToWideChar(CP_UTF8, 0, s_program, -1, wprog, MAX_PATH))
            wprog[0] = 0;
        memset(&si, 0, sizeof si);
        si.cb = sizeof si;
        /* Another program (recomp_restart_set_program): named as the
         * application; the command line keeps this run's arguments. */
        if (cmd && env && CreateProcessW(wprog[0] ? wprog : NULL, cmd, NULL, NULL, FALSE,
                                         CREATE_UNICODE_ENVIRONMENT,
                                         env, s_wcwd[0] ? s_wcwd : NULL, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            fprintf(stderr, "[RESTART] the program could not be started again (error %lu)\n",
                    (unsigned long)GetLastError());
            fflush(stderr);
        }
        free(env);
        free(cmd);
    }
#elif !defined(__ANDROID__)
    {
        int fd, max = (int)sysconf(_SC_OPEN_MAX);
        const char *exe;

        /* What this run opened (the log, devices, sockets) does not go
         * along: closed by the exec, not here, where other threads still
         * run. */
        if (max < 0 || max > 65536)
            max = 65536;
        for (fd = 3; fd < max; fd++) {
            int fl = fcntl(fd, F_GETFD);
            if (fl >= 0)
                fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
        }
        if (s_cwd[0] && chdir(s_cwd) != 0)
            fprintf(stderr, "[RESTART] cannot go back to %s\n", s_cwd);
        /* The streams' own destinations, not the log capture's pipes. */
        if (s_err_fd >= 0)
            dup2(s_err_fd, 2);
        if (s_out_fd >= 0)
            dup2(s_out_fd, 1);
        build_exec();                   /* this program, the AppImage, or another */
        exe = s_built_exe;
        /* The frametime sampler pthread_kill()s guest threads with SIGPROF.
         * A SIGPROF still pending here would survive the exec and kill the
         * new program (default action) before it installs its handler.
         * Ignoring it discards anything pending, and an ignored signal stays
         * ignored across execve until the new run's sampler sets its own
         * handler (TD2002 on the Deck, exit 155). */
        signal(SIGPROF, SIG_IGN);
#if defined(RESTART_AFFINITY)
        /* The mask of the thread that calls exit() stays across the exec, and
         * a title's own launch exits on a guest thread, pinned to one core:
         * the whole next run would share it. (A nice value stays too, but
         * only RECOMP_DEBUG=thread_prio sets one.) */
        if (s_have_cpus)
            sched_setaffinity(0, sizeof s_cpus, &s_cpus);
#endif
        execve(exe, s_built_argv, s_built_envp);
#if defined(__linux__)
        /* Its file is gone from the path: this still opens the one running. */
        if (exe == exe_path())
            execve("/proc/self/exe", s_built_argv, s_built_envp);
#endif
        fprintf(stderr, "[RESTART] the program could not be started again (%s)\n", exe);
        fflush(stderr);
    }
#endif
}

void recomp_restart_init(int argc, char **argv)
{
    int n = 0;

    if (s_ready || argc < 1 || !argv)
        return;
    s_argc = argc;
    s_argv = dup_vec(argv, argc);
    {
        /* A restart's display (RECOMP_RESTART_DISPLAY): kept for the video
         * layer, and taken out before the environment is kept, so it is
         * never passed on as if the user had set it. */
        const char *d = getenv(RESTART_DISPLAY);
        if (d && *d) {
            s_prev_display = atoi(d);
            if (s_prev_display < 0)
                s_prev_display = -1;
        }
        if (d) {
#if defined(_WIN32)
            _putenv_s(RESTART_DISPLAY, "");
            SetEnvironmentVariableA(RESTART_DISPLAY, NULL);
#else
            unsetenv(RESTART_DISPLAY);
#endif
        }
    }
#if defined(_WIN32)
    {
        /* Started by a restart: wait for the process that started this one
         * to end (it is in its last exit handler), so two runs never hold
         * the save folder at once; then the variable goes, before the
         * environment is kept for the next restart. */
        wchar_t v[32];
        DWORD got = GetEnvironmentVariableW(RESTART_PARENT_W, v, 32);
        if (got > 0 && got < 32) {
            DWORD pid = (DWORD)wcstoul(v, NULL, 10), t0 = GetTickCount();
            HANDLE h = pid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : NULL;
            s_waited = 1;
            if (h) {
                s_waited = WaitForSingleObject(h, 20000) == WAIT_OBJECT_0;
                CloseHandle(h);
            }
            s_waited_ms = GetTickCount() - t0;
            _wputenv_s(RESTART_PARENT_W, L"");     /* the CRT's copy and the process's */
            SetEnvironmentVariableW(RESTART_PARENT_W, NULL);
        }
    }
    {
        const wchar_t *env = GetEnvironmentStringsW(), *p = env;
        size_t len;
        if (env) {
            while (*p)
                p += wcslen(p) + 1;
            len = (size_t)(p - env) + 1;
            s_wenv = (wchar_t *)malloc(len * sizeof *s_wenv);
            if (s_wenv)
                memcpy(s_wenv, env, len * sizeof *s_wenv);
            FreeEnvironmentStringsW((LPWCH)env);
        }
        if (!GetCurrentDirectoryW(2048, s_wcwd))
            s_wcwd[0] = 0;
        if (!GetCurrentDirectoryA(sizeof s_cwd, s_cwd))
            s_cwd[0] = 0;
        s_envp = (char **)calloc(1, sizeof *s_envp);
        (void)n;
    }
#else
    while (environ && environ[n])
        n++;
    s_envp = dup_vec(environ, n);
    if (!getcwd(s_cwd, sizeof s_cwd))
        s_cwd[0] = 0;
#endif
    if (!s_argv || !s_envp)
        return;
#if !defined(_WIN32) && !defined(__ANDROID__)
    plan_appimage();
    (void)exe_path();
#endif
#if defined(RESTART_AFFINITY)
    s_have_cpus = sched_getaffinity(0, sizeof s_cpus, &s_cpus) == 0;
#endif
    s_ready = 1;
    atexit(restart_at_exit);
}

void recomp_restart_before_exit_process(void)
{
#if defined(_WIN32)
    restart_at_exit();
#endif
}

const char *recomp_restart_note(void)
{
#if defined(_WIN32)
    static char note[160];
    if (s_waited < 0)
        return "";
    snprintf(note, sizeof note, s_waited
             ? "[RESTART] started by a restart: the run before ended %lu ms after this one began\n"
             : "[RESTART] started by a restart: the run before was still there after %lu ms; going on\n",
             s_waited_ms);
    return note;
#else
    return "";
#endif
}

int recomp_restart_available(void)
{
    return s_ready || s_hook != NULL;
}

void recomp_restart_set_hook(void (*fn)(void))
{
    s_hook = fn;
}

void recomp_restart_set_program(const char *exe)
{
    free(s_program);
    s_program = exe && *exe ? dup_str(exe) : NULL;
#if defined(__ANDROID__)
    if (s_program)
        fprintf(stderr, "[RESTART] starting another program is not done on Android: %s\n",
                s_program);
#endif
}

void recomp_restart_setenv(const char *kv)
{
    size_t n;
    int i;

    if (!kv || !*kv || !strchr(kv, '='))
        return;
    n = env_name_len(kv);
    for (i = 0; i < s_nextra; i++)
        if (env_name_len(s_extra[i]) == n && !strncmp(kv, s_extra[i], n)) {
            free(s_extra[i]);
            s_extra[i] = dup_str(kv);
            return;
        }
    if (s_nextra < RESTART_EXTRA_MAX)
        s_extra[s_nextra++] = dup_str(kv);
}

void recomp_restart_stdio(int out_fd, int err_fd)
{
    s_out_fd = out_fd;
    s_err_fd = err_fd;
}

void recomp_restart_request(const char *why)
{
    fprintf(stderr, "[RESTART] asked for: %s\n", why && *why ? why : "(no reason given)");
    if (s_hook) {
        s_hook();
        return;
    }
    s_requested = 1;
}

int recomp_restart_requested(void)
{
    return s_requested;
}

void recomp_restart_cancel(void)
{
    s_requested = 0;
}

static void (*s_quit_hook)(void);

void recomp_quit_set_hook(void (*fn)(void))
{
    s_quit_hook = fn;
}

void recomp_restart_set_display(int display)
{
    char kv[48];
    /* An entry on top of the environment as given (recomp_restart_setenv);
     * "NAME=" alone keeps it out. */
    if (display >= 0)
        snprintf(kv, sizeof kv, "%s=%d", RESTART_DISPLAY, display);
    else
        snprintf(kv, sizeof kv, "%s=", RESTART_DISPLAY);
    recomp_restart_setenv(kv);
}

int recomp_restart_display(void)
{
    return s_prev_display;
}

void recomp_quit_request(const char *why)
{
    fprintf(stderr, "[QUIT] asked for: %s\n", why && *why ? why : "(no reason given)");
    if (s_quit_hook)
        s_quit_hook();
}

void recomp_restart_target(const char **exe, char ***argv, char ***envp)
{
#if !defined(_WIN32) && !defined(__ANDROID__)
    build_exec();
    if (exe) *exe = s_built_exe;
    if (argv) *argv = s_built_argv;
    if (envp) *envp = s_built_envp;
#else
    if (exe) *exe = NULL;
    if (argv) *argv = s_argv;
    if (envp) *envp = s_envp;
#endif
}

void recomp_restart_snapshot(int *argc, char ***argv, char ***envp, const char **cwd)
{
    if (argc) *argc = s_argc;
    if (argv) *argv = s_argv;
    if (envp) *envp = s_envp;
    if (cwd)  *cwd = s_cwd;
}

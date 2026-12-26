/* restart: recomp_restart.h. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "recomp_restart.h"
#include "recomp_instance.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#include <process.h>
#define getpid _getpid
static void set_env(const char *k, const char *v) { _putenv_s(k, v); }
#else
#include <unistd.h>
static void set_env(const char *k, const char *v) { setenv(k, v, 1); }
#endif
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>

/* A title's own launch: the thread that calls exit() is a guest thread,
 * pinned to one core. The status is seen only if no second life comes. */
static void *pinned_exit(void *arg)
{
    cpu_set_t one;
    int c = 0;
    (void)arg;
    sched_getaffinity(0, sizeof one, &one);
    while (!CPU_ISSET(c, &one))
        c++;
    CPU_ZERO(&one);
    CPU_SET(c, &one);
    if (sched_setaffinity(0, sizeof one, &one) != 0)
        exit(6);
    recomp_restart_request("the pinned test's first life");
    exit(5);
}
#endif

static int failures;
#define CHECK(what, cond) do { \
    if (!(cond)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, what); failures++; } \
} while (0)

static void later_handler(void)
{
    /* Registered after recomp_restart_init, so it runs before the restart:
     * a program's own shutdown work is done by then. */
    FILE *f = fopen("restart_order.txt", "a");
    if (f) { fputs("shutdown\n", f); fclose(f); }
}

int main(int argc, char **argv)
{
    recomp_restart_init(argc, argv);
    atexit(later_handler);

    if (argc >= 2 && !strcmp(argv[1], "snapshot")) {
        int ac = 0;
        char **av = NULL, **env = NULL;
        const char *cwd = NULL;
        int i, found = 0;

        CHECK("available", recomp_restart_available());
        CHECK("not asked for", !recomp_restart_requested());
        /* What the program does to itself after the start is not in it. */
        set_env("RESTART_TEST_LATER", "1");
        argv[1] = "changed";
        recomp_restart_snapshot(&ac, &av, &env, &cwd);
        CHECK("argument count", ac == argc);
        CHECK("the arguments as given", av && !strcmp(av[1], "snapshot") && !strcmp(av[2], "a b")
                                        && av[ac] == NULL);
        CHECK("a directory", cwd && *cwd);
#if !defined(_WIN32)
        for (i = 0; env && env[i]; i++)
            if (!strncmp(env[i], "RESTART_TEST_LATER=", 19))
                found = 1;
        CHECK("the environment as given", env && !found);
#else
        (void)i; (void)found;
#endif
        recomp_restart_request("a test");
        CHECK("asked for", recomp_restart_requested());
        recomp_restart_cancel();
        CHECK("taken back", !recomp_restart_requested());
        printf(failures ? "%d FAILED\n" : "ok\n", failures);
        return failures ? 1 : 0;       /* exits without restarting */
    }

    /* An AppImage (recomp_restart.c, plan_appimage): what the exec would
     * start, from a made environment of the runtime's (CMakeLists.txt). */
    if (argc >= 2 && !strcmp(argv[1], "appimage")) {
        const char *exe;
        char **av, **ev;
        int i, has_dir = 0, has_img = 0;
        const char *ld = NULL, *path = NULL, *xdg = NULL;
        /* The runtime's variables come from the test's environment (as
         * the runtime sets them before the program starts); APPIMAGE is
         * this test's own file. */
        recomp_restart_target(&exe, &av, &ev);
        CHECK("the image file is started again", exe && getenv("APPIMAGE") && !strcmp(exe, getenv("APPIMAGE")));
        CHECK("named as its runtime was", av && !strcmp(av[0], "./Takedawn.AppImage"));
        CHECK("the arguments come along", av[1] && !strcmp(av[1], "appimage") && av[2] && !strcmp(av[2], "x y"));
        for (i = 0; ev && ev[i]; i++) {
            has_dir |= !strncmp(ev[i], "APPDIR=", 7) || !strncmp(ev[i], "ARGV0=", 6) || !strncmp(ev[i], "OWD=", 4);
            has_img |= !strncmp(ev[i], "APPIMAGE=", 9);
            if (!strncmp(ev[i], "LD_LIBRARY_PATH=", 16)) ld = ev[i] + 16;
            if (!strncmp(ev[i], "PATH=", 5)) path = ev[i] + 5;
            if (!strncmp(ev[i], "XDG_DATA_DIRS=", 14)) xdg = ev[i];
        }
        CHECK("without the runtime's variables", !has_dir && !has_img);
        CHECK("the old mount out of the library path", ld && !strcmp(ld, "/opt/lib"));
        CHECK("and out of PATH", path && !strcmp(path, "/usr/bin:/bin"));
        CHECK("a list of only the old mount goes", xdg == NULL);
        printf(failures ? "%d FAILED\n" : "ok (appimage)\n", failures);
        return failures ? 1 : 0;
    }

    /* The same, done: the first life restarts, the second is the image
     * file started again (this test) with the runtime's variables gone. */
    if (argc == 3 && !strcmp(argv[1], "appimage-real")) {
        FILE *f = fopen(argv[2], "r");
        const char *ld = getenv("LD_LIBRARY_PATH");
        if (!f) {
            f = fopen(argv[2], "w");
            if (!f)
                return 2;
            fclose(f);
            recomp_restart_request("the AppImage test's first life");
            return 0;
        }
        fclose(f);
        remove(argv[2]);
        CHECK("second life: named as the runtime was", !strcmp(argv[0], "./Takedawn.AppImage"));
        CHECK("second life: no old mount", !getenv("APPDIR") && !getenv("APPIMAGE") && !getenv("ARGV0"));
        CHECK("second life: library path without it", ld && !strcmp(ld, "/opt/lib"));
        printf(failures ? "%d FAILED\n" : "ok (appimage, restarted once)\n", failures);
        return failures ? 1 : 0;
    }

#if !defined(_WIN32)
    /* Another program, and entries on top of the environment as given
     * (recomp_restart_set_program / recomp_restart_setenv): what the exec
     * would start. RESTART_TEST_GIVEN comes from CMakeLists.txt. */
    if (argc >= 3 && !strcmp(argv[1], "program")) {
        const char *exe;
        char **av, **ev;
        int i, added = 0, replaced = 0, old = 0, gone = 0;
        recomp_restart_set_program(argv[2]);
        recomp_restart_setenv("RESTART_TEST_ADDED=1");
        recomp_restart_setenv("RESTART_TEST_GIVEN=replaced");
        recomp_restart_setenv("RESTART_TEST_GIVEN=replaced again");  /* the last one wins */
        recomp_restart_setenv("HOME=");                              /* taken out */
        recomp_restart_target(&exe, &av, &ev);
        CHECK("the other program is started", exe && !strcmp(exe, argv[2]));
        CHECK("named as itself", av && !strcmp(av[0], argv[2]));
        CHECK("this run's arguments", av[1] && !strcmp(av[1], "program") && av[3] && !strcmp(av[3], "x y"));
        for (i = 0; ev && ev[i]; i++) {
            added    |= !strcmp(ev[i], "RESTART_TEST_ADDED=1");
            replaced |= !strcmp(ev[i], "RESTART_TEST_GIVEN=replaced again");
            old      |= !strcmp(ev[i], "RESTART_TEST_GIVEN=given");
            gone     |= !strncmp(ev[i], "HOME=", 5);
        }
        CHECK("an added variable", added);
        CHECK("a given one replaced", replaced && !old);
        CHECK("an emptied one taken out", !gone);
        recomp_restart_set_program(NULL);
        recomp_restart_target(&exe, &av, &ev);
        CHECK("back to this program", exe && strcmp(exe, argv[2]) != 0);
        printf(failures ? "%d FAILED\n" : "ok (program)\n", failures);
        return failures ? 1 : 0;
    }

    /* The same, done: the first life restarts into the program named (this
     * test, by its full path) with a variable added; the second sees it. */
    if (argc == 4 && !strcmp(argv[1], "program-real")) {
        const char *seen = getenv("RESTART_TEST_ADDED");
        FILE *f = fopen(argv[2], "r");
        if (!f) {
            f = fopen(argv[2], "w");
            if (!f)
                return 2;
            fclose(f);
            recomp_restart_set_program(argv[3]);
            recomp_restart_setenv("RESTART_TEST_ADDED=from the first life");
            recomp_restart_request("the program test's first life");
            return 0;
        }
        fclose(f);
        remove(argv[2]);
        CHECK("second life: the added variable", seen && !strcmp(seen, "from the first life"));
        CHECK("second life: started as the program named", !strcmp(argv[0], argv[3]));
        printf(failures ? "%d FAILED\n" : "ok (program, restarted once)\n", failures);
        return failures ? 1 : 0;
    }
#endif

#if defined(__linux__)
    /* The next run has all the CPUs the first had, not the one core of the
     * thread that exited. */
    if (argc == 3 && !strcmp(argv[1], "pinned")) {
        FILE *f = fopen(argv[2], "r");
        cpu_set_t set;
        int first = 0;
        sched_getaffinity(0, sizeof set, &set);
        if (!f) {
            pthread_t t;
            if (CPU_COUNT(&set) < 2) {
                printf("skipped: one CPU allowed\n");
                return 0;
            }
            f = fopen(argv[2], "w");
            if (!f)
                return 2;
            fprintf(f, "%d\n", CPU_COUNT(&set));
            fclose(f);
            if (pthread_create(&t, NULL, pinned_exit, NULL) != 0)
                return 3;
            pthread_join(t, NULL);
            return 4;
        }
        if (fscanf(f, "%d", &first) != 1)
            first = -1;
        fclose(f);
        remove(argv[2]);
        printf("CPUs: first life %d, second life %d\n", first, CPU_COUNT(&set));
        CHECK("second life: every CPU of the first", CPU_COUNT(&set) == first);
        printf(failures ? "%d FAILED\n" : "ok (pinned, restarted once)\n", failures);
        return failures ? 1 : 0;
    }

    /* The program's file replaced ("new") or removed ("gone") while it runs.
     * Run on a copy (CMakeLists.txt). A failed exec ends with status 5. */
    if (argc == 4 && !strcmp(argv[1], "replaced")) {
        FILE *f = fopen(argv[2], "r");
        if (!f) {
            char cmd[2400], tmp[1100];
            f = fopen(argv[2], "w");
            if (!f)
                return 2;
            fclose(f);
            if (!strcmp(argv[3], "new")) {
                snprintf(tmp, sizeof tmp, "%s.new", argv[0]);
                snprintf(cmd, sizeof cmd, "cp '%s' '%s'", argv[0], tmp);
                if (system(cmd) != 0 || rename(tmp, argv[0]) != 0)
                    return 3;
            } else if (remove(argv[0]) != 0) {
                return 3;
            }
            recomp_restart_request("the replaced program's first life");
            return 5;
        }
        fclose(f);
        remove(argv[2]);
        printf("ok (%s, restarted once)\n", argv[3]);
        return 0;
    }
#endif

#if defined(_WIN32)
    /* ExitProcess, the kernel's way out, runs no atexit handler. The parent
     * starts the first life and waits for the second's line in the file. */
    if (argc == 3 && !strcmp(argv[1], "exitprocess")) {
        FILE *f;
        int i, lives = 0, ch;
        remove(argv[2]);
        if (_spawnl(_P_WAIT, argv[0], argv[0], "exitprocess-life", argv[2], NULL) != 0)
            return 2;
        for (i = 0; i < 300 && lives < 2; i++) {
            Sleep(100);
            lives = 0;
            if ((f = fopen(argv[2], "r")) != NULL) {
                while ((ch = fgetc(f)) != EOF)
                    lives += ch == '\n';
                fclose(f);
            }
        }
        Sleep(1000);                    /* a third would show by now */
        lives = 0;
        if ((f = fopen(argv[2], "r")) != NULL) {
            while ((ch = fgetc(f)) != EOF)
                lives += ch == '\n';
            fclose(f);
        }
        CHECK("one restart, and only one", lives == 2);
        printf(failures ? "%d FAILED\n" : "ok (ExitProcess, restarted once)\n", failures);
        return failures ? 1 : 0;
    }
    if (argc == 3 && !strcmp(argv[1], "exitprocess-life")) {
        FILE *f = fopen(argv[2], "r");
        int second = f != NULL;
        if (f)
            fclose(f);
        f = fopen(argv[2], "a");
        if (!f)
            return 2;
        fputs("life\n", f);
        fclose(f);
        if (second)
            return 0;
        recomp_restart_request("the ExitProcess test's first life");
        recomp_restart_before_exit_process();
        recomp_restart_before_exit_process();   /* a second exit path */
        ExitProcess(0);
    }
#endif

    if (argc == 3 && !strcmp(argv[1], "probe"))
        /* Another copy: 0 when it finds the lock held, as it should. */
        return recomp_instance_lock(argv[2], 0) == 0 ? 0 : 1;

    if (argc >= 4 && !strcmp(argv[1], "real")) {
        const char *mark = argv[2];
        FILE *f = fopen(mark, "r");
        if (!f) {
            char cmd[1200];
            /* First life: leave the mark, dirty the environment, restart. */
            f = fopen(mark, "w");
            if (!f)
                return 2;
            /* One copy per save root (recomp_instance.h): this one holds
             * it, another is refused, and the restart gets it back. */
            if (recomp_instance_lock(".", 0) != 1)
                return 3;
            snprintf(cmd, sizeof cmd, "\"%s\" probe .", argv[0]);
            if (system(cmd) != 0)
                return 4;
            fprintf(f, "%ld\n", (long)getpid());
            fclose(f);
            remove("restart_order.txt");
            set_env("RESTART_TEST_GIVEN", "changed by the first life");
            set_env("RESTART_TEST_LATER", "1");
            /* The window's display goes to the next run (the video layer
             * says it as the window closes). */
            CHECK("no display before a restart", recomp_restart_display() == -1);
            recomp_restart_set_display(1);
            recomp_restart_request("the test's first life");
            return 0;                   /* the ordinary exit: the restart follows */
        } else {
            long first = 0;
            const char *given = getenv("RESTART_TEST_GIVEN");
            FILE *o;
            char line[32] = "";
            if (fscanf(f, "%ld", &first) != 1)
                first = 0;
            fclose(f);
            remove(mark);
            CHECK("the argument came along", !strcmp(argv[3], "an argument"));
            CHECK("the environment as it was given", given && !strcmp(given, "given"));
            CHECK("not what the first life added", getenv("RESTART_TEST_LATER") == NULL);
            CHECK("the last window's display", recomp_restart_display() == 1);
            CHECK("and its variable taken out", getenv("RECOMP_RESTART_DISPLAY") == NULL);
#if !defined(_WIN32)
            CHECK("the same process", first == (long)getpid());
#else
            CHECK("another process on Windows", first != 0 && first != (long)getpid());
#endif
            o = fopen("restart_order.txt", "r");
            CHECK("the first life's shutdown ran before the restart",
                  o && fgets(line, sizeof line, o) && !strncmp(line, "shutdown", 8));
            if (o) fclose(o);
            CHECK("no second restart", !recomp_restart_requested());
            CHECK("the restart got the lock back", recomp_instance_lock(".", 5000) == 1);
            printf(failures ? "%d FAILED\n" : "ok (restarted once)\n", failures);
            return failures ? 1 : 0;
        }
    }
    printf("usage: restart_test snapshot ... | real <mark file> <argument>\n");
    return 2;
}

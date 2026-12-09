/*
 * NT delete on close (FileDispositionInformation), on every host.
 *
 * NT marks the file; its name stays until the last handle to it closes, and
 * DeleteFile=FALSE takes the mark back. The POSIX backend unlinked at once.
 * Halo 2 marks its cache maps, then probes them by name, and rebuilt its
 * 1.5 GB cache at every boot (Tiptup300/xboxrecomp-halo-2 40218a1c18, MIT).
 * The Win32 backend has the NT behaviour from the host already.
 *
 *   1. Marked: the name is still there while the handle is open.
 *   2. Marked, then taken back, then closed: the file stays.
 *   3. Marked and closed: the file is gone.
 *   4. Two handles, one marked: closing it leaves the file (the other is
 *      open); closing the other removes it.
 *   5. Two handles, marked through one and taken back through the other:
 *      the mark is the file's, so the file stays.
 *
 * Cross-platform: Win32 backend on Windows and Proton, POSIX elsewhere.
 */
#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#include <sys/stat.h>
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;
static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static void ansi(XBOX_ANSI_STRING *s, XBOX_OBJECT_ATTRIBUTES *oa, const char *path)
{
    s->Length = (USHORT)strlen(path);
    s->MaximumLength = (USHORT)(s->Length + 1);
    s->Buffer = (PCHAR)path;
    oa->RootDirectory = NULL;
    oa->ObjectName = s;
    oa->Attributes = 0x40;
}

/* GENERIC_READ|GENERIC_WRITE|DELETE|SYNCHRONIZE, share all, open-if. */
static HANDLE open_rw(const char *path)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    ansi(&name, &oa, path);
    if (!NT_SUCCESS(xbox_NtCreateFile(&h, 0xC0110000u, &oa, &ios, NULL, 0x80,
                                      7, XBOX_FILE_OPEN_IF, 0x60)))
        return NULL;
    return h;
}

static int exists(const char *path)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_FILE_NETWORK_OPEN_INFORMATION info;
    ansi(&name, &oa, path);
    return NT_SUCCESS(xbox_NtQueryFullAttributesFile(&oa, &info));
}

static void mark(HANDLE h, int on)
{
    XBOX_IO_STATUS_BLOCK ios;
    XBOX_FILE_DISPOSITION_INFORMATION d;
    memset(&d, 0, sizeof d);
    d.DeleteFile = (BOOLEAN)(on ? 1 : 0);
    xbox_NtSetInformationFile(h, &ios, &d, sizeof d, XboxFileDispositionInformation);
}

int main(void)
{
    char root[512];
    const char *f = "D:\\cache000.map";
    HANDLE a, b;

    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    {
        char tmp[MAX_PATH];
        unsigned n = 0;
        GetTempPathA(MAX_PATH, tmp);
        do snprintf(root, sizeof root, "%sdelclose-%lu-%u", tmp, (unsigned long)GetCurrentProcessId(), n);
        while (!CreateDirectoryA(root, NULL) && ++n < 1000);
        if (n == 1000) return 2;
    }
#else
    {
        /* In the build directory, not the shared /tmp. */
        char tmpl[] = "delcloseXXXXXX";
        char cwd[400];
        if (!mkdtemp(tmpl) || !getcwd(cwd, sizeof cwd)) return 2;
        snprintf(root, sizeof root, "%s/%s", cwd, tmpl);
    }
#endif
    xbox_path_init(root, root);

    printf("delete on close\n");
    a = open_rw(f);
    check(a != NULL, "create the file");
    mark(a, 1);
    check(exists(f), "1. marked: the name stays while the handle is open");
    mark(a, 0);
    xbox_NtClose(a);
    check(exists(f), "2. marked, taken back, closed: the file stays");

    a = open_rw(f);
    mark(a, 1);
    xbox_NtClose(a);
    check(!exists(f), "3. marked and closed: the file is gone");

    a = open_rw(f);
    b = open_rw(f);
    check(a && b, "two handles on one file");
    mark(a, 1);
    xbox_NtClose(a);
    check(exists(f), "4. one of two closed: the file stays");
    xbox_NtClose(b);
    check(!exists(f), "4. ...the other closed: the file is gone");

    a = open_rw(f);
    b = open_rw(f);
    mark(a, 1);
    mark(b, 0);
    xbox_NtClose(a);
    xbox_NtClose(b);
    check(exists(f), "5. marked through one, taken back through the other: stays");

    /* Leave nothing behind. */
    a = open_rw(f);
    mark(a, 1);
    xbox_NtClose(a);

    printf("kernel_delete_on_close: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}

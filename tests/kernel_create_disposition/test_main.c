/*
 * NtCreateFile's IoStatusBlock.Information says what the open did.
 *
 * NT (ZwCreateFile, and the Xbox kernel with it): FILE_SUPERSEDED 0,
 * FILE_OPENED 1, FILE_CREATED 2, FILE_OVERWRITTEN 3, from what happened to
 * the file, not from the disposition asked for. XAPI's CreateFile reads it:
 * OPEN_ALWAYS (FILE_OPEN_IF) on a file that was there, and CREATE_ALWAYS
 * (FILE_OVERWRITE_IF) on one that was there, set ERROR_ALREADY_EXISTS; a
 * title that asks GetLastError after them decides "new save" or "existing
 * save" from it. Both backends wrote 2 for FILE_CREATE and 1 for anything
 * else (MisterAlex95/Xrecomp 6e6a7c50, rtaranu/xboxrecomp 3663722e; MIT).
 *
 * And a directory opened with FILE_CREATE that is already there collides
 * (STATUS_OBJECT_NAME_COLLISION): XAPI's CreateDirectory turns that into
 * ERROR_ALREADY_EXISTS. The backends made it and opened it either way.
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
static void check(int ok, const char *what, const char *detail)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok && detail) printf(" -- %s", detail);
    putchar('\n');
    if (!ok) failures++;
}

enum { SUPERSEDED, OPENED, CREATED, OVERWRITTEN };

/* GENERIC_READ|GENERIC_WRITE|DELETE|SYNCHRONIZE, share all. Returns the
 * status; *info the Information it reported, *h the handle (closed by the
 * caller). */
static NTSTATUS create(const char *path, ULONG disposition, ULONG options,
                       ULONG_PTR *info, HANDLE *h)
{
    XBOX_ANSI_STRING s;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    NTSTATUS st;

    s.Length = (USHORT)strlen(path);
    s.MaximumLength = (USHORT)(s.Length + 1);
    s.Buffer = (PCHAR)path;
    oa.RootDirectory = NULL;
    oa.ObjectName = &s;
    oa.Attributes = 0x40;
    ios.Status = 0x12345678;
    ios.Information = 0xDEAD;
    *h = NULL;
    st = xbox_NtCreateFile(h, 0xC0110000u, &oa, &ios, NULL, 0x80, 7,
                           disposition, options);
    *info = ios.Information;
    return st;
}

static void write_byte(HANDLE h)
{
    XBOX_IO_STATUS_BLOCK ios;
    char c = 'x';
    xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, &c, 1, NULL);
}

/* One open: the status and Information it must report. */
static void expect(const char *path, ULONG disposition, ULONG options,
                   int want_info, const char *what)
{
    ULONG_PTR info = 0;
    HANDLE h = NULL;
    char detail[96];
    NTSTATUS st = create(path, disposition, options, &info, &h);

    snprintf(detail, sizeof detail, "status 0x%08X, Information %lu, expected %d",
             (unsigned)st, (unsigned long)info, want_info);
    check(NT_SUCCESS(st) && info == (ULONG_PTR)want_info, what, detail);
    if (h) {
        write_byte(h);              /* non-empty, so an overwrite is one */
        xbox_NtClose(h);
    }
}

int main(void)
{
    char root[512];
    const char *f = "C:\\disposition.sav";
    const char *d = "C:\\savedir";
    ULONG_PTR info;
    HANDLE h;
    NTSTATUS st;
    char detail[96];

    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    {
        char tmp[MAX_PATH];
        unsigned n = 0;
        GetTempPathA(MAX_PATH, tmp);
        do snprintf(root, sizeof root, "%sdispo-%lu-%u", tmp, (unsigned long)GetCurrentProcessId(), n);
        while (!CreateDirectoryA(root, NULL) && ++n < 1000);
        if (n == 1000) return 2;
    }
#else
    {
        /* In the build directory, not the shared /tmp. */
        char tmpl[] = "dispoXXXXXX";
        char cwd[400];
        if (!mkdtemp(tmpl) || !getcwd(cwd, sizeof cwd)) return 2;
        snprintf(root, sizeof root, "%s/%s", cwd, tmpl);
    }
#endif
    xbox_path_init(root, root);

    printf("NtCreateFile: Information\n");
    expect(f, XBOX_FILE_OPEN_IF, 0x40, CREATED, "FILE_OPEN_IF, absent: FILE_CREATED");
    expect(f, XBOX_FILE_OPEN_IF, 0x40, OPENED, "FILE_OPEN_IF, present: FILE_OPENED");
    expect(f, XBOX_FILE_OPEN, 0x40, OPENED, "FILE_OPEN: FILE_OPENED");
    expect(f, XBOX_FILE_OVERWRITE_IF, 0x40, OVERWRITTEN,
           "FILE_OVERWRITE_IF, present: FILE_OVERWRITTEN");
    expect(f, XBOX_FILE_OVERWRITE, 0x40, OVERWRITTEN, "FILE_OVERWRITE: FILE_OVERWRITTEN");
    expect(f, XBOX_FILE_SUPERSEDE, 0x40, SUPERSEDED, "FILE_SUPERSEDE, present: FILE_SUPERSEDED");

    st = create(f, XBOX_FILE_CREATE, 0x40, &info, &h);
    snprintf(detail, sizeof detail, "status 0x%08X", (unsigned)st);
    check(st == STATUS_OBJECT_NAME_COLLISION, "FILE_CREATE, present: a collision", detail);
    if (h) xbox_NtClose(h);

    {
        XBOX_ANSI_STRING s;
        XBOX_OBJECT_ATTRIBUTES oa;
        s.Length = (USHORT)strlen(f);
        s.MaximumLength = (USHORT)(s.Length + 1);
        s.Buffer = (PCHAR)f;
        oa.RootDirectory = NULL;
        oa.ObjectName = &s;
        oa.Attributes = 0x40;
        xbox_NtDeleteFile(&oa);
    }
    expect(f, XBOX_FILE_OVERWRITE_IF, 0x40, CREATED, "FILE_OVERWRITE_IF, absent: FILE_CREATED");
    {
        XBOX_ANSI_STRING s;
        XBOX_OBJECT_ATTRIBUTES oa;
        s.Length = (USHORT)strlen(f);
        s.MaximumLength = (USHORT)(s.Length + 1);
        s.Buffer = (PCHAR)f;
        oa.RootDirectory = NULL;
        oa.ObjectName = &s;
        oa.Attributes = 0x40;
        xbox_NtDeleteFile(&oa);
    }
    expect(f, XBOX_FILE_SUPERSEDE, 0x40, CREATED, "FILE_SUPERSEDE, absent: FILE_CREATED");

    printf("NtCreateFile: directories\n");
    expect(d, XBOX_FILE_CREATE, XBOX_FILE_DIRECTORY_FILE, CREATED,
           "directory FILE_CREATE, absent: FILE_CREATED");
    st = create(d, XBOX_FILE_CREATE, XBOX_FILE_DIRECTORY_FILE, &info, &h);
    snprintf(detail, sizeof detail, "status 0x%08X", (unsigned)st);
    check(st == STATUS_OBJECT_NAME_COLLISION,
          "directory FILE_CREATE, present: a collision", detail);
    if (h) xbox_NtClose(h);
    expect(d, XBOX_FILE_OPEN_IF, XBOX_FILE_DIRECTORY_FILE, OPENED,
           "directory FILE_OPEN_IF, present: FILE_OPENED");
    expect(d, XBOX_FILE_OPEN, XBOX_FILE_DIRECTORY_FILE, OPENED,
           "directory FILE_OPEN: FILE_OPENED");

    printf("kernel_create_disposition: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}

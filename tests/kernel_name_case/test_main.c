/*
 * Names opened relative to a folder's handle, and rename targets, are matched
 * without regard to case, as the console's file system does.
 *
 * Full paths were (kernel_path.c). A name relative to a handle, which is how
 * XAPI opens a save's files, was taken as spelled: on Linux "savemeta.xbx"
 * was not found beside SaveMeta.xbx, and a create made a second file.
 *
 *   open, attributes, create and delete relative to a folder's handle
 *   a rename onto a file of the same name in another case: refused, or
 *   replaces it, as asked; never a second file
 *   a rename that changes only the case changes it
 *
 * Cross-platform: Win32 backend on Windows and Proton, POSIX elsewhere.
 */
#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;
static char g_dir[600];

static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static XBOX_OBJECT_ATTRIBUTES *attrs(HANDLE root, const char *path)
{
    static XBOX_ANSI_STRING s;
    static XBOX_OBJECT_ATTRIBUTES oa;
    s.Length = (USHORT)strlen(path);
    s.MaximumLength = (USHORT)(s.Length + 1);
    s.Buffer = (PCHAR)path;
    oa.RootDirectory = root;
    oa.ObjectName = &s;
    oa.Attributes = 0x40;
    return &oa;
}

static NTSTATUS open_it(HANDLE root, const char *path, ULONG disposition, ULONG options, HANDLE *out)
{
    XBOX_IO_STATUS_BLOCK ios;
    *out = NULL;
    /* GENERIC_READ | GENERIC_WRITE | DELETE | SYNCHRONIZE for a file */
    return xbox_NtCreateFile(out, options & 1 ? 0x80100001u : 0xC0110000u, attrs(root, path), &ios,
                             NULL, 0x80, 7, disposition, options | 0x20);
}

static int make(HANDLE root, const char *name)
{
    HANDLE h;
    if (!NT_SUCCESS(open_it(root, name, XBOX_FILE_CREATE, 0x40, &h)))
        return 0;
    xbox_NtClose(h);
    return 1;
}

/* The folder's files: how many, and whether `name` is there as spelled. */
static int listed(const char *name, int *count)
{
    int found = 0, n = 0;
#if defined(_WIN32)
    WIN32_FIND_DATAA fd;
    char pat[700];
    HANDLE f;
    snprintf(pat, sizeof pat, "%s\\*", g_dir);
    f = FindFirstFileA(pat, &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] == '.') continue;
            n++;
            found |= !strcmp(fd.cFileName, name);
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
#else
    DIR *d = opendir(g_dir);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        n++;
        found |= !strcmp(e->d_name, name);
    }
    if (d) closedir(d);
#endif
    if (count) *count = n;
    return found;
}

int main(void)
{
    char root[512];
    HANDLE dir, h;
    XBOX_FILE_NETWORK_OPEN_INFORMATION info;
    NTSTATUS st;
    int n;

    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    {
        char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        snprintf(root, sizeof root, "%snamecase-%lu", tmp, (unsigned long)GetCurrentProcessId());
        if (!CreateDirectoryA(root, NULL)) return 2;
        snprintf(g_dir, sizeof g_dir, "%s\\Save", root);
    }
#else
    {
        char tmpl[] = "/tmp/namecaseXXXXXX";
        if (!mkdtemp(tmpl)) return 2;
        snprintf(root, sizeof root, "%s", tmpl);
        snprintf(g_dir, sizeof g_dir, "%s/Save", root);
    }
#endif
    xbox_path_init(root, root);
#define P1 "\\Device\\Harddisk0\\Partition1\\"
    st = open_it(NULL, P1 "Save", XBOX_FILE_CREATE, 0x1, &dir);
    check(NT_SUCCESS(st), "a save folder");
    if (!NT_SUCCESS(st)) return 1;

    printf("relative to its handle\n");
    check(make(dir, "SaveMeta.xbx"), "create SaveMeta.xbx");
    st = open_it(dir, "savemeta.xbx", XBOX_FILE_OPEN, 0x40, &h);
    check(NT_SUCCESS(st), "open savemeta.xbx");
    if (NT_SUCCESS(st)) xbox_NtClose(h);
    check(NT_SUCCESS(xbox_NtQueryFullAttributesFile(attrs(dir, "SAVEMETA.XBX"), &info)),
          "attributes of SAVEMETA.XBX");
    check(!make(dir, "savemeta.XBX"), "creating savemeta.XBX collides");
    st = open_it(dir, "savemeta.XBX", XBOX_FILE_OPEN_IF, 0x40, &h);
    if (NT_SUCCESS(st)) xbox_NtClose(h);
    check(NT_SUCCESS(st) && listed("SaveMeta.xbx", &n) && n == 1, "open-or-create makes no second file");

    printf("rename\n");
    check(make(dir, "new.tmp") && NT_SUCCESS(open_it(dir, "new.tmp", XBOX_FILE_OPEN, 0x40, &h)), "a second file");
    st = xbox_RenameFileByHandle(h, attrs(NULL, "SAVEMETA.xbx"), FALSE);
    check((uint32_t)st == 0xC0000035u, "bare name of the first in another case: a collision");
    st = xbox_RenameFileByHandle(h, attrs(dir, "savemeta.xbx"), FALSE);
    check((uint32_t)st == 0xC0000035u, "relative to the folder: a collision");
    st = xbox_RenameFileByHandle(h, attrs(NULL, "savemeta.xbx"), TRUE);
    check(NT_SUCCESS(st) && !listed("new.tmp", &n) && n == 1, "replacing: one file is left");
    st = xbox_RenameFileByHandle(h, attrs(NULL, "SAVEmeta.xbx"), FALSE);
    check(NT_SUCCESS(st) && listed("SAVEmeta.xbx", &n) && n == 1, "only the case changed, bare name");
    st = xbox_RenameFileByHandle(h, attrs(NULL, P1 "save\\saveMETA.xbx"), FALSE);
    check(NT_SUCCESS(st) && listed("saveMETA.xbx", &n) && n == 1, "  and by the full path");
    xbox_NtClose(h);

    check(NT_SUCCESS(xbox_NtDeleteFile(attrs(dir, "SAVEMETA.XBX"))) && !listed("", &n) && n == 0,
          "delete SAVEMETA.XBX, relative to the folder");
    xbox_NtClose(dir);
    printf("%s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}

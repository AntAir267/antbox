/*
 * What a failed open returns, on every host.
 *
 * The console, and the Win32 backend through ERROR_PATH_NOT_FOUND, tell a
 * missing file (STATUS_OBJECT_NAME_NOT_FOUND) from a file under a missing
 * directory (STATUS_OBJECT_PATH_NOT_FOUND). The POSIX backend used to answer
 * NAME_NOT_FOUND for both, since ENOENT covers both, and left the Win32 error
 * the bridge prints at 0. A title can branch on the status, so the two hosts
 * must agree. Attribute queries make the same distinction (Conker: Live and
 * Reloaded creates a folder's parents only on PATH_NOT_FOUND).
 *
 * Also (sweep 2026-12-13 batch 2): the volume's file system name (GDFX for
 * the disc, FATX for the rest), directory scans that keep their end and
 * mask and miss with NO_SUCH_FILE, the DOS "*." mask, the read-only media,
 * Win32 error codes, ".." and link loops refused, and long host paths.
 *
 * Cross-platform: Win32 backend on Windows and Proton, POSIX elsewhere.
 */
#include "kernel.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#include <sys/stat.h>
#endif

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* kernel_file.c; the bridge declares it the same way. */
uint32_t xbox_LastFileError(void);

static int failures;

static void check(int ok, const char *what, unsigned got)
{
    printf("  %-62s %s", what, ok ? "PASS" : "FAIL");
    if (!ok) printf(" -- got 0x%08X", got);
    putchar('\n');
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

static NTSTATUS open_read(const char *path)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    ansi(&name, &oa, path);
    return xbox_NtCreateFile(&h, 0x80100080u /* GENERIC_READ|SYNC|READ_ATTR */, &oa, &ios,
                             NULL, 0, 1 /* share read */, XBOX_FILE_OPEN, 0x60);
}

#define SHARE_ALL  7u
#define OPT_DIR    0x21u        /* FILE_DIRECTORY_FILE | SYNCHRONOUS_IO_NONALERT */
#define OPT_FILE   0x60u        /* FILE_NON_DIRECTORY_FILE | SYNCHRONOUS_IO_NONALERT */
#define RD_ACCESS  0x80100080u  /* GENERIC_READ | SYNCHRONIZE | READ_ATTRIBUTES */
#define RW_ACCESS  0xC0100080u  /* ... | GENERIC_WRITE */

static NTSTATUS nt_open(const char *path, ACCESS_MASK access, ULONG share, ULONG disp,
                        ULONG options, HANDLE *out, ULONG *info)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    NTSTATUS st;
    ansi(&name, &oa, path);
    memset(&ios, 0, sizeof ios);
    st = xbox_NtCreateFile(&h, access, &oa, &ios, NULL, 0, share, disp, options);
    if (info) *info = (ULONG)ios.Information;
    if (out) *out = NT_SUCCESS(st) ? h : NULL;
    else if (NT_SUCCESS(st)) xbox_NtClose(h);
    return st;
}

/* A file with these bytes, made through the kernel (on a writable drive). */
static int make(const char *path, const char *bytes)
{
    HANDLE h;
    XBOX_IO_STATUS_BLOCK ios;
    if (nt_open(path, RW_ACCESS, SHARE_ALL, XBOX_FILE_OVERWRITE_IF, OPT_FILE, &h, NULL) != 0)
        return 0;
    xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, (PVOID)bytes, (ULONG)strlen(bytes), NULL);
    xbox_NtClose(h);
    return 1;
}

static int host_exists(const char *root, const char *rel)
{
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", root, rel);
#if defined(_WIN32)
    for (char *c = p; *c; c++) if (*c == '/') *c = '\\';
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st;
    return stat(p, &st) == 0;
#endif
}

static void host_make(const char *root, const char *rel, const char *bytes)
{
    char p[1200];
    FILE *f;
    snprintf(p, sizeof p, "%s/%s", root, rel);
#if defined(_WIN32)
    for (char *c = p; *c; c++) if (*c == '/') *c = '\\';
#endif
    f = fopen(p, "wb");
    if (f) { fputs(bytes, f); fclose(f); }
}

static NTSTATUS query(const char *path)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_FILE_NETWORK_OPEN_INFORMATION info;
    ansi(&name, &oa, path);
    return xbox_NtQueryFullAttributesFile(&oa, &info);
}

static NTSTATUS volume_attr(const char *path, ULONG options, ULONG len, char *name, ULONG *info)
{
    HANDLE h;
    XBOX_IO_STATUS_BLOCK ios;
    unsigned char buf[64];
    NTSTATUS st = nt_open(path, RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, options, &h, NULL);
    if (st) return st;
    memset(buf, 0xCC, sizeof buf);
    memset(&ios, 0, sizeof ios);
    st = xbox_NtQueryVolumeInformationFile(h, &ios, buf, len, XboxFileFsAttributeInformation);
    xbox_NtClose(h);
    if (info) *info = (ULONG)ios.Information;
    if (name) {
        uint32_t n;
        memcpy(&n, buf + 8, 4);
        memset(name, 0, 8);
        if (n == 4 && (!info || *info >= 16)) memcpy(name, buf + 12, 4);
    }
    return st;
}

/* FileFsAttributeInformation: Conker asks it of D:\ until it says GDFX,
 * FATX or UDFX. It was NOT_IMPLEMENTED. */
static void volume_names(void)
{
    char name[8];
    ULONG info = 0;
    NTSTATUS st;
    printf("volume file system name\n");
    st = volume_attr("D:\\", OPT_DIR, 64, name, &info);
    check(st == 0 && !strcmp(name, "GDFX") && info == 16, "D:\\ is GDFX", (unsigned)st);
    st = volume_attr("\\Device\\CdRom0\\adx", OPT_DIR, 64, name, &info);
    check(st == 0 && !strcmp(name, "GDFX"), "a disc folder by its device path: GDFX", (unsigned)st);
    st = volume_attr("T:\\", OPT_DIR, 64, name, &info);
    check(st == 0 && !strcmp(name, "FATX"), "T:\\ is FATX", (unsigned)st);
    st = volume_attr("D:\\", OPT_DIR, 14, NULL, &info);
    check(st == (NTSTATUS)0x80000005 && info == 14, "name cut: BUFFER_OVERFLOW", (unsigned)st);
    st = volume_attr("D:\\", OPT_DIR, 8, NULL, &info);
    check(st == (NTSTATUS)0xC0000004, "shorter than the fixed part: INFO_LENGTH_MISMATCH", (unsigned)st);
}

static NTSTATUS scan(HANDLE d, const char *mask, BOOLEAN restart, char *got)
{
    static unsigned char buf[0x200];
    XBOX_IO_STATUS_BLOCK ios;
    XBOX_ANSI_STRING m;
    NTSTATUS st;
    if (mask) {
        m.Length = (USHORT)strlen(mask);
        m.MaximumLength = (USHORT)(m.Length + 1);
        m.Buffer = (PCHAR)(mask[0] ? mask : "*");   /* "": a buffer, no length */
        if (!mask[0]) m.Length = 0;
    }
    memset(&ios, 0, sizeof ios);
    st = xbox_NtQueryDirectoryFile(d, NULL, NULL, NULL, &ios, buf, sizeof buf,
                                   XboxFileDirectoryInformation, mask ? &m : NULL, restart);
    if (got) {
        got[0] = 0;
        if (st == 0) {
            PXBOX_FILE_DIRECTORY_INFORMATION e = (PXBOX_FILE_DIRECTORY_INFORMATION)buf;
            ULONG n = e->FileNameLength < 63 ? e->FileNameLength : 63;
            memcpy(got, e->FileName, n);
            got[n] = 0;
        }
    }
    return st;
}

static int count_scan(HANDLE d, const char *mask)
{
    int n = 0;
    NTSTATUS st = scan(d, mask, TRUE, NULL);
    while (st == 0 && n < 20) {
        n++;
        st = scan(d, NULL, FALSE, NULL);
    }
    return n;
}

/* rtaranu/xboxrecomp 0c391fea (MIT), both backends here. */
static void directory_scans(const char *root)
{
    HANDLE d = NULL, f = NULL;
    NTSTATUS st;
    char got[64];
    int n;
    (void)root;
    printf("directory scans\n");
    nt_open("T:\\scan-empty", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN_IF, OPT_DIR, &d, NULL);
    st = scan(d, "*", FALSE, NULL);
    check(st == (NTSTATUS)0xC000000F, "empty folder, first call: NO_SUCH_FILE", (unsigned)st);
    st = scan(d, NULL, FALSE, NULL);
    check(st == (NTSTATUS)0x80000006, "... second call: NO_MORE_FILES", (unsigned)st);
    st = scan(d, NULL, TRUE, NULL);
    check(st == (NTSTATUS)0x80000006, "... restart: NO_MORE_FILES", (unsigned)st);
    xbox_NtClose(d);

    nt_open("T:\\scan", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN_IF, OPT_DIR, NULL, NULL);
    make("T:\\scan\\one.txt", "1");
    make("T:\\scan\\two.txt", "2");
    nt_open("T:\\scan\\English", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN_IF, OPT_DIR, NULL, NULL);
    nt_open("T:\\scan", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_DIR, &d, NULL);
    for (n = 0; scan(d, NULL, FALSE, NULL) == 0 && n < 10; n++)
        ;
    check(n == 3, "listing: three entries", (unsigned)n);
    st = scan(d, NULL, FALSE, NULL);
    check(st == (NTSTATUS)0x80000006, "after the end: NO_MORE_FILES, not a new listing", (unsigned)st);
    st = scan(d, NULL, FALSE, NULL);
    check(st == (NTSTATUS)0x80000006, "... and again", (unsigned)st);
    st = scan(d, NULL, TRUE, NULL);
    check(st == 0, "restart: lists again", (unsigned)st);
    xbox_NtClose(d);

    nt_open("T:\\scan", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_DIR, &d, NULL);
    st = scan(d, "none*", FALSE, NULL);
    check(st == (NTSTATUS)0xC000000F, "mask matching nothing: NO_SUCH_FILE", (unsigned)st);
    st = scan(d, NULL, FALSE, NULL);
    check(st == (NTSTATUS)0x80000006, "... next call keeps the mask: NO_MORE_FILES", (unsigned)st);
    st = scan(d, NULL, TRUE, NULL);
    check(st == (NTSTATUS)0x80000006, "... restart without a mask keeps it too", (unsigned)st);
    st = scan(d, "one*", TRUE, got);
    check(st == 0 && !strcmp(got, "one.txt"), "restart with a new mask: lists under it", (unsigned)st);
    xbox_NtClose(d);

    nt_open("T:\\scan", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_DIR, &d, NULL);
    st = scan(d, "*.", TRUE, got);
    check(st == 0 && !strcmp(got, "English"), "\"*.\" lists a name with no extension", (unsigned)st);
    st = scan(d, NULL, FALSE, NULL);
    check(st == (NTSTATUS)0x80000006, "... and only those", (unsigned)st);
    xbox_NtClose(d);
    /* A fresh handle: a restart without a mask keeps the old one. */
    nt_open("T:\\scan", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_DIR, &d, NULL);
    n = count_scan(d, "");
    check(n == 3, "a zero-length mask with a buffer lists everything", (unsigned)n);
    n = count_scan(d, "*.*");
    check(n == 3, "\"*.*\" lists everything", (unsigned)n);
    xbox_NtClose(d);

    nt_open("T:\\scan\\one.txt", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_FILE, &f, NULL);
    st = scan(f, "*", FALSE, NULL);
    check(st == (NTSTATUS)0xC000000D, "a file handle: INVALID_PARAMETER", (unsigned)st);
    xbox_NtClose(f);

    /* A folder opened with neither FILE_DIRECTORY_FILE nor
     * FILE_NON_DIRECTORY_FILE opens (the Win32 backend refused it). */
    st = nt_open("T:\\scan", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, 0x20, &d, NULL);
    check(st == 0, "folder opened with neither option: opens", (unsigned)st);
    if (d) {
        n = count_scan(d, "*");
        check(n == 3, "... and lists", (unsigned)n);
        xbox_NtClose(d);
    }
    st = nt_open("T:\\scan", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_FILE, NULL, NULL);
    check(!NT_SUCCESS(st), "... FILE_NON_DIRECTORY_FILE still refuses it", (unsigned)st);
}

/* CaiusCodes acf679d4 (Unlicense): nothing on the disc is created,
 * replaced, renamed or deleted. */
static void media_read_only(const char *root)
{
    HANDLE h = NULL;
    NTSTATUS st;
    XBOX_IO_STATUS_BLOCK ios;
    XBOX_ANSI_STRING nn;
    XBOX_OBJECT_ATTRIBUTES noa;
    char buf[8];
    ULONG info = 0;
    printf("the disc is read only\n");
    host_make(root, "disc.bin", "disc");

    st = nt_open("D:\\new.bin", RW_ACCESS, SHARE_ALL, XBOX_FILE_CREATE, OPT_FILE, NULL, NULL);
    check(st == (NTSTATUS)0xC0000022 && !host_exists(root, "new.bin"),
          "FILE_CREATE on D: refused, nothing made", (unsigned)st);
    st = nt_open("D:\\new.bin", RW_ACCESS, SHARE_ALL, XBOX_FILE_OPEN_IF, OPT_FILE, NULL, NULL);
    check(st == (NTSTATUS)0xC0000022 && !host_exists(root, "new.bin"),
          "FILE_OPEN_IF of a missing file refused", (unsigned)st);
    st = nt_open("D:\\newdir", RD_ACCESS, SHARE_ALL, XBOX_FILE_CREATE, OPT_DIR, NULL, NULL);
    check(st == (NTSTATUS)0xC0000022 && !host_exists(root, "newdir"),
          "a folder FILE_CREATE refused", (unsigned)st);
    st = nt_open("\\Device\\CdRom0\\disc.bin", RW_ACCESS, SHARE_ALL, XBOX_FILE_OVERWRITE_IF,
                 OPT_FILE, NULL, NULL);
    check(st == (NTSTATUS)0xC0000022, "FILE_OVERWRITE_IF by the device path refused", (unsigned)st);

    st = nt_open("D:\\disc.bin", RW_ACCESS, SHARE_ALL, XBOX_FILE_OPEN_IF, OPT_FILE, &h, &info);
    check(st == 0 && info == 1, "an existing file opens, write access and all", (unsigned)st);
    if (h) {
        memset(&ios, 0, sizeof ios);
        st = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, 4, NULL);
        check(st == 0 && ios.Information == 4 && !memcmp(buf, "disc", 4), "... reads", (unsigned)st);
        st = xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, (PVOID)"XXXX", 4, NULL);
        check(st == (NTSTATUS)0xC0000022, "... a write: ACCESS_DENIED", (unsigned)st);
        {
            XBOX_FILE_DISPOSITION_INFORMATION di;
            di.DeleteFile = TRUE;
            st = xbox_NtSetInformationFile(h, &ios, &di, sizeof di, XboxFileDispositionInformation);
            check(st == (NTSTATUS)0xC0000022, "... the delete mark: ACCESS_DENIED", (unsigned)st);
        }
        ansi(&nn, &noa, "moved.bin");
        st = xbox_RenameFileByHandle(h, &noa, TRUE);
        check(st == (NTSTATUS)0xC0000022 && !host_exists(root, "moved.bin"),
              "... a rename: ACCESS_DENIED", (unsigned)st);
        xbox_NtClose(h);
    }
    check(host_exists(root, "disc.bin"), "the file is still there", 0);
    {
        XBOX_ANSI_STRING dn;
        XBOX_OBJECT_ATTRIBUTES doa;
        ansi(&dn, &doa, "D:\\disc.bin");
        st = xbox_NtDeleteFile(&doa);
        check(st == (NTSTATUS)0xC0000022 && host_exists(root, "disc.bin"),
              "NtDeleteFile on D: refused", (unsigned)st);
    }

    /* A rename from the hard disk onto the disc. */
    make("T:\\to-disc.bin", "t");
    st = nt_open("T:\\to-disc.bin", RW_ACCESS | 0x00010000u, SHARE_ALL, XBOX_FILE_OPEN, OPT_FILE, &h, NULL);
    if (h) {
        ansi(&nn, &noa, "D:\\from-t.bin");
        st = xbox_RenameFileByHandle(h, &noa, TRUE);
        check(st == (NTSTATUS)0xC0000022 && !host_exists(root, "from-t.bin"),
              "a rename onto D: refused", (unsigned)st);
        xbox_NtClose(h);
    }
    /* The hard disk stays writable. */
    st = nt_open("T:\\made.bin", RW_ACCESS, SHARE_ALL, XBOX_FILE_CREATE, OPT_FILE, NULL, NULL);
    check(st == 0, "T: still creates", (unsigned)st);
}

/* rtaranu/xboxrecomp bd95c2b1 (MIT). */
static void error_codes(void)
{
    HANDLE h = NULL;
    NTSTATUS st;
    XBOX_IO_STATUS_BLOCK ios;
    char buf[4] = "abc";
    printf("error codes\n");
    make("T:\\err.txt", "abc");
    st = nt_open("T:\\err.txt", RW_ACCESS, SHARE_ALL, XBOX_FILE_CREATE, OPT_FILE, NULL, NULL);
    check(st == (NTSTATUS)0xC0000035, "FILE_CREATE, existing: OBJECT_NAME_COLLISION", (unsigned)st);
    st = nt_open("T:\\err-missing.txt", RW_ACCESS, SHARE_ALL, XBOX_FILE_OVERWRITE, OPT_FILE, NULL, NULL);
    check(st == (NTSTATUS)0xC0000034, "FILE_OVERWRITE, missing: OBJECT_NAME_NOT_FOUND", (unsigned)st);
    st = nt_open("T:\\err.txt", 0x00100002u /* FILE_WRITE_DATA | SYNCHRONIZE */, SHARE_ALL,
                 XBOX_FILE_OVERWRITE, OPT_FILE, &h, NULL);
    check(st == 0, "FILE_OVERWRITE with FILE_WRITE_DATA only: opens", (unsigned)st);
    if (h) xbox_NtClose(h);

    st = nt_open("T:\\err.txt", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_FILE, &h, NULL);
    if (h) {
        st = xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, buf, 3, NULL);
        check(st == (NTSTATUS)0xC0000022, "write on a read handle: ACCESS_DENIED", (unsigned)st);
        xbox_NtClose(h);
    }
#if defined(_WIN32)
    st = nt_open("T:\\err.txt", RD_ACCESS, 0, XBOX_FILE_OPEN, OPT_FILE, &h, NULL);
    check(st == 0, "open, share none", (unsigned)st);
    st = nt_open("T:\\err.txt", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_FILE, NULL, NULL);
    check(st == (NTSTATUS)0xC0000043, "second open: SHARING_VIOLATION", (unsigned)st);
    if (h) xbox_NtClose(h);
    st = xbox_NtReadFile((HANDLE)(uintptr_t)0x00BADBADu, NULL, NULL, NULL, &ios, buf, 3, NULL);
    check(st == (NTSTATUS)0xC0000008, "read on a bad handle: INVALID_HANDLE", (unsigned)st);
#endif
}

/* MisterAlex95/Xrecomp f413dba4 (MIT): ".." never leaves the trees, links
 * are found whatever their case, and a link loop ends. */
static void paths_refused(const char *root)
{
    HANDLE d = NULL;
    NTSTATUS st;
    XBOX_ANSI_STRING ln, lt, rn;
    XBOX_OBJECT_ATTRIBUTES roa;
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    /* A name of this run's: the folder above is /tmp, where an older build
     * that did make the file left it. */
    char out[80], in_root[80], above[80];
    snprintf(in_root, sizeof in_root, "escape-%s.bin", root + (strlen(root) > 6 ? strlen(root) - 6 : 0));
    snprintf(above, sizeof above, "../%s", in_root);
    snprintf(out, sizeof out, "T:\\..\\..\\%s", in_root);
    printf("paths that leave the trees, and links\n");
    st = nt_open(out, RW_ACCESS, SHARE_ALL, XBOX_FILE_OVERWRITE_IF,
                 OPT_FILE, NULL, NULL);
    check(!NT_SUCCESS(st) && !host_exists(root, in_root) && !host_exists(root, above),
          "T:\\..\\..\\x refused, nothing made", (unsigned)st);
    st = nt_open("T:\\a..b", RW_ACCESS, SHARE_ALL, XBOX_FILE_OVERWRITE_IF, OPT_FILE, NULL, NULL);
    check(st == 0, "\"a..b\" is a name: made", (unsigned)st);

    nt_open("T:\\rel", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN_IF, OPT_DIR, &d, NULL);
    if (d) {
        ansi(&rn, &roa, "..\\rel-escape.bin");
        roa.RootDirectory = d;
        memset(&ios, 0, sizeof ios);
        st = xbox_NtCreateFile(&h, RW_ACCESS, &roa, &ios, NULL, 0, SHARE_ALL,
                               XBOX_FILE_OVERWRITE_IF, OPT_FILE);
        if (NT_SUCCESS(st)) xbox_NtClose(h);
        check(!NT_SUCCESS(st) && !host_exists(root, "TitleData/rel-escape.bin"),
              "..\\x relative to a folder handle refused", (unsigned)st);
        xbox_NtClose(d);
    }

    /* A link the title made in lower case is found by the upper-case
     * lookup kernel_path.c makes. */
    ln.Buffer = (PCHAR)"\\??\\w:"; ln.Length = 6; ln.MaximumLength = 7;
    lt.Buffer = (PCHAR)"T:\\linked"; lt.Length = 9; lt.MaximumLength = 10;
    xbox_IoCreateSymbolicLink(&ln, &lt);
    nt_open("T:\\linked", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN_IF, OPT_DIR, NULL, NULL);
    st = nt_open("W:\\via-link.bin", RW_ACCESS, SHARE_ALL, XBOX_FILE_OVERWRITE_IF, OPT_FILE, NULL, NULL);
    check(st == 0 && host_exists(root, "TitleData/linked/via-link.bin"),
          "a lower-case link is found", (unsigned)st);

    /* A link to itself ends instead of overflowing the stack. Y: has a
     * rule, so the link is followed (a target no rule knows is not). */
    ln.Buffer = (PCHAR)"\\??\\Y:"; ln.Length = 6; ln.MaximumLength = 7;
    lt.Buffer = (PCHAR)"Y:\\"; lt.Length = 3; lt.MaximumLength = 4;
    xbox_IoCreateSymbolicLink(&ln, &lt);
    st = nt_open("Y:\\loop.bin", RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_FILE, NULL, NULL);
    check(!NT_SUCCESS(st), "a link to itself: refused, no crash", (unsigned)st);
}

#if !defined(_WIN32)
/* kernel_path.c; used by the Win32 backend, tested here on its char form. */
BOOL xbox_host_path_escape(const xbox_host_char *in, xbox_host_char *out, size_t room);
void xbox_host_name_unescape(const xbox_host_char *in, xbox_host_char *out, size_t room);

/* L84: FATX names a Windows host cannot hold get =XX escapes, and a
 * listing turns exactly those back. */
static void host_name_escapes(void)
{
    static const struct { const char *in, *host; } t[] = {
        { "save\\ ",        "save\\=20" },
        { "a.",               "a=2E" },
        { "a. .",             "a=2E=20=2E" },
        { "CON",              "=43ON" },
        { "con.dat",          "=63on.dat" },
        { "dir\\COM1\\x",   "dir\\=43OM1\\x" },
        { "lpt9.a=b",         "=6Cpt9.a=3Db" },
        { "CONSOLE.dat",      "CONSOLE.dat" },
        { "plain.txt",        "plain.txt" },
        { "a=b",              "a=b" },
        { "..\\.",           "..\\." },
    };
    char out[64], back[64];
    unsigned i;
    printf("host names Windows cannot hold\n");
    for (i = 0; i < sizeof t / sizeof t[0]; i++) {
        char line[96];
        int ok = xbox_host_path_escape(t[i].in, out, sizeof out) && !strcmp(out, t[i].host);
        snprintf(line, sizeof line, "\"%s\" kept as \"%s\"", t[i].in, t[i].host);
        check(ok, line, 0);
        if (!strchr(t[i].in, '\\')) {
            xbox_host_name_unescape(out, back, sizeof back);
            snprintf(line, sizeof line, "... and listed as \"%s\"", t[i].in);
            check(!strcmp(back, t[i].in), line, 0);
        }
    }
    xbox_host_name_unescape("=41", back, sizeof back);
    check(!strcmp(back, "=41"), "a host name that is no escape stays (\"=41\")", 0);
    xbox_host_name_unescape("=20x", back, sizeof back);
    check(!strcmp(back, "=20x"), "... nor \"=20x\" (\" x\" needs none)", 0);
    check(!xbox_host_path_escape(" ", out, 3), "an escape that does not fit: refused", 0);
}

/* Xrecomp 76a620a7 (MIT): a game folder whose host paths pass 260 bytes
 * opens its files whole, and a host path past the buffer is refused, not cut
 * to a parent folder. */
static void long_paths(void)
{
    char base[1400], dir[1500], file[1600];
    HANDLE h = NULL;
    XBOX_IO_STATUS_BLOCK ios;
    char buf[8];
    NTSTATUS st;
    printf("long host paths\n");
    snprintf(base, sizeof base, "/tmp/longpath-%d-%0150d", (int)getpid(), 0);
    mkdir(base, 0755);
    snprintf(dir, sizeof dir, "%s/%0150d", base, 1);
    mkdir(dir, 0755);
    snprintf(file, sizeof file, "%s/leaf.txt", dir);
    {
        FILE *f = fopen(file, "wb");
        if (f) { fputs("leaf", f); fclose(f); }
    }
    check(strlen(file) > 300, "the host path is longer than 300 bytes", (unsigned)strlen(file));
    xbox_path_init(base, base);
    {
        char guest[400];
        snprintf(guest, sizeof guest, "D:\\%0150d\\leaf.txt", 1);
        st = nt_open(guest, RD_ACCESS, SHARE_ALL, XBOX_FILE_OPEN, OPT_FILE, &h, NULL);
        check(st == 0, "a file under it opens", (unsigned)st);
        if (h) {
            memset(&ios, 0, sizeof ios);
            st = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, sizeof buf, NULL);
            check(st == 0 && ios.Information == 4, "... whole", (unsigned)st);
            xbox_NtClose(h);
        }
    }
    {
        static char guest[6000];
        char host[MAX_PATH];
        size_t i;
        strcpy(guest, "D:\\");
        for (i = strlen(guest); i < 5000; i++) guest[i] = 'a';
        guest[i] = 0;
        check(!xbox_translate_path(guest, host, MAX_PATH), "a host path past the buffer: refused", 0);
    }
    unlink(file);
    rmdir(dir);
    rmdir(base);
}
#endif

int main(int argc, char **argv)
{
    char root[512], adx[600];
    NTSTATUS st;

    /* argv[1]: write the report there (Proton drops a console exe's stdout) */
    if (argc > 1 && !freopen(argv[1], "w", stdout)) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    {
        char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        unsigned n = 0;
        /* Wine reuses process ids from one run to the next, so the id
         * alone can name a directory an earlier run left behind. */
        do snprintf(root, sizeof root, "%sfilestatus-%lu-%u", tmp, (unsigned long)GetCurrentProcessId(), n);
        while (!CreateDirectoryA(root, NULL) && ++n < 1000);
        if (n == 1000) return 2;
        snprintf(adx, sizeof adx, "%s\\adx", root);
        CreateDirectoryA(adx, NULL);
    }
#else
    {
        char tmpl[] = "/tmp/filestatusXXXXXX";
        if (!mkdtemp(tmpl)) return 2;
        snprintf(root, sizeof root, "%s", tmpl);
        snprintf(adx, sizeof adx, "%s/adx", root);
        mkdir(adx, 0755);
    }
#endif
    xbox_path_init(root, root);

    printf("failed open status\n");
    st = open_read("D:\\adx\\song_TITLE.adx");
    check((uint32_t)st == 0xC0000034u, "missing file, directory present: NAME_NOT_FOUND", (unsigned)st);
    check(xbox_LastFileError() == 2u, "... and win32 err 2 (ERROR_FILE_NOT_FOUND)", xbox_LastFileError());
    st = open_read("D:\\media\\event\\EVCAMST0101_005.CAM");
    check((uint32_t)st == 0xC000003Au, "missing directory: PATH_NOT_FOUND", (unsigned)st);
    check(xbox_LastFileError() == 3u, "... and win32 err 3 (ERROR_PATH_NOT_FOUND)", xbox_LastFileError());

    printf("attribute query status\n");
    st = query("D:\\adx\\song_TITLE.adx");
    check((uint32_t)st == 0xC0000034u, "missing file: NAME_NOT_FOUND", (unsigned)st);
    st = query("D:\\media\\event\\EVCAMST0101_005.CAM");
    check((uint32_t)st == 0xC000003Au, "missing directory: PATH_NOT_FOUND", (unsigned)st);
    st = query("D:\\adx");
    check(st == 0, "folder that is there: found", (unsigned)st);

    volume_names();
    directory_scans(root);
    media_read_only(root);
    error_codes();
    paths_refused(root);

    /* A read through a handle that is no file (BO-218): Burnout 3's stream
     * thread reads through a stream its close method has just set to
     * INVALID_HANDLE_VALUE, which reaches the kernel as the pseudo-handle
     * NtCurrentProcess() (-1). The console fails the call and the title
     * takes its error path; the POSIX shim read -1 as an object and the
     * process died of SIGSEGV. Every host: a failure status, no fault. */
    printf("read and write through a handle that is no file\n");
    {
        static const struct { HANDLE h; const char *name; } bad[] = {
            { (HANDLE)(intptr_t)-1, "NtCurrentProcess() (-1)" },
            { (HANDLE)(intptr_t)-2, "NtCurrentThread() (-2)" },
            { (HANDLE)0,            "NULL" },
        };
        char line[96], buf[64];
        unsigned i;
        for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
            XBOX_IO_STATUS_BLOCK ios;
            memset(&ios, 0, sizeof ios);
            st = xbox_NtReadFile(bad[i].h, NULL, NULL, NULL, &ios, buf, sizeof buf, NULL);
            snprintf(line, sizeof line, "NtReadFile on %s fails", bad[i].name);
            check(!NT_SUCCESS(st), line, (unsigned)st);
#if !defined(_WIN32)
            snprintf(line, sizeof line, "... with STATUS_INVALID_HANDLE");
            check((uint32_t)st == 0xC0000008u, line, (unsigned)st);
#endif
            memset(&ios, 0, sizeof ios);
            st = xbox_NtWriteFile(bad[i].h, NULL, NULL, NULL, &ios, buf, sizeof buf, NULL);
            snprintf(line, sizeof line, "NtWriteFile on %s fails", bad[i].name);
            check(!NT_SUCCESS(st), line, (unsigned)st);
        }
    }

#if !defined(_WIN32)
    host_name_escapes();
    long_paths();       /* last: it moves the game folder */
#endif
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}

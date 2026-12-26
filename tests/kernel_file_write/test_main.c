/*
 * What NtWriteFile does with an offset, and what it says when the disk fills.
 *
 *   A handle with write and append access (FILE_ALL_ACCESS) writes where it
 *   is told; one with append access alone always writes at the end (NT).
 *   POSIX opened both with O_APPEND, and Linux's pwrite then ignores the
 *   offset: a save's header went to the end of the file.
 *
 *   A write the disk has no room for fails, with STATUS_DISK_FULL and the
 *   position where it was, although part of it fitted. POSIX called the part
 *   a success. A file size limit stands in for the full disk; that part is
 *   not run on Windows, which has none.
 *
 * Cross-platform: Win32 backend on Windows and Proton, POSIX elsewhere.
 */
#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <signal.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

static int failures;
static void check(int ok, const char *what)
{
    printf("  %-66s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static HANDLE open_it(const char *path, ACCESS_MASK access, ULONG disposition)
{
    XBOX_ANSI_STRING s;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    s.Length = (USHORT)strlen(path);
    s.MaximumLength = (USHORT)(s.Length + 1);
    s.Buffer = (PCHAR)path;
    oa.RootDirectory = NULL;
    oa.ObjectName = &s;
    oa.Attributes = 0x40;
    if (!NT_SUCCESS(xbox_NtCreateFile(&h, access, &oa, &ios, NULL, 0x80, 0, disposition, 0x60)))
        return NULL;
    return h;
}

static XBOX_IO_STATUS_BLOCK g_ios;

static NTSTATUS wr(HANDLE h, const void *buf, ULONG n, long long at)
{
    LARGE_INTEGER off;
    memset(&g_ios, 0, sizeof g_ios);
    off.QuadPart = at;
    return xbox_NtWriteFile(h, NULL, NULL, NULL, &g_ios, (void *)buf, n, at < 0 ? NULL : &off);
}

/* The file's size, and its first bytes in `out`. */
static long content(const char *path, char out[32])
{
    FILE *f = fopen(path, "rb");
    long n;
    memset(out, 0, 32);
    if (!f) return -1;
    n = (long)fread(out, 1, 31, f);
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fclose(f);
    return n;
}

int main(void)
{
    char root[512], file[600], got[32];
    static char big[4096];
    HANDLE h;

    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    {
        char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        snprintf(root, sizeof root, "%sfilewrite-%lu", tmp, (unsigned long)GetCurrentProcessId());
        if (!CreateDirectoryA(root, NULL)) return 2;
    }
    snprintf(file, sizeof file, "%s\\save.bin", root);
#else
    {
        char tmpl[] = "/tmp/filewriteXXXXXX";
        if (!mkdtemp(tmpl)) return 2;
        snprintf(root, sizeof root, "%s", tmpl);
    }
    snprintf(file, sizeof file, "%s/save.bin", root);
#endif
    xbox_path_init(root, root);
#define SAVE "\\Device\\Harddisk0\\Partition1\\save.bin"

    printf("write access and append access\n");
    h = open_it(SAVE, 0xC0100000u, XBOX_FILE_OVERWRITE_IF);
    check(h && NT_SUCCESS(wr(h, "AAAAAAAA", 8, 0)), "a file of 8 bytes");
    xbox_NtClose(h);
    h = open_it(SAVE, 0x1F01FFu, XBOX_FILE_OPEN);
    check(h && NT_SUCCESS(wr(h, "HEAD", 4, 0)), "FILE_ALL_ACCESS: 4 bytes at offset 0");
    xbox_NtClose(h);
    check(content(file, got) == 8 && !memcmp(got, "HEADAAAA", 8), "  over the first four, the size as it was");
    h = open_it(SAVE, 0x100004u, XBOX_FILE_OPEN);
#if !defined(__APPLE__)        /* pwrite there keeps to the offset, O_APPEND or not */
    check(h && NT_SUCCESS(wr(h, "TAIL", 4, 0)), "append access alone: 4 bytes at offset 0");
#else
    check(h && NT_SUCCESS(wr(h, "TAIL", 4, -1)), "append access alone: 4 bytes");
#endif
    xbox_NtClose(h);
    check(content(file, got) == 12 && !memcmp(got, "HEADAAAATAIL", 12), "  at the end");

#if !defined(_WIN32)
    printf("a disk with room for a part of the write\n");
    {
        struct rlimit was, small;
        int own;
        memset(big, 'x', sizeof big);
        signal(SIGXFSZ, SIG_IGN);
        getrlimit(RLIMIT_FSIZE, &was);
        for (own = 1; own >= 0; own--) {
            NTSTATUS st;
            h = open_it(SAVE, 0xC0100000u, XBOX_FILE_OVERWRITE_IF);
            check(h && NT_SUCCESS(wr(h, "0123456789", 10, 0)), own ? "an explicit offset" : "at the position");
            small = was;
            small.rlim_cur = 1000;
            setrlimit(RLIMIT_FSIZE, &small);
            st = wr(h, big, sizeof big, own ? 10 : -1);
            setrlimit(RLIMIT_FSIZE, &was);
            check((uint32_t)st == 0xC000007Fu && (uint32_t)g_ios.Status == 0xC000007Fu
                  && g_ios.Information == 0, "  STATUS_DISK_FULL, 0 bytes");
            check(xbox_FileHandleTell(h) == 10, "  the position is where it was");
            check(NT_SUCCESS(wr(h, big, sizeof big, -1)) && g_ios.Information == sizeof big,
                  "  with room again, the whole write");
            xbox_NtClose(h);
            check(content(file, got) == 10 + (long)sizeof big, "  and the whole file");
        }
    }
#endif
    printf("%s (%d failed)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}

/*
 * The free space a volume reports stays under 2 GiB.
 *
 * Titles keep the byte counts XAPI's GetDiskFreeSpaceEx derives from
 * FileFsSizeInformation in 32 bits: Ratatouille takes the low dword, and a
 * helper shifts by 10 and back (CharlieSteal 39ee039c4b, paulohenriquesn
 * 382c1fd82a, XboxXBERecomp, MIT). The console's partitions are small enough
 * for that -- AntBox's own partition table makes E: 2.2 GiB, and the cache
 * partitions 750 MiB -- but the host's drive is not: 4 GiB or more free reads
 * as little or none, and saving is refused. The kernel passed the host's
 * totals straight through, and when the query failed it made up 16 GiB
 * total and 8 GiB free.
 *
 *   1. total and free, in bytes, are each under 2 GiB (a signed 32-bit
 *      count holds them), and free <= total.
 *   2. free is still non-zero on a host with room.
 *   3. The cluster size is still the Xbox's 16 KiB.
 *   4. Windows: the volume asked is the one the handle is on, not the
 *      current directory's (a game on D: with its saves on C:).
 *
 * Run in the build directory, which is on a real drive (tmpfs may have less
 * than 2 GiB free, which would pass without the fix). Cross-platform.
 */
#include "kernel.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#endif

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

#if defined(_WIN32)
BOOL xbox_volume_query_dir(HANDLE h, WCHAR *dir, DWORD n);     /* kernel_file.c */
#endif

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

int main(void)
{
    char root[512];
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    XBOX_FILE_FS_SIZE_INFORMATION fs;
    HANDLE h = NULL;
    NTSTATUS st;
    unsigned long long cs, total, avail;
    const unsigned long long two_gib = 0x80000000ull;

    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(_WIN32)
    {
        unsigned n = 0;
        do snprintf(root, sizeof root, "fssize-%lu-%u", (unsigned long)GetCurrentProcessId(), n);
        while (!CreateDirectoryA(root, NULL) && ++n < 1000);
        if (n == 1000) return 2;
        GetFullPathNameA(root, sizeof root, root, NULL);
    }
#else
    {
        char tmpl[] = "fssizeXXXXXX";
        char cwd[400];
        struct statvfs v;
        if (!mkdtemp(tmpl) || !getcwd(cwd, sizeof cwd)) return 2;
        snprintf(root, sizeof root, "%s/%s", cwd, tmpl);
        if (statvfs(root, &v) == 0)
            printf("  host free here: %llu MiB\n",
                   (unsigned long long)v.f_bavail * v.f_frsize >> 20);
    }
#endif
    xbox_path_init(root, root);

    printf("FileFsSizeInformation on E:\n");
    ansi(&name, &oa, "\\Device\\Harddisk0\\Partition1\\");
    memset(&ios, 0, sizeof ios);
    st = xbox_NtOpenFile(&h, 0x80100001u, &oa, &ios, 3, 0x21 /* DIRECTORY|SYNC */);
    check(NT_SUCCESS(st) && h, "open E: as a directory");
    if (!NT_SUCCESS(st) || !h)
        return 1;
    memset(&fs, 0, sizeof fs);
    st = xbox_NtQueryVolumeInformationFile(h, &ios, &fs, sizeof fs, XboxFileFsSizeInformation);
    check(NT_SUCCESS(st), "query succeeds");
    cs = (unsigned long long)fs.BytesPerSector * fs.SectorsPerAllocationUnit;
    total = (unsigned long long)fs.TotalAllocationUnits.QuadPart * cs;
    avail = (unsigned long long)fs.AvailableAllocationUnits.QuadPart * cs;
    printf("  total %llu MiB, free %llu MiB, cluster %llu\n", total >> 20, avail >> 20, cs);
    check(cs == 0x4000, "16 KiB clusters");
    check(total < two_gib, "total under 2 GiB");
    check(avail < two_gib, "free under 2 GiB");
    check(avail <= total, "free <= total");
    check(avail > 0, "free is not zero");
#if defined(_WIN32)
    {
        WCHAR want[MAX_PATH], long_root[MAX_PATH], dir[1024];
        DWORD n;
        SetCurrentDirectoryA("C:\\");
        MultiByteToWideChar(CP_UTF8, 0, root, -1, long_root, MAX_PATH);
        n = GetLongPathNameW(long_root, want, MAX_PATH);
        check(n && xbox_volume_query_dir(h, dir, 1024) && wcsstr(dir, want)
              && dir[wcslen(dir) - 1] == L'\\', "a folder's handle: that folder is asked");
        printf("    (%ls)\n", dir);
        xbox_NtClose(h);
        ansi(&name, &oa, "\\Device\\Harddisk0\\Partition1\\UDATA\\save.bin");
        {
            char sub[600];
            snprintf(sub, sizeof sub, "%s\\UDATA", root);
            CreateDirectoryA(sub, NULL);
        }
        st = xbox_NtCreateFile(&h, 0xC0100000u, &oa, &ios, NULL, 0x80, 3, XBOX_FILE_CREATE, 0x60);
        check(NT_SUCCESS(st) && xbox_volume_query_dir(h, dir, 1024) && wcsstr(dir, want)
              && wcsstr(dir, L"UDATA\\") && !wcsstr(dir, L"save.bin"), "a save's handle: the folder it is in");
        printf("    (%ls)\n", dir);
    }
#endif
    xbox_NtClose(h);

    printf("kernel_fs_size: %s\n", failures ? "FAILED" : "ALL PASS");
    return failures ? 1 : 0;
}

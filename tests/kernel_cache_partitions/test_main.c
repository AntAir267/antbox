/*
 * The three cache partitions are three volumes (D3, 2026-12-21).
 *
 * On the console \Device\Harddisk0\Partition3, 4 and 5 are separate FATX
 * volumes, each with its own root and its own cluster size; a title's Z: is
 * the one XAPI's cache table gives it. AntBox used to back all three, and
 * Z:, with one <save_dir>/Cache folder, answered one cluster size for all of
 * them, and took "PartitionN\" (the volume's root directory) for the raw
 * device.
 *
 * Now: the partition Z: is mounted on keeps <save_dir>/Cache (existing
 * installs move nothing), the others get <save_dir>/PartitionN, the choice
 * is kept in <save_dir>/volumes.json, "PartitionN\" is that folder's root,
 * and each partition reports the cluster size its own FATX header gives.
 *
 * Covers: separate files of one name on the three partitions; the root
 * open and a listing of it; cluster sizes per partition; the raw device
 * still being the image; a format emptying only its own partition's folder;
 * the mapping surviving a restart (a second xbox_path_init); an existing
 * install (a populated Cache, a formatted Partition5.img, no volumes.json)
 * reaching its files through PartitionN\ before any link; an existing
 * install with no header at all, claimed by the Z: link.
 *
 * Cross-platform: Win32 backend on Windows and Proton, POSIX elsewhere.
 */
#include "kernel.h"

#include <stdint.h>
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

static void check(int ok, const char *what, unsigned got)
{
    printf("  %-64s %s", what, ok ? "PASS" : "FAIL");
    if (!ok) printf(" -- got 0x%08X", got);
    putchar('\n');
    if (!ok) failures++;
}

static void ansi(XBOX_ANSI_STRING *s, XBOX_OBJECT_ATTRIBUTES *oa, const char *p, HANDLE root)
{
    s->Length = (USHORT)strlen(p);
    s->MaximumLength = (USHORT)(s->Length + 1);
    s->Buffer = (PCHAR)p;
    oa->RootDirectory = root;
    oa->ObjectName = s;
    oa->Attributes = 0x40;
}

/* FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_FREE_SPACE_QUERY,
 * as XMountUtilityDrive opens a volume. */
static HANDLE open_dir(const char *p)
{
    XBOX_ANSI_STRING s; XBOX_OBJECT_ATTRIBUTES oa; XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    ansi(&s, &oa, p, NULL);
    if (xbox_NtCreateFile(&h, 0x80100000u, &oa, &ios, NULL, 0, 3, XBOX_FILE_OPEN,
                          0x00800021u) != 0)
        return NULL;
    return h;
}

/* Write `text` to a file (created or replaced), relative to root if given. */
static NTSTATUS put(const char *p, HANDLE root, const char *text)
{
    XBOX_ANSI_STRING s; XBOX_OBJECT_ATTRIBUTES oa; XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    NTSTATUS st;
    ansi(&s, &oa, p, root);
    st = xbox_NtCreateFile(&h, 0xC0100000u, &oa, &ios, NULL, 0x80, 0,
                           XBOX_FILE_OVERWRITE_IF, 0x60);
    if (st) return st;
    st = xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, (PVOID)text, (ULONG)strlen(text), NULL);
    xbox_NtClose(h);
    return st;
}

/* The file's text ("" when it cannot be opened). */
static const char *get(const char *p, HANDLE root)
{
    static char buf[64];
    XBOX_ANSI_STRING s; XBOX_OBJECT_ATTRIBUTES oa; XBOX_IO_STATUS_BLOCK ios;
    HANDLE h = NULL;
    buf[0] = 0;
    ansi(&s, &oa, p, root);
    if (xbox_NtCreateFile(&h, 0x80100000u, &oa, &ios, NULL, 0, 3, XBOX_FILE_OPEN, 0x60) != 0)
        return buf;
    if (xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, sizeof buf - 1, NULL) == 0)
        buf[ios.Information < sizeof buf ? ios.Information : 0] = 0;
    xbox_NtClose(h);
    return buf;
}

static unsigned cluster_of(HANDLE h)
{
    XBOX_IO_STATUS_BLOCK ios;
    XBOX_FILE_FS_SIZE_INFORMATION info;
    memset(&info, 0, sizeof info);
    if (!h || xbox_NtQueryVolumeInformationFile(h, &ios, &info, sizeof info,
                                                XboxFileFsSizeInformation) != 0)
        return 0;
    return (unsigned)(info.BytesPerSector * info.SectorsPerAllocationUnit);
}

static unsigned cluster_bytes(const char *p)
{
    HANDLE h = open_dir(p);
    unsigned c = cluster_of(h);
    if (h) xbox_NtClose(h);
    return c;
}

/* A title's format: a FATX header at the start of the raw device. Then what
 * the bridge does on seeing it (kernel_bridge.c, NtWriteFile). */
static void format(int part, uint32_t sectors_per_cluster)
{
    char dev[64];
    unsigned char hdr[16];
    XBOX_ANSI_STRING s; XBOX_OBJECT_ATTRIBUTES oa; XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER at;
    HANDLE h = NULL;
    snprintf(dev, sizeof dev, "\\Device\\Harddisk0\\Partition%d", part);
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "FATX", 4);
    hdr[4] = 0x12; hdr[5] = 0x34;
    memcpy(hdr + 8, &sectors_per_cluster, 4);
    hdr[12] = 1;
    ansi(&s, &oa, dev, NULL);
    if (xbox_NtCreateFile(&h, 0xC0100000u, &oa, &ios, NULL, 0, 3, XBOX_FILE_OPEN, 0x20) != 0) {
        check(0, "raw device opens for the format", 0);
        return;
    }
    at.QuadPart = 0;
    xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, hdr, sizeof hdr, &at);
    xbox_NtClose(h);
    xbox_PathCacheFormatted(part);
}

static NTSTATUS link_z(const char *target)
{
    XBOX_ANSI_STRING l, t;
    l.Buffer = (PCHAR)"\\??\\Z:"; l.Length = 6; l.MaximumLength = 7;
    t.Buffer = (PCHAR)target; t.Length = (USHORT)strlen(target); t.MaximumLength = (USHORT)(t.Length + 1);
    return xbox_IoCreateSymbolicLink(&l, &t);
}

static void unlink_z(void)
{
    XBOX_ANSI_STRING l;
    l.Buffer = (PCHAR)"\\??\\Z:"; l.Length = 6; l.MaximumLength = 7;
    xbox_IoDeleteSymbolicLink(&l);
}

/* ---- host side ---------------------------------------------------------- */

static void join(char *out, size_t n, const char *root, const char *rel)
{
#if defined(_WIN32)
    char *c;
    snprintf(out, n, "%s\\%s", root, rel);
    for (c = out; *c; c++) if (*c == '/') *c = '\\';
#else
    snprintf(out, n, "%s/%s", root, rel);
#endif
}

static int host_text_is(const char *root, const char *rel, const char *text)
{
    char p[600], buf[64];
    size_t got;
    FILE *f;
    join(p, sizeof p, root, rel);
    f = fopen(p, "rb");
    if (!f) return 0;
    got = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[got] = 0;
    return strcmp(buf, text) == 0;
}

static int host_exists(const char *root, const char *rel)
{
    char p[600];
    FILE *f;
    join(p, sizeof p, root, rel);
    f = fopen(p, "rb");
    if (f) { fclose(f); return 1; }
#if defined(_WIN32)
    return GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES;
#else
    {
        struct stat st;
        return stat(p, &st) == 0;
    }
#endif
}

static void host_put(const char *root, const char *rel, const void *data, size_t n)
{
    char p[600];
    FILE *f;
    join(p, sizeof p, root, rel);
    f = fopen(p, "wb");
    if (f) { fwrite(data, 1, n, f); fclose(f); }
}

static void host_mkdir(const char *root, const char *rel)
{
    char p[600];
    join(p, sizeof p, root, rel);
#if defined(_WIN32)
    CreateDirectoryA(p, NULL);
#else
    mkdir(p, 0755);
#endif
}

static int host_file_has(const char *root, const char *rel, const char *needle)
{
    char p[600], buf[2048];
    size_t got;
    FILE *f;
    join(p, sizeof p, root, rel);
    f = fopen(p, "rb");
    if (!f) return 0;
    got = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[got] = 0;
    return strstr(buf, needle) != NULL;
}

static void make_root(char *root, size_t n, const char *tag)
{
#if defined(_WIN32)
    char tmp[MAX_PATH];
    unsigned k = 0;
    GetTempPathA(MAX_PATH, tmp);
    do snprintf(root, n, "%scachepart-%s-%lu-%u", tmp, tag,
                (unsigned long)GetCurrentProcessId(), k);
    while (!CreateDirectoryA(root, NULL) && ++k < 1000);
#else
    char tmpl[64];
    snprintf(tmpl, sizeof tmpl, "/tmp/cachepart-%s-XXXXXX", tag);
    if (!mkdtemp(tmpl)) exit(2);
    snprintf(root, n, "%s", tmpl);
#endif
}

/* Is `name` in the listing of a directory handle? */
static int listed(HANDLE dir, const char *name)
{
    union { XBOX_FILE_DIRECTORY_INFORMATION e; char raw[1024]; } u;
    XBOX_IO_STATUS_BLOCK ios;
    BOOLEAN restart = TRUE;
    int k;
    for (k = 0; k < 64; k++) {
        if (xbox_NtQueryDirectoryFile(dir, NULL, NULL, NULL, &ios, &u, sizeof u,
                                      XboxFileDirectoryInformation, NULL, restart) != 0)
            return 0;
        restart = FALSE;
        if (u.e.FileNameLength == strlen(name) && !memcmp(u.e.FileName, name, u.e.FileNameLength))
            return 1;
    }
    return 0;
}

#if !defined(_WIN32)
#include <dirent.h>
/* --install DIR...: a scratch copy of a game's save dir, as each AntBox game
 * has one (a Cache folder in use, Partition5.img formatted). After the path
 * layer starts on it and Z: is mounted where the cache table had it (the
 * formatted partition), every file in Cache must be Z:'s, unmoved, and the
 * drive must answer its header's cluster size. */
/* Every file under host folder `hdir` (guest folder `gdir`) reads through
 * the guest path with its bytes. Counts in *files and *seen. */
static void walk(const char *hdir, const char *gdir, int *files, int *seen)
{
    DIR *d = opendir(hdir);
    struct dirent *e;
    struct stat st;
    char hp[1200], gp[1200], host[17];

    while (d && (e = readdir(d)) != NULL) {
        FILE *f;
        size_t n;
        XBOX_ANSI_STRING s; XBOX_OBJECT_ATTRIBUTES oa; XBOX_IO_STATUS_BLOCK ios;
        HANDLE h = NULL;
        char buf[17] = {0};

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        snprintf(hp, sizeof hp, "%s/%s", hdir, e->d_name);
        snprintf(gp, sizeof gp, "%s\\%s", gdir, e->d_name);
        if (stat(hp, &st) == 0 && S_ISDIR(st.st_mode)) {
            walk(hp, gp, files, seen);
            continue;
        }
        (*files)++;
        f = fopen(hp, "rb");
        n = f ? fread(host, 1, 16, f) : 0;
        if (f) fclose(f);
        ansi(&s, &oa, gp, NULL);
        if (xbox_NtCreateFile(&h, 0x80100000u, &oa, &ios, NULL, 0, 3, XBOX_FILE_OPEN, 0x40) == 0) {
            if (n == 0 || (xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, (ULONG)n, NULL) == 0
                           && ios.Information == n && !memcmp(buf, host, n)))
                (*seen)++;
            else
                printf("    differs: %s\n", gp);
            xbox_NtClose(h);
        } else {
            printf("    missing: %s\n", gp);
        }
    }
    if (d) closedir(d);
}

static int check_install(const char *dir)
{
    char cache[600], zpath[64];
    int files = 0, seen = 0, part = 0, p;
    unsigned got;

    printf("install %s\n", dir);
    for (p = 3; p <= 5; p++) {
        char img[600];
        unsigned char hdr[4] = {0};
        FILE *f;
        snprintf(img, sizeof img, "%s/Partition%d.img", dir, p);
        f = fopen(img, "rb");
        if (f) {
            if (fread(hdr, 1, 4, f) == 4 && !memcmp(hdr, "FATX", 4) && !part) part = p;
            fclose(f);
        }
    }
    xbox_path_init(dir, dir);
    snprintf(zpath, sizeof zpath, "\\Device\\Harddisk0\\Partition%d", part ? part : 5);
    check(part != 0, "one cache image is formatted", (unsigned)part);
    check(link_z(zpath) == 0, "Z: mounted on it", 0);
    snprintf(cache, sizeof cache, "%s/Cache", dir);
    walk(cache, "Z:", &files, &seen);
    check(files == seen, "every Cache file is Z:'s, with its bytes", (unsigned)(files - seen));
    printf("    (%d files)\n", files);
    got = cluster_bytes("Z:\\");
    check(got == 0x4000 || got == 0x8000 || got == 0x10000, "Z:\\ answers a utility cluster size", got);
    check(host_file_has(dir, "volumes.json", "\"Cache\""), "volumes.json names Cache", 0);
    {
        int f2 = 0, s2 = 0;
        char p3[600];
        snprintf(p3, sizeof p3, "%s/Partition3", dir);
        walk(p3, "\\Device\\Harddisk0\\Partition3", &f2, &s2);
        check(f2 == 0, "nothing appeared in Partition3", (unsigned)f2);
    }
    unlink_z();
    return 0;
}
#endif

int main(int argc, char **argv)
{
    char root[512], old[512], bare[512];
    HANDLE h;
    unsigned got;

#if !defined(_WIN32)
    if (argc > 2 && !strcmp(argv[1], "--install")) {
        int k;
        setvbuf(stdout, NULL, _IONBF, 0);
        for (k = 2; k < argc; k++)
            check_install(argv[k]);
        printf("%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures,
               failures == 1 ? "" : "s");
        return failures ? 1 : 0;
    }
#endif
    if (argc > 1 && !freopen(argv[1], "w", stdout)) return 2;
    setvbuf(stdout, NULL, _IONBF, 0);

    /* ---- a new install ---- */
    make_root(root, sizeof root, "new");
    xbox_path_init(root, root);
    xbox_file_set_init_flags(0);

    printf("a new install: the title formats Partition5 (64 KB) and mounts Z: on it\n");
    format(5, 128);
    check(link_z("\\Device\\Harddisk0\\Partition5") == 0, "Z: linked to Partition5", 0);
    check(put("Z:\\a.txt", NULL, "five") == 0, "Z:\\a.txt written", 0);
    check(host_text_is(root, "Cache/a.txt", "five"), "Z:'s partition is the Cache folder", 0);
    check(host_file_has(root, "volumes.json", "\"Cache\""), "volumes.json records it", 0);

    printf("the other two partitions are volumes of their own\n");
    check(put("\\Device\\Harddisk0\\Partition4\\a.txt", NULL, "four") == 0, "Partition4\\a.txt written", 0);
    check(put("\\Device\\Harddisk0\\Partition3\\a.txt", NULL, "three") == 0, "Partition3\\a.txt written", 0);
    check(host_text_is(root, "Partition4/a.txt", "four"), "Partition4 is <save>/Partition4", 0);
    check(host_text_is(root, "Partition3/a.txt", "three"), "Partition3 is <save>/Partition3", 0);
    check(!strcmp(get("Z:\\a.txt", NULL), "five"), "Z:\\a.txt is still Partition5's", 0);
    check(!strcmp(get("\\Device\\Harddisk0\\Partition5\\a.txt", NULL), "five"),
          "Partition5\\a.txt is the same file as Z:\\a.txt", 0);

    printf("PartitionN\\ is the volume's root directory\n");
    h = open_dir("\\Device\\Harddisk0\\Partition4\\");
    check(h != NULL, "Partition4\\ opens as a directory", 0);
    check(h && !strcmp(get("a.txt", h), "four"), "a.txt relative to it is Partition4's", 0);
    check(h && listed(h, "a.txt"), "its listing has a.txt", 0);
    if (h) xbox_NtClose(h);
    h = open_dir("Z:\\");
    check(h != NULL, "Z:\\ opens as a directory", 0);
    check(h && listed(h, "a.txt"), "Z:\\'s listing has a.txt", 0);
    check(h && !listed(h, "Partition0.img"), "and not the save dir's images", 0);
    if (h) xbox_NtClose(h);

    printf("cluster sizes are per partition\n");
    got = cluster_bytes("\\Device\\Harddisk0\\Partition5\\");
    check(got == 0x10000, "Partition5\\ (formatted 128 sectors): 64 KB", got);
    got = cluster_bytes("Z:\\");
    check(got == 0x10000, "Z:\\: 64 KB", got);
    got = cluster_bytes("\\Device\\Harddisk0\\Partition5");
    check(got == 0x10000, "the raw Partition5 opened as a directory: 64 KB", got);
    got = cluster_bytes("\\Device\\Harddisk0\\Partition4\\");
    check(got == 0x4000, "Partition4\\ (unformatted, init flags 0): 16 KB", got);
    format(3, 64);
    got = cluster_bytes("\\Device\\Harddisk0\\Partition3\\");
    check(got == 0x8000, "Partition3\\ after a 64-sector format: 32 KB", got);
    {
        XBOX_ANSI_STRING s; XBOX_OBJECT_ATTRIBUTES oa; XBOX_IO_STATUS_BLOCK ios;
        HANDLE f = NULL;
        ansi(&s, &oa, "Z:\\a.txt", NULL);
        got = 0;
        if (xbox_NtCreateFile(&f, 0x80100000u, &oa, &ios, NULL, 0, 3, XBOX_FILE_OPEN, 0x60) == 0) {
            got = cluster_of(f);
            xbox_NtClose(f);
        }
        check(got == 0x10000, "a file handle on Z: answers its volume's 64 KB", got);
    }
    got = cluster_bytes("\\Device\\Harddisk0\\Partition1\\");
    check(got == 0x4000, "Partition1 keeps 16 KB", got);

    printf("a format empties its own partition only\n");
    check(!host_exists(root, "Partition3/a.txt"), "Partition3's a.txt went with its format", 0);
    check(host_text_is(root, "Cache/a.txt", "five"), "Cache (Partition5) kept its file", 0);
    check(host_text_is(root, "Partition4/a.txt", "four"), "Partition4 kept its file", 0);

    printf("the raw device is still the image\n");
    {
        XBOX_ANSI_STRING s; XBOX_OBJECT_ATTRIBUTES oa; XBOX_IO_STATUS_BLOCK ios;
        char b[4] = {0};
        LARGE_INTEGER at;
        HANDLE f = NULL;
        at.QuadPart = 0;
        ansi(&s, &oa, "\\Device\\Harddisk0\\Partition5", NULL);
        got = (unsigned)xbox_NtCreateFile(&f, 0x80100000u, &oa, &ios, NULL, 0, 3, XBOX_FILE_OPEN, 0x60);
        if (got == 0) {
            xbox_NtReadFile(f, NULL, NULL, NULL, &ios, b, 4, &at);
            xbox_NtClose(f);
        }
        check(got == 0 && !memcmp(b, "FATX", 4), "Partition5 (no separator) reads its FATX header", got);
    }

    printf("the mapping survives a restart\n");
    unlink_z();
    xbox_path_init(root, root);
    check(!strcmp(get("\\Device\\Harddisk0\\Partition5\\a.txt", NULL), "five"),
          "after it, Partition5 is still the Cache folder", 0);
    check(!strcmp(get("\\Device\\Harddisk0\\Partition4\\a.txt", NULL), "four"),
          "and Partition4 still its own", 0);
    check(link_z("\\Device\\Harddisk0\\Partition4\\") == 0, "Z: moved to Partition4", 0);
    check(!strcmp(get("Z:\\a.txt", NULL), "four"), "Z:\\ is then Partition4's folder", 0);
    check(!strcmp(get("\\Device\\Harddisk0\\Partition5\\a.txt", NULL), "five"),
          "Cache stays with Partition5", 0);
    unlink_z();

    /* ---- an existing install: what every AntBox game's save dir holds ---- */
    printf("an existing install: Cache in use, Partition5.img formatted, no volumes.json\n");
    make_root(old, sizeof old, "old");
    host_mkdir(old, "Cache");
    host_put(old, "Cache/Control.cache", "cached", 6);
    {
        unsigned char hdr[16] = { 'F','A','T','X', 0x47,0x42,0xCA,0x4D, 0x20,0,0,0, 1,0,0,0 };
        host_put(old, "Partition5.img", hdr, sizeof hdr);
    }
    xbox_path_init(old, old);
    check(!strcmp(get("\\Device\\Harddisk0\\Partition5\\Control.cache", NULL), "cached"),
          "Partition5\\ reaches the old Cache before any link", 0);
    check(!strcmp(get("\\Device\\Harddisk0\\Partition3\\Control.cache", NULL), ""),
          "Partition3 does not see it", 0);
    check(host_text_is(old, "Cache/Control.cache", "cached"), "nothing was moved", 0);
    check(host_file_has(old, "volumes.json", "\"Cache\""), "volumes.json written", 0);
    check(link_z("\\Device\\Harddisk0\\Partition5") == 0
              && !strcmp(get("Z:\\Control.cache", NULL), "cached"),
          "Z: on Partition5 reads it", 0);
    got = cluster_bytes("Z:\\");
    check(got == 0x4000, "Z:\\ answers the header's 32 sectors: 16 KB", got);
    unlink_z();

    printf("an existing install with no header: the Z: link claims Cache\n");
    make_root(bare, sizeof bare, "bare");
    host_mkdir(bare, "Cache");
    host_put(bare, "Cache/old.dat", "old", 3);
    xbox_path_init(bare, bare);
    check(link_z("\\Device\\Harddisk0\\Partition4") == 0, "Z: linked to Partition4", 0);
    check(!strcmp(get("Z:\\old.dat", NULL), "old"), "Z:\\old.dat is the old Cache file", 0);
    check(!strcmp(get("\\Device\\Harddisk0\\Partition5\\old.dat", NULL), ""),
          "Partition5 does not see it", 0);
    unlink_z();

    printf("two formatted images, files in Cache, no volumes.json: a format waits for Z:\n");
    {
        char two[512];
        unsigned char hdr[16] = { 'F','A','T','X', 1,2,3,4, 0x20,0,0,0, 1,0,0,0 };
        make_root(two, sizeof two, "two");
        host_mkdir(two, "Cache");
        host_put(two, "Cache/keep.dat", "keep", 4);
        host_put(two, "Partition3.img", hdr, sizeof hdr);
        host_put(two, "Partition5.img", hdr, sizeof hdr);
        xbox_path_init(two, two);
        format(3, 32);
        check(host_text_is(two, "Cache/keep.dat", "keep"), "a format of Partition3 leaves Cache alone", 0);
        check(link_z("\\Device\\Harddisk0\\Partition5") == 0
                  && !strcmp(get("Z:\\keep.dat", NULL), "keep"),
              "Z: on Partition5 then claims it", 0);
        unlink_z();
    }

    printf("%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}

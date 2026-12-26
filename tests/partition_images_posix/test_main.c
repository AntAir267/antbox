/*
 * Partition images hold only what is written -- POSIX host.
 *
 * The partition device images (<save>/Partition1-5.img) were ftruncated to
 * the full partition size: a hole on disk, but 5 GB that every copy of the
 * save folder writes out (a remote copy crawled on them) and that a drive
 * without sparse files holds in full. Now an image is only as long as what a
 * title wrote; the partition's size comes from the synthesised table, and a
 * read past the image's end reads zeros up to the partition's end. An image
 * from before, exactly full size, is cut after its last data (sparse) or
 * emptied (fully allocated: a copy). From cdetv/xboxrecomp 702aea61,
 * tests/partition_images (MIT, Win32); this is the POSIX side.
 *
 * Linux (SEEK_DATA/SEEK_HOLE on the build directory's filesystem).
 */
#include "kernel.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

/* Weak, so the test also links against a runtime from before the change
 * and fails there rather than not building. */
int       xbox_partition_image_number(const char *host_path);
ULONGLONG xbox_partition_image_bytes(int n);
ULONGLONG xbox_PartitionHandleBytes(HANDLE h);
#pragma weak xbox_partition_image_number
#pragma weak xbox_partition_image_bytes
#pragma weak xbox_PartitionHandleBytes
static unsigned long long part_bytes(int n)
{
    static const unsigned long long sectors[6] = {
        0, 0x465400ull, 0xFA000ull, 0x177000ull, 0x177000ull, 0x177000ull };
    if (xbox_partition_image_bytes)
        return xbox_partition_image_bytes(n);
    return (n >= 1 && n <= 5) ? sectors[n] * 512ull : 0;
}
#define xbox_partition_image_bytes(n) part_bytes(n)
#define xbox_partition_image_number(p) \
    (xbox_partition_image_number ? (xbox_partition_image_number)(p) : -1)
#define xbox_PartitionHandleBytes(h) \
    (xbox_PartitionHandleBytes ? (xbox_PartitionHandleBytes)(h) : 0ull)

static char s_root[512], s_game[600], s_save[600];
static int s_ok = 1;

#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL line %d: ", __LINE__); \
    printf(__VA_ARGS__); putchar('\n'); s_ok = 0; } else { printf("  ok: "); \
    printf(__VA_ARGS__); putchar('\n'); } } while (0)

static void image_path(int p, char *out, size_t n)
{
    snprintf(out, n, "%s/Partition%d.img", s_save, p);
}

static long long file_len(int p)
{
    char path[700];
    struct stat st;
    image_path(p, path, sizeof path);
    return stat(path, &st) == 0 ? (long long)st.st_size : -1;
}

/* An image as the old path init left it: full partition size. Sparse with
 * `data` bytes of 0x5A at the start, or (sparse == 0) fully allocated. */
static void make_old_image(int p, int sparse, size_t data)
{
    char path[700];
    unsigned long long full = xbox_partition_image_bytes(p);
    int fd;
    image_path(p, path, sizeof path);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { CHECK(0, "make image %d", p); return; }
    if (sparse) {
        if (data) {
            uint8_t *buf = malloc(data);
            memset(buf, 0x5A, data);
            if (write(fd, buf, data) != (ssize_t)data) CHECK(0, "write image %d", p);
            free(buf);
        }
        if (ftruncate(fd, (off_t)full) != 0) CHECK(0, "size image %d", p);
    } else {
        /* Fully allocated, as a copy leaves it. 750 MB of real blocks is
         * too much for a test: posix_fallocate makes them without writing. */
        int e = posix_fallocate(fd, 0, (off_t)full);
        if (e) CHECK(0, "fallocate image %d: %s", p, strerror(e));
    }
    close(fd);
}

static NTSTATUS open_device(const char *xbox, ULONG options, HANDLE *h)
{
    XBOX_ANSI_STRING name;
    XBOX_OBJECT_ATTRIBUTES oa;
    XBOX_IO_STATUS_BLOCK ios;
    name.Length = (USHORT)strlen(xbox);
    name.MaximumLength = name.Length + 1;
    name.Buffer = (PCHAR)xbox;
    oa.RootDirectory = NULL;
    oa.ObjectName = &name;
    oa.Attributes = 0;
    return xbox_NtCreateFile(h, 0xC0100000u /* GENERIC_READ|WRITE|SYNC */,
                             &oa, &ios, NULL, 0, 0, XBOX_FILE_OPEN, options | 0x20);
}

static NTSTATUS read_at(HANDLE h, long long off, uint8_t *buf, ULONG len, ULONG *got)
{
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER o;
    NTSTATUS st;
    o.QuadPart = off;
    memset(buf, 0xCC, len);
    memset(&ios, 0, sizeof(ios));
    st = xbox_NtReadFile(h, NULL, NULL, NULL, &ios, buf, len, off >= 0 ? &o : NULL);
    *got = (ULONG)ios.Information;
    return st;
}

static int all(const uint8_t *buf, ULONG len, uint8_t v)
{
    ULONG i;
    for (i = 0; i < len; i++)
        if (buf[i] != v)
            return 0;
    return 1;
}

static void rm_tree_known(void)
{
    static const char *subs[] = { "TitleData", "UserData", "Cache", "SystemData", "TitleCache" };
    char path[700];
    int p;
    for (p = 0; p <= 5; p++) {
        image_path(p, path, sizeof path);
        unlink(path);
    }
    for (p = 0; p < 5; p++) {
        snprintf(path, sizeof path, "%s/%s", s_save, subs[p]);
        rmdir(path);
    }
    rmdir(s_save);
    rmdir(s_game);
    rmdir(s_root);
}

int main(void)
{
    char path[700], cwd[400];
    static uint8_t buf[8192];
    const unsigned long long z = xbox_partition_image_bytes(5);
    HANDLE h;
    NTSTATUS st;
    ULONG got;

    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(z == 0x177000ull * 512, "Z: size %llu", z);
    CHECK(xbox_partition_image_bytes(0) == 0 && xbox_partition_image_bytes(6) == 0,
          "sizes outside 1-5");

    /* The build directory: a real filesystem with holes, not the shared /tmp. */
    if (!getcwd(cwd, sizeof cwd)) return 2;
    snprintf(s_root, sizeof s_root, "%s/partimgXXXXXX", cwd);
    if (!mkdtemp(s_root)) return 2;
    snprintf(s_game, sizeof s_game, "%s/game", s_root);
    snprintf(s_save, sizeof s_save, "%s/save", s_root);
    mkdir(s_game, 0755);
    mkdir(s_save, 0755);

    /* Images from before: 3 sparse with 4 KB written, 4 fully allocated (a
     * copy), 2 not full size (already sized by writes: left alone). */
    make_old_image(3, 1, 4096);
    make_old_image(4, 0, 0);
    image_path(2, path, sizeof path);
    {
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        memset(buf, 0x33, 1000);
        if (fd < 0 || write(fd, buf, 1000) != 1000) CHECK(0, "write Partition2");
        if (fd >= 0) close(fd);
    }

    xbox_path_init(s_game, s_save);

    CHECK(file_len(1) == 0, "Partition1 new: %lld", file_len(1));
    CHECK(file_len(5) == 0, "Partition5 new: %lld", file_len(5));
    CHECK(file_len(2) == 1000, "Partition2 not full size kept: %lld", file_len(2));
    CHECK(file_len(3) >= 4096 && file_len(3) <= 65536,
          "Partition3 cut after its data: %lld", file_len(3));
    CHECK(file_len(4) == (long long)xbox_partition_image_bytes(4), "Partition4 fully allocated kept: %lld", file_len(4));

    {
        char w[700];
        snprintf(w, sizeof w, "%s/Partition5.img", s_save);
        CHECK(xbox_partition_image_number(w) == 5, "number of Partition5.img");
        snprintf(w, sizeof w, "%s/Partition0.img", s_save);
        CHECK(xbox_partition_image_number(w) == 0, "Partition0 is no sized image");
        snprintf(w, sizeof w, "%s/Partition5.img", s_game);
        CHECK(xbox_partition_image_number(w) == 0, "outside the save dir");
    }

    st = open_device("\\Device\\Harddisk0\\Partition3", 0, &h);
    CHECK(st == 0, "open Partition3: 0x%08X", (unsigned)st);
    if (st == 0) {
        st = read_at(h, 4096 - 512, buf, 1024, &got);
        CHECK(st == 0 && got == 1024 && all(buf, 512, 0x5A) && all(buf + 512, 512, 0),
              "read across the image's end: st 0x%08X got %lu", (unsigned)st, (unsigned long)got);
        xbox_NtClose(h);
    }

    st = open_device("\\Device\\Harddisk0\\Partition5", 0, &h);
    CHECK(st == 0, "open Partition5: 0x%08X", (unsigned)st);
    if (st == 0) {
        XBOX_IO_STATUS_BLOCK ios;
        XBOX_FILE_STANDARD_INFORMATION si;
        XBOX_FILE_NETWORK_OPEN_INFORMATION ni;
        LARGE_INTEGER o;

        CHECK(xbox_PartitionHandleBytes(h) == z, "handle size");

        st = read_at(h, 0x10000000, buf, 4096, &got);
        CHECK(st == 0 && got == 4096 && all(buf, 4096, 0),
              "read deep inside: st 0x%08X got %lu", (unsigned)st, (unsigned long)got);
        st = read_at(h, (long long)z - 256, buf, 512, &got);
        CHECK(st == 0 && got == 256 && all(buf, 256, 0) && all(buf + 256, 256, 0xCC),
              "read across the partition end: st 0x%08X got %lu", (unsigned)st, (unsigned long)got);
        st = read_at(h, (long long)z, buf, 512, &got);
        CHECK(st == STATUS_END_OF_FILE && got == 0,
              "read at the partition end: st 0x%08X got %lu", (unsigned)st, (unsigned long)got);

        memset(buf, 0xA5, 512);
        o.QuadPart = 0x10000;
        memset(&ios, 0, sizeof(ios));
        st = xbox_NtWriteFile(h, NULL, NULL, NULL, &ios, buf, 512, &o);
        CHECK(st == 0 && ios.Information == 512, "write: 0x%08X", (unsigned)st);
        st = read_at(h, 0x10000 - 512, buf, 1536, &got);
        CHECK(st == 0 && got == 1536 && all(buf, 512, 0) && all(buf + 512, 512, 0xA5) &&
              all(buf + 1024, 512, 0), "read back the write: st 0x%08X got %lu",
              (unsigned)st, (unsigned long)got);

        {
            XBOX_FILE_POSITION_INFORMATION pi;
            pi.CurrentByteOffset.QuadPart = 0x20000;
            xbox_NtSetInformationFile(h, &ios, &pi, sizeof(pi), XboxFilePositionInformation);
            st = read_at(h, -1, buf, 1024, &got);
            CHECK(st == 0 && got == 1024 && all(buf, 1024, 0), "sequential read: 0x%08X",
                  (unsigned)st);
            memset(&pi, 0, sizeof(pi));
            xbox_NtQueryInformationFile(h, &ios, &pi, sizeof(pi), XboxFilePositionInformation);
            CHECK(pi.CurrentByteOffset.QuadPart == 0x20000 + 1024, "position after: %lld",
                  (long long)pi.CurrentByteOffset.QuadPart);
        }

        memset(&si, 0, sizeof(si));
        st = xbox_NtQueryInformationFile(h, &ios, &si, sizeof(si), XboxFileStandardInformation);
        CHECK(st == 0 && (unsigned long long)si.EndOfFile.QuadPart == z, "standard info end: %lld",
              (long long)si.EndOfFile.QuadPart);
        memset(&ni, 0, sizeof(ni));
        st = xbox_NtQueryInformationFile(h, &ios, &ni, sizeof(ni), XboxFileNetworkOpenInformation);
        CHECK(st == 0 && (unsigned long long)ni.EndOfFile.QuadPart == z, "network-open info end: %lld",
              (long long)ni.EndOfFile.QuadPart);
        xbox_NtClose(h);
        CHECK(xbox_PartitionHandleBytes(h) == 0, "handle forgotten after close");
        CHECK(file_len(5) == 0x10000 + 512, "image after the write: %lld", file_len(5));
    }

    st = open_device("\\Device\\Harddisk0\\Partition1", 1 /* DIRECTORY */, &h);
    CHECK(st == 0, "directory open of Partition1: 0x%08X", (unsigned)st);
    if (st == 0) {
        CHECK(xbox_PartitionHandleBytes(h) == 0, "directory handle is no image");
        xbox_NtClose(h);
    }

    {
        long long len3 = file_len(3);
        xbox_path_init(s_game, s_save);
        CHECK(file_len(5) == 0x10000 + 512 && file_len(3) == len3, "second start");
    }

    rm_tree_known();
    printf("partition_images_posix: %s\n", s_ok ? "ALL PASS" : "FAILED");
    return s_ok ? 0 : 1;
}

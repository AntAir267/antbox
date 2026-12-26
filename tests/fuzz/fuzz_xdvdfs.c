/*
 * fuzz_xdvdfs - the disc image reader (src/install/xdvdfs.c): open, every
 * directory walked, the sorted list, a lookup of each path and a read of
 * each file's first and last bytes.
 *
 * Input: [u32 root sector][u32 root size][u32 extra sectors][u8 base index]
 * then the bytes placed at the image's sector 33 onwards. The harness builds
 * the rest of the image: zeros up to the partition base, the volume
 * descriptor at sector 32 (magic at both ends, the root's sector and size
 * from the input), then the input, then `extra` sectors of zeros (sparse) so
 * that directories and files may point past the input. Inputs stay small
 * while the reader sees a whole image.
 */
#define _GNU_SOURCE
#include "fuzz.h"
#include "xdvdfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static const uint64_t k_base[] = { 0x00000000, 0x0000FD90, 0x00002080, 0x00030600 };

static int s_fd = -1;

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fz f = { data, size };
    uint8_t d[XDVDFS_SECTOR];
    uint32_t root = fz_u32(&f), root_size = fz_u32(&f), extra = fz_u32(&f) & 0xFFFFu;
    uint64_t base = k_base[fz_u8(&f) & 3u], at;
    xdvdfs_image *img = NULL;
    char err[256];
    unsigned i;
    volatile uint8_t sink = 0;

    if (s_fd < 0) {
        s_fd = memfd_create("xdvdfs", 0);
        if (s_fd < 0)
            abort();
    }
    if (ftruncate(s_fd, 0) != 0)
        abort();
    memset(d, 0, sizeof d);
    memcpy(d, "MICROSOFT*XBOX*MEDIA", 20);
    memcpy(d + 0x14, &root, 4);
    memcpy(d + 0x18, &root_size, 4);
    memcpy(d + 0x7EC, "MICROSOFT*XBOX*MEDIA", 20);
    at = base + 32u * XDVDFS_SECTOR;
    if (pwrite(s_fd, d, sizeof d, (off_t)at) != (ssize_t)sizeof d)
        abort();
    at += XDVDFS_SECTOR;
    if (f.n && pwrite(s_fd, f.p, f.n, (off_t)at) != (ssize_t)f.n)
        abort();
    at += f.n + (uint64_t)extra * XDVDFS_SECTOR;
    if (ftruncate(s_fd, (off_t)at) != 0)
        abort();

    if (xdvdfs_open_fd(s_fd, &img, err, sizeof err) != XDVDFS_OK)
        return 0;
    {
        unsigned n = xdvdfs_count(img);
        const xdvdfs_file *files = xdvdfs_files(img);
        for (i = 0; i < n && i < 4096; i++) {
            const xdvdfs_file *hit = xdvdfs_find(img, files[i].path);
            uint8_t b[16];
            if (!hit)
                abort();   /* every listed path must be found again */
            if (files[i].size) {
                size_t k = files[i].size < sizeof b ? files[i].size : sizeof b;
                if (xdvdfs_read(img, &files[i], 0, b, k))
                    sink ^= b[0];
                if (xdvdfs_read(img, &files[i], files[i].size - 1u, b, 1))
                    sink ^= b[0];
            }
            /* a read past the end must be refused */
            if (xdvdfs_read(img, &files[i], files[i].size, b, 1))
                abort();
        }
        (void)xdvdfs_find(img, "default.xbe");
        (void)xdvdfs_find(img, "\\media\\x");
    }
    xdvdfs_close(img);
    (void)sink;
    return 0;
}

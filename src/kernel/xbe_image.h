/*
 * xbe_image.h - the XBE loader's reads of the image: the header copied to
 * 0x10000, the section table walked and each section copied to its VA, the
 * TLS directory and the kernel thunk table. Split out of xbox_memory_layout.c
 * so tests/fuzz can run exactly the loader's code on an image and a plain
 * buffer standing in for guest memory; the memory layout calls these.
 *
 * `guest` is the host address of guest VA 0 (xbox_GetMemoryOffset()); every
 * guest VA the loader touches is guest + va. `ram_top` is the end of guest
 * RAM the sections may occupy (XBOX_TOTAL_RAM).
 *
 * Everything in the image is data: a field that points outside the image or
 * outside RAM leaves that part out and says so, it is never followed.
 */
#ifndef XBE_IMAGE_H
#define XBE_IMAGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* XBE header field offsets (per xboxdevwiki.net/Xbe) */
#define XBE_MAGIC_OFFSET           0x0000
#define XBE_BASE_ADDR_OFFSET       0x0104
#define XBE_HEADER_SIZE_OFFSET     0x0108
#define XBE_CERT_ADDR_OFFSET       0x0118
#define XBE_SECTION_COUNT_OFFSET   0x011C
#define XBE_SECTION_HEADERS_OFFSET 0x0120
#define XBE_INIT_FLAGS_OFFSET      0x0124
#define XBE_TLS_ADDR_OFFSET        0x012C
#define XBE_KERNEL_THUNK_OFFSET    0x0158

/* XBE section header layout (56 bytes each) */
#define SECTHDR_FLAGS       0x00
#define SECTHDR_VA          0x04
#define SECTHDR_VSIZE       0x08
#define SECTHDR_RAW_OFFSET  0x0C
#define SECTHDR_RAW_SIZE    0x10
#define SECTHDR_NAME_ADDR   0x14
#define SECTHDR_SIZE        56

typedef struct xbe_load_info {
    int      verbose;            /* in: print what is loaded to stderr */
    uint32_t header_size;        /* bytes copied to the base address */
    int      have_init_flags;
    uint32_t init_flags;
    const uint16_t *title;       /* the certificate's title (40 UTF-16 chars), or NULL */
    uint32_t num_sections;
    int      sections_loaded, sections_short;
    size_t   total_bytes;
    /* in/out: widened by every section loaded (executable ones for code) */
    uint32_t image_lo, image_hi, code_lo, code_hi;
} xbe_load_info;

/* Called for each section that was placed: its name (NUL-terminated), VA and
 * virtual size. */
typedef void (*xbe_section_fn)(void *ctx, const char *name, uint32_t va, uint32_t vsize);

/* Copy the image header to guest XBOX_BASE_ADDRESS. */
void xbe_load_header(const uint8_t *xbe, size_t xbe_size, uintptr_t guest, xbe_load_info *info);

/* Walk the section table: zero each section's virtual size at its VA and copy
 * its raw data from the image. */
void xbe_load_sections(const uint8_t *xbe, size_t xbe_size, uintptr_t guest, uint32_t ram_top,
                       xbe_load_info *info, xbe_section_fn fn, void *ctx);

/* The most TLS data plus zero fill a block may hold: the memory layout puts
 * it at XBOX_REGION_TLSBLK_OFF, 0x10000 bytes below the main stack, with the
 * per-thread data at +0x200 [the layout's own choice] and fs:[4] after it. */
#define XBE_TLS_BLOCK_MAX  (0x10000u - 0x20u)

/* The image's TLS directory, read from guest memory after the sections are
 * loaded: the initialised data (start VA and size) and the block's size with
 * its zero fill, rounded as the XDK's TLS index arithmetic needs it. 0 when
 * the image has no TLS directory, or one outside RAM or larger than
 * XBE_TLS_BLOCK_MAX; 1 with the outputs. */
int xbe_tls_plan(const uint8_t *xbe, size_t xbe_size, uintptr_t guest, uint32_t ram_top,
                 uint32_t *data_start, uint32_t *init_size, uint32_t *total);

/* The kernel thunk table's VA (retail or debug key) and its entry count (up
 * to max_entries, stopping at a 0). 0 when neither key gives a VA in RAM. */
int xbe_kernel_thunks(const uint8_t *xbe, size_t xbe_size, uintptr_t guest, uint32_t ram_top,
                      uint32_t max_entries, uint32_t *thunk_va, uint32_t *count, uint32_t *raw);

#ifdef __cplusplus
}
#endif

#endif /* XBE_IMAGE_H */

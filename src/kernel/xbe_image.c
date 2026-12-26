/*
 * xbe_image.c - the XBE loader's reads of the image (xbe_image.h).
 */
#include "xbe_image.h"
#include "xbox_memory_layout.h"   /* XBOX_BASE_ADDRESS */

#include <stdio.h>
#include <string.h>

#define GVA(va) ((void *)(guest + (uintptr_t)(uint32_t)(va)))

static uint32_t rd32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

void xbe_load_header(const uint8_t *xbe, size_t xbe_size, uintptr_t guest, xbe_load_info *info)
{
    /* XBE header size is at file offset 0x0108 (SizeOfImageHeader) */
    uint32_t header_size = 0;
    if (xbe_size >= 0x10C)
        header_size = rd32(xbe + XBE_HEADER_SIZE_OFFSET);
    if (header_size == 0 || header_size > 0x10000)
        header_size = 0x1000;  /* fallback: 4KB */
    if (header_size > xbe_size)
        header_size = (uint32_t)xbe_size;
    memcpy(GVA(XBOX_BASE_ADDRESS), xbe, header_size);
    info->header_size = header_size;
    if (info->verbose)
        fprintf(stderr, "  XBE header: %u bytes at %p (Xbox VA 0x%08X)\n",
                header_size, GVA(XBOX_BASE_ADDRESS), XBOX_BASE_ADDRESS);
    /* The utility drive's cluster size lives in the init flags; the
     * file layer reports it for the cache partitions. */
    info->have_init_flags = xbe_size >= 0x128;
    if (info->have_init_flags)
        info->init_flags = rd32(xbe + XBE_INIT_FLAGS_OFFSET);
}

void xbe_load_sections(const uint8_t *xbe, size_t xbe_size, uintptr_t guest, uint32_t ram_top,
                       xbe_load_info *info, xbe_section_fn fn, void *ctx)
{
    uint32_t base_addr, num_sections, sect_headers_va, sect_headers_off, cert_off, si;

    info->num_sections = 0;
    info->title = NULL;
    /* The fields read below end at 0x124: an image shorter than that has no
     * section table (fuzz_xbe_load: an empty file read 0x104.. past it). */
    if (xbe_size < XBE_INIT_FLAGS_OFFSET) {
        if (info->verbose)
            fprintf(stderr, "  XBE: %zu bytes, too short for a header -- no sections\n", xbe_size);
        return;
    }
    base_addr = rd32(xbe + XBE_BASE_ADDR_OFFSET);
    num_sections = rd32(xbe + XBE_SECTION_COUNT_OFFSET);
    sect_headers_va = rd32(xbe + XBE_SECTION_HEADERS_OFFSET);
    sect_headers_off = sect_headers_va - base_addr;
    /* The certificate's title name (UTF-16, 40 chars at +0x0C), for
     * the framebuffer window's title bar. In 64 bits: an offset near 4 GB
     * wrapped past the check. */
    cert_off = rd32(xbe + XBE_CERT_ADDR_OFFSET) - base_addr;

    info->num_sections = num_sections;
    if ((uint64_t)cert_off + 0x0C + 80 <= xbe_size)
        info->title = (const uint16_t *)(xbe + cert_off + 0x0C);

    if (info->verbose)
        fprintf(stderr, "  XBE sections: %u (headers at file offset 0x%08X)\n",
                num_sections, sect_headers_off);

    for (si = 0; si < num_sections; si++) {
        const uint8_t *sh;
        uint32_t sec_va, sec_vsize, sec_raw_off, sec_raw_size, sec_name_va, name_off, copy_size;
        const char *sec_name = "?";
        int have_data;

        if ((uint64_t)sect_headers_off + (uint64_t)(si + 1) * SECTHDR_SIZE > xbe_size) break;

        sh = xbe + sect_headers_off + si * SECTHDR_SIZE;
        sec_va       = rd32(sh + SECTHDR_VA);
        sec_vsize    = rd32(sh + SECTHDR_VSIZE);
        sec_raw_off  = rd32(sh + SECTHDR_RAW_OFFSET);
        sec_raw_size = rd32(sh + SECTHDR_RAW_SIZE);
        sec_name_va  = rd32(sh + SECTHDR_NAME_ADDR);

        /* Read section name from XBE header: only a name that ends inside
         * the image (it is printed and compared as a C string). */
        name_off = sec_name_va - base_addr;
        if (name_off < xbe_size && memchr(xbe + name_off, 0, xbe_size - name_off))
            sec_name = (const char *)(xbe + name_off);

        /* Validate: section must fit within our 64MB mapped region (in 64
         * bits: a size near 4 GB wrapped va + size below ram_top). */
        if (sec_va < XBOX_BASE_ADDRESS || (uint64_t)sec_va + sec_vsize > ram_top)
            continue;

        /* Determine copy size (raw_size may exceed vsize due to alignment) */
        copy_size = (sec_raw_size < sec_vsize) ? sec_raw_size : sec_vsize;

        /* Zero the full virtual size first (handles BSS) */
        memset(GVA(sec_va), 0, sec_vsize);

        /*
         * Copy initialized data from XBE.
         *
         * A section whose raw data runs past the end of the buffer is a
         * truncated or corrupt image, not a BSS section, and it must not
         * be counted among the sections loaded. Reporting it as loaded is
         * how a 4MB title read through a 1MB buffer produced "Loaded
         * 17/17 sections" with every byte of every section still zero --
         * including the kernel thunk table, which then resolved 0 imports
         * and looked like a title that calls no kernel functions.
         */
        have_data = (copy_size == 0) || ((uint64_t)sec_raw_off + copy_size <= xbe_size);
        if (copy_size > 0 && have_data) {
            memcpy(GVA(sec_va), xbe + sec_raw_off, copy_size);
        } else if (!have_data) {
            if (info->verbose)
                fprintf(stderr,
                        "  WARNING: section %u (%s) raw data 0x%08X+%u runs past "
                        "the %zu-byte image -- left zeroed\n",
                        si, sec_name, sec_raw_off, copy_size, xbe_size);
            info->sections_short++;
        }

        /* Every loaded section, executable or not. Anything that writes
         * guest memory from outside the title -- the pushbuffer executor
         * clearing a surface, say -- needs to know where the title itself
         * lives, because scribbling on it is not a rendering artefact, it
         * is the title's code and globals gone. */
        if (!info->image_lo || sec_va < info->image_lo)
            info->image_lo = sec_va;
        if (sec_va + sec_vsize > info->image_hi)
            info->image_hi = sec_va + sec_vsize;

        /* Executable sections define the range indirect calls may target.
         * XBE section flag 0x04 is EXECUTABLE. */
        if (rd32(sh + SECTHDR_FLAGS) & 0x00000004u) {
            if (!info->code_lo || sec_va < info->code_lo)
                info->code_lo = sec_va;
            if (sec_va + sec_vsize > info->code_hi)
                info->code_hi = sec_va + sec_vsize;
        }

        if (have_data) {
            info->sections_loaded++;
            info->total_bytes += copy_size;
        }

        if (fn)
            fn(ctx, sec_name, sec_va, sec_vsize);

        if (info->verbose)
            fprintf(stderr, "  [%2u] %-12s VA=0x%08X vsize=%-8u raw=0x%08X rsize=%-8u%s\n",
                    si, sec_name, sec_va, sec_vsize, sec_raw_off, sec_raw_size,
                    (sec_raw_size < sec_vsize) ? " (BSS)" : "");
    }

    if (info->verbose)
        fprintf(stderr, "  Loaded %d/%u sections (%zu bytes total)\n",
                info->sections_loaded, num_sections, info->total_bytes);
}

int xbe_tls_plan(const uint8_t *xbe, size_t xbe_size, uintptr_t guest, uint32_t ram_top,
                 uint32_t *data_start, uint32_t *init_size, uint32_t *total)
{
    uint32_t tls_dir_va;
    const uint8_t *tls;
    uint32_t start, end, zero_fill, init;
    uint64_t sum;

    if (xbe_size < XBE_TLS_ADDR_OFFSET + 4)
        return 0;
    tls_dir_va = rd32(xbe + XBE_TLS_ADDR_OFFSET);
    if (!tls_dir_va)
        return 0;
    /* The directory (24 bytes) and the initialised data are read from guest
     * RAM: anything outside it is not a TLS directory a title could have. */
    if (tls_dir_va < XBOX_BASE_ADDRESS || (uint64_t)tls_dir_va + 24 > ram_top)
        return 0;
    tls = (const uint8_t *)GVA(tls_dir_va);
    start = rd32(tls + 0);
    end = rd32(tls + 4);
    zero_fill = rd32(tls + 16);
    init = (end > start) ? end - start : 0;
    if (init && (start < XBOX_BASE_ADDRESS || (uint64_t)start + init > ram_top))
        return 0;
    sum = (uint64_t)init + zero_fill;
    if (sum > XBE_TLS_BLOCK_MAX)
        return 0;
    *data_start = start;
    *init_size = init;
    *total = (((uint32_t)sum + 0xF) & ~0xFu) + 4;
    return 1;
}

int xbe_kernel_thunks(const uint8_t *xbe, size_t xbe_size, uintptr_t guest, uint32_t ram_top,
                      uint32_t max_entries, uint32_t *thunk_va, uint32_t *count, uint32_t *raw)
{
    uint32_t thunk_raw, thunk_retail, thunk_debug, va, t, n = 0;

    if (xbe_size < 0x015C)
        return -1;
    thunk_raw = rd32(xbe + XBE_KERNEL_THUNK_OFFSET);
    thunk_retail = thunk_raw ^ 0x5B6D40B6;  /* retail XOR key */
    thunk_debug  = thunk_raw ^ 0xEFB1F152;  /* debug XOR key  */
    *raw = thunk_raw;
    va = (thunk_retail >= XBOX_BASE_ADDRESS && thunk_retail < ram_top) ? thunk_retail : thunk_debug;
    *thunk_va = va;
    /* Validate: thunk VA should be within our mapped region */
    if (!(va >= XBOX_BASE_ADDRESS && va < ram_top))
        return 0;
    /* Count thunk entries by scanning until we hit 0, inside RAM */
    if (max_entries > (ram_top - va) / 4)
        max_entries = (ram_top - va) / 4;
    for (t = 0; t < max_entries; t++) {
        uint32_t entry = *(volatile uint32_t *)GVA(va + t * 4);
        if (entry == 0) break;
        n++;
    }
    *count = n;
    return 1;
}

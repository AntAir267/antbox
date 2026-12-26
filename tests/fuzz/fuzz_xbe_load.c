/*
 * fuzz_xbe_load - the XBE loader (src/kernel/xbe_image.c) on an image: the
 * header copy, the section walk (zero each section, copy its raw data, its
 * name read as the memory layout reads it), the certificate title, the TLS
 * directory and the block the memory layout then fills, and the kernel thunk
 * table. Guest memory is a plain 64 MB buffer (XBOX_TOTAL_RAM) plus the
 * thunk scan's slack: past RAM the real layout has its mirrors there.
 */
#include "fuzz.h"
#include "xbe_image.h"
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>

#define THUNK_SLOTS 378u   /* XBOX_KERNEL_THUNK_TABLE_SIZE */

static uint8_t *s_ram;
static volatile uint32_t s_sink;

static void on_section(void *ctx, const char *name, uint32_t va, uint32_t vsize)
{
    (void)ctx;
    /* as xbox_memory_layout.c's layout_section_loaded */
    if (!strcmp(name, ".data") || !strcmp(name, ".bss"))
        s_sink += va + vsize;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    xbe_load_info li;
    uintptr_t guest;
    uint32_t start, init, total, tva, tn, traw;

    if (!s_ram) {
        s_ram = (uint8_t *)calloc(1, (size_t)XBOX_TOTAL_RAM + THUNK_SLOTS * 4u);
        if (!s_ram)
            abort();
    }
    guest = (uintptr_t)s_ram;
    /* The loader takes an XBE read whole into memory; the size is the file's. */
    memset(&li, 0, sizeof li);
    xbe_load_header(data, size, guest, &li);
    xbe_load_sections(data, size, guest, XBOX_TOTAL_RAM, &li, on_section, NULL);
    if (li.title) {
        int i;
        for (i = 0; i < 40; i++)
            s_sink += li.title[i];
    }
    if (xbe_tls_plan(data, size, guest, XBOX_TOTAL_RAM, &start, &init, &total)) {
        /* What xbox_memory_layout.c does with the plan: the block at the
         * toolkit region's TLS slot, 0x10000 bytes below the main stack. */
        uint32_t image_end = (li.image_hi + 0xFFFFu) & ~0xFFFFu;
        uint32_t region = image_end > XBOX_REGION_MIN ? image_end : XBOX_REGION_MIN;
        uint32_t blk = region + XBOX_REGION_TLSBLK_OFF;
        if (total > XBOX_REGION_STACK_OFF - XBOX_REGION_TLSBLK_OFF) {
            fprintf(stderr, "TLS block of %u bytes overruns the main stack\n", total);
            abort();
        }
        if ((uint64_t)blk + total <= XBOX_TOTAL_RAM) {
            memset(s_ram + blk, 0, total);
            if (init)
                memcpy(s_ram + blk, s_ram + start, init);
        }
    }
    if (xbe_kernel_thunks(data, size, guest, XBOX_TOTAL_RAM, THUNK_SLOTS, &tva, &tn, &traw) > 0)
        s_sink += tn;
    return 0;
}

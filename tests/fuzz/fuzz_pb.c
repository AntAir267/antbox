/*
 * fuzz_pb - the pushbuffer walker and the NV2A method executor
 * (nv2a_pb_scan.c, nv2a_pb_exec.c) on any words, with the CPU backend (no
 * GPU): the input is copied into contiguous memory and walked as a kick
 * from its start to its end, as the ack thread does with a title's
 * pushbuffer. The memory layout is the toolkit's own (an empty synthetic
 * XBE), set up once; guest memory keeps what earlier inputs wrote.
 *
 * Input: [u8 flags] then pushbuffer words (up to 64 KB).
 */
#include "fuzz.h"
#include "kernel.h"
#include "nv2a_pb_state.h"
#include "xbox_memory_layout.h"
#include "recomp_env.h"

#include <stdio.h>
#include <stdlib.h>

void nv2a_pb_scan(uint32_t start_va, uint32_t end_va);
extern ptrdiff_t xbox_GetMemoryOffset(void);

/* The kernel library expects these from the title's generated code. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define BASE (XBOX_CONTIG_BASE + (24u << 20))
#define MAXB (64u * 1024u)

static uint8_t *s_mem;

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    static uint8_t xbe[0x1000];
    uint32_t v;
    (void)argc; (void)argv;
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);   /* base address */
    v = (uint32_t)sizeof xbe; memcpy(xbe + 0x108, &v, 4);
    v = 0;           memcpy(xbe + 0x11C, &v, 4);    /* no sections */
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe)) {
        fprintf(stderr, "fuzz_pb: memory layout failed\n");
        abort();
    }
    s_mem = (uint8_t *)xbox_GetMemoryOffset();
    recomp_env_set(RENV_PB_EXEC, "1");
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    size_t n;
    if (!s_mem)
        LLVMFuzzerInitialize(NULL, NULL);
    if (size < 1)
        return 0;
    data++;
    size--;
    n = size & ~(size_t)3;
    if (n > MAXB)
        n = MAXB;
    memcpy(s_mem + BASE, data, n);
    nv2a_pb_scan(BASE, BASE + (uint32_t)n);
    return 0;
}

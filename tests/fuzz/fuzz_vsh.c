/*
 * fuzz_vsh - a title's vertex program microcode (SET_TRANSFORM_PROGRAM, any
 * words) as the Vulkan backend takes it (nv2a_pb_vulkan.c vs_build): parsed
 * from its start slot (d3d8_vsh_parse), turned into GLSL in a 65536-byte
 * buffer under every flag, and run on the CPU interpreter (nv2a_vsh_run,
 * constant writes on and off) with its disassembly.
 *
 * Input: [u8 start][u8 n][u8 flags][u8 const_write] then the 136 slots' words.
 */
#include "fuzz.h"
#include "nv2a_vsh_cpu.h"
#include "d3d8_glsl.h"

#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static uint32_t prog[NV2A_VSH_SLOTS][4];
    static float c[NV2A_VSH_CONSTANTS][4];
    static float v[NV2A_VSH_INPUTS][4];
    static NV2AVshProgram parsed;
    static char glsl[65536];
    fz f = { data, size };
    uint32_t start = fz_u8(&f) % NV2A_VSH_SLOTS;
    int n = fz_u8(&f), i;
    unsigned flags = fz_u8(&f) & 0x3Fu;
    int cw = fz_u8(&f) & 1;
    Nv2aVshOut out;
    char dis[256];

    fz_take(&f, prog, sizeof prog);
    if (n > (int)(NV2A_VSH_SLOTS - start))
        n = (int)(NV2A_VSH_SLOTS - start);
    d3d8_vsh_parse(&prog[start][0], n, &parsed);
    (void)d3d8_vsh_generate_glsl(&parsed, flags, glsl, sizeof glsl);
    for (i = 0; i < NV2A_VSH_CONSTANTS; i++)
        c[i][0] = c[i][1] = c[i][2] = c[i][3] = (float)i * 0.25f - 3.0f;
    for (i = 0; i < NV2A_VSH_INPUTS; i++)
        v[i][0] = v[i][1] = v[i][2] = v[i][3] = (float)i - 2.5f;
    nv2a_vsh_run(prog, start, c, cw, v, &out);
    for (i = 0; i < n && i < 8; i++)
        nv2a_vsh_disasm(prog[start + (uint32_t)i], dis, sizeof dis);
    return 0;
}

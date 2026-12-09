/*
 * xbox_api_d3d.c - XDK D3D8 functions AntBox runs natively (the API fast
 * path, nv2a_pb_api.h; ANTBOX.md "API fast-path pilot (TD2002)").
 *
 * Each handler is called by a hook tools/recomp --api-fast puts at the top
 * of the matched function (xdk/api_fast.toml names the function, the XDK
 * builds and the data it needs). It runs with the guest's registers in
 * g_eax... and its stack at g_esp, as the function would. Handled: it does
 * the function's guest-visible work, pops its frame as its `ret` would and
 * returns 1; the recompiled body is skipped. Not handled (switch off, no
 * room): it changes nothing and returns 0, and the body runs.
 *
 * Every offset is per XDK build and checked against that build's code
 * (cited at each); a handler is listed only for the builds it was checked on.
 */
#include <stdint.h>
#include <string.h>

#include "xbox_memory_layout.h"   /* RECOMP_TLS */
#include "nv2a_pb_api.h"

extern RECOMP_TLS uint32_t g_esp;
extern ptrdiff_t xbox_GetMemoryOffset(void);

static inline uint8_t *gp(uint32_t va)
{
    return (uint8_t *)xbox_GetMemoryOffset() + va;
}
static inline uint32_t rd32(uint32_t va) { uint32_t v; memcpy(&v, gp(va), 4); return v; }
static inline void wr32(uint32_t va, uint32_t v) { memcpy(gp(va), &v, 4); }

/* D3DDevice_SetVertexShaderConstant(INT Register, CONST void *pData,
 * DWORD ConstantCount), XDK 4361, stdcall (ret 12). TDGame 0x000E8A40 and
 * the front end's 0x000AF290 [verified: their recompiled bodies, 2026-12-07]:
 *   dev = *D3D_pDevice; slot = Register + 96; n = ConstantCount * 4 dwords;
 *   unless dev->Flags (+8) has 0x10, the constants are copied into the
 *   device's shadow at dev + 0xB98 + slot * 16;
 *   then n + 0x1A dwords are reserved (XMETAL_StartPushCount: [dev+0] the
 *   push pointer, [dev+4] its threshold) and written: CONSTANT_LOAD (0x1EA4)
 *   = slot, then SET_TRANSFORM_CONSTANT (0x0B80) runs of 32, a header each;
 *   [dev+0] moves past them.
 * Here: the shadow copy, the same; the methods become one record and one
 * marker word, written where they would have started. With the marker not
 * clear of the threshold the body runs instead (it then makes room). */
int xbox_api_SetVertexShaderConstant_4361(uint32_t d3d_pdevice)
{
    uint32_t esp = g_esp;
    uint32_t reg = rd32(esp + 4), data = rd32(esp + 8), count = rd32(esp + 12);
    uint32_t dev, slot, n, push, words;

    if (!(nv2a_api_fast_mask() & NV2A_API_VSCONST))
        return 0;
    dev = rd32(d3d_pdevice);
    slot = reg + 0x60u;
    n = count * 4u;
    push = rd32(dev + 0);
    if (!dev || n > 4u * 192u || push + 4u >= rd32(dev + 4))
        return 0;
    words = 2u + (n + 31u) / 32u + n;        /* the methods it would write */
    if (n == 0)
        words = 3u;                          /* CONSTANT_LOAD and an empty run */
    if (!nv2a_api_queue_vsconst(push, slot, (const uint32_t *)gp(data), n, words - 1u))
        return 0;
    wr32(push, NV2A_API_MARK);
    wr32(dev + 0, push + 4u);
    if (nv2a_api_check())
        return 0;           /* the body writes the methods after the marker */
    if (!(*gp(dev + 8) & 0x10u))
        memmove(gp(dev + 0xB98u + slot * 16u), gp(data), (size_t)n * 4u);
    g_esp = esp + 16u;                       /* ret 12 */
    return 1;
}

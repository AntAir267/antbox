/**
 * GLSL -> SPIR-V for the Vulkan backend, at runtime with glslang's C API
 * (glslang/Include/glslang_c_interface.h), as xemu's Vulkan renderer compiles
 * its generated shaders (hw/xbox/nv2a/pgraph/vk/glsl.c), plus an on-disk
 * cache of the results keyed by the source text, so a warm start runs no
 * glslang at all. The driver's own compile is cached by the backend's
 * VkPipelineCache, saved next to it.
 *
 * Cache directory: render.shader_cache (nv2a_pcache_dir), as the Metal
 * pipeline cache: by default macOS ~/Library/Caches/<executable>, elsewhere
 * $XDG_CACHE_HOME/<executable> or ~/.cache/<executable>.
 */
#ifndef XBOXRECOMP_NV2A_VK_GLSL_H
#define XBOXRECOMP_NV2A_VK_GLSL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum nvk_stage { NVK_STAGE_VERTEX = 0, NVK_STAGE_FRAGMENT = 1, NVK_STAGE_COMPUTE = 2,
                 NVK_STAGE_GEOMETRY = 3 };

/* SPIR-V for `src`: *words and *n point into the cache (valid for the life of
 * the process). Returns 1, or 0 with the compiler's log in err. Compiles
 * only on a cache miss; *compiled says whether it did. Thread-safe. */
int nvk_glsl_spirv(enum nvk_stage stage, const char *src, const uint32_t **words,
                   size_t *n, int *compiled, char *err, size_t errn);

/* Reads the cache file again: what another process (a pre-build) appended
 * since it was loaded. Thread-safe. */
void nvk_glsl_reload(void);

/* The cache directory (created), or 0 when the disk cache is off. */
int nvk_cache_dir(char *out, size_t n);

/* Since startup: SPIR-V served from the disk cache, and compiled. */
void nvk_glsl_stats(uint64_t *hits, uint64_t *compiles);

/* The flags of d3d8_vsh_generate_glsl for the vertex unit's arithmetic
 * (d3d8_glsl.h D3D8_GLSL_DENORM_FTZ, _SZ_INF_NAN, _VSH_EXACT) on this device:
 * the float controls it has, unless RECOMP_DEBUG=vsh_fc=0, and
 * RECOMP_DEBUG=vsh_exact. Both backends draw with these. */
unsigned nvk_vsh_glsl_flags(void);

/* The geometry shader of a W-buffered draw with a polygon offset slope: each
 * triangle's own offset (nv2a_wbuf_slope, the same steps in double) added to
 * the depth its vertices carry, everything else passed on. `clip`: the
 * vertex programs write clip distances (D3D8_GLSL_CLIP_RANGE). Its inputs
 * are nv2a_vp_consts, pp holding the draw's numbers (nv2a_vp_consts_fill).
 * The source is built once and kept; NULL without the device features. */
const char *nvk_wbuf_gs_glsl(int clip);

#ifdef __cplusplus
}
#endif

#endif /* XBOXRECOMP_NV2A_VK_GLSL_H */

/**
 * GLSL -> SPIR-V with glslang, and the SPIR-V disk cache (see nv2a_vk_glsl.h).
 *
 * The glslang call sequence follows xemu's pgraph_vk_compile_glsl_to_spv
 * (hw/xbox/nv2a/pgraph/vk/glsl.c; credited in NOTICE): preprocess, parse, link with
 * SPV and Vulkan rules, generate. Unlike xemu, a failure is returned (and
 * logged by the caller with the source) rather than asserted, and the
 * resource limits are glslang's defaults.
 *
 * Cache file <dir>/vk_spirv.bin in nv2a_pcache's record format (nv2a_pcache.h,
 * the Metal pipeline cache's): version "vk spirv 1; glslang <ver>", records of
 * type 0 holding the 64-bit key (FNV-1a of the stage and the source) and the
 * words, appended as they are compiled.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "nv2a_vk_glsl.h"
#include "nv2a_vk_core.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#if __has_include(<glslang/build_info.h>)
#include <glslang/build_info.h>
#else
#define GLSLANG_VERSION_MAJOR 0   /* glslang before 14 ships no build_info.h */
#define GLSLANG_VERSION_MINOR 0
#define GLSLANG_VERSION_PATCH 0
#endif

#include "recomp_env.h"
#include "d3d8_glsl.h"
#include "nv2a_pcache.h"
#include "nv2a_backend_common.h"
#include "../platform/xr_log.h"   /* the print gate (also force-included) */

#define LOGP "[vulkan] "

typedef struct {
    uint64_t  key;
    uint32_t  n;
    uint32_t *words;
} SpvEntry;

/* The device's demote feature is on (nv2a_vk_core.c), or no device yet. */
static int spv_demote(void)
{
    const struct nvk_core *c = nvk_core_get();
    return !c || c->demote;
}

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static SpvEntry *s_tab;          /* open addressing, s_cap a power of two */
static size_t    s_cap, s_count;
static int       s_loaded, s_glslang_up;
static uint64_t  s_hits, s_compiles;

/* render.shader_cache, as the Metal pipeline cache reads it. */
int nvk_cache_dir(char *out, size_t n)
{
    return nv2a_pcache_dir(nv2a_host_opts()->shader_cache, nv2a_pcache_app(), out, n);
}

static SpvEntry *slot(uint64_t key)
{
    size_t i = (size_t)key & (s_cap - 1);
    while (s_tab[i].words && s_tab[i].key != key)
        i = (i + 1) & (s_cap - 1);
    return &s_tab[i];
}

static int grow(void)
{
    SpvEntry *old = s_tab;
    size_t oc = s_cap, i;
    size_t nc = oc ? oc * 2 : 1024;
    SpvEntry *t = (SpvEntry *)calloc(nc, sizeof *t);
    if (!t)
        return 0;
    s_tab = t;
    s_cap = nc;
    for (i = 0; i < oc; i++)
        if (old[i].words)
            *slot(old[i].key) = old[i];
    free(old);
    return 1;
}

static void insert(uint64_t key, uint32_t *words, uint32_t n)
{
    SpvEntry *e;
    if ((s_count + 1) * 2 > s_cap && !grow()) {
        free(words);
        return;
    }
    e = slot(key);
    if (e->words) {
        free(words);
        return;
    }
    e->key = key;
    e->n = n;
    e->words = words;
    s_count++;
}

/* The SPIR-V records: type 0, payload the 64-bit key then the words. The file
 * is read and appended under s_fmu, not s_lock, so that a reload or a slow
 * disk does not hold up a draw's lookup; s_fmu is taken first of the two. */
static pthread_mutex_t s_fmu = PTHREAD_MUTEX_INITIALIZER;
static nv2a_pcache *s_file;

/* Nothing leaves the file when a shader generator changes (its sources hash
 * to new keys), so past this it is started afresh. The most a title here has
 * is a few MB. */
#ifndef SPV_FILE_MAX
#define SPV_FILE_MAX (128ll << 20)
#endif

/* Opens the file (again: `reload` closes it first, to take in what another
 * process appended) and puts its records in the table; one already there is
 * kept. The first load is under s_lock, where every caller waits for it;
 * a reload under s_fmu, and s_lock for the table only. */
static void load(int reload)
{
    char dir[1024], path[1100], ver[128], msg[256];
    size_t i, n;
    struct { uint64_t key; uint32_t *w, n; } *in;
    struct stat st;

    if (reload) {
        if (!s_file)
            return;
        nv2a_pcache_close(s_file);
        s_file = NULL;
    }
    if (!nvk_cache_dir(dir, sizeof dir)
            || snprintf(path, sizeof path, "%s/vk_spirv.bin", dir) >= (int)sizeof path)
        return;
    if (!reload && stat(path, &st) == 0 && (long long)st.st_size > SPV_FILE_MAX) {
        fprintf(stderr, LOGP "SPIR-V cache %s: %lld MB of old shaders, started afresh\n", path,
                (long long)st.st_size >> 20);
        remove(path);
    }
    snprintf(ver, sizeof ver, "vk spirv %s; glslang %d.%d.%d", spv_demote() ? "1" : "1 (1.5)",
             GLSLANG_VERSION_MAJOR,
             GLSLANG_VERSION_MINOR, GLSLANG_VERSION_PATCH);
    s_file = nv2a_pcache_open(path, ver, msg, sizeof msg);
    if (!s_file)
        return;
    n = nv2a_pcache_count(s_file);
    in = calloc(n ? n : 1, sizeof *in);
    if (!in)
        return;
    for (i = 0; i < n; i++) {
        const void *d;
        uint32_t type, len, *w;
        uint64_t key;
        if (!nv2a_pcache_get(s_file, i, &type, &d, &len) || type != 0 || len < 12 || len % 4)
            continue;
        memcpy(&key, d, 8);
        w = (uint32_t *)malloc(len - 8);
        if (!w)
            break;
        memcpy(w, (const uint8_t *)d + 8, len - 8);
        in[i].key = key;
        in[i].w = w;
        in[i].n = (len - 8) / 4;
    }
    if (reload)
        pthread_mutex_lock(&s_lock);
    for (i = 0; i < n; i++)
        if (in[i].w)
            insert(in[i].key, in[i].w, in[i].n);
    if (reload)
        pthread_mutex_unlock(&s_lock);
    free(in);
    if (!reload)
        fprintf(stderr, LOGP "SPIR-V cache %s: %s\n", path, msg);
}

void nvk_glsl_reload(void)
{
    int up;
    pthread_mutex_lock(&s_lock);
    up = s_loaded;
    pthread_mutex_unlock(&s_lock);
    if (!up)
        return;
    pthread_mutex_lock(&s_fmu);
    load(1);
    pthread_mutex_unlock(&s_fmu);
}

static void store(uint64_t key, const uint32_t *w, uint32_t n)
{
    uint8_t *rec;
    uint32_t len = 8 + n * 4;
    if (len > NV2A_PCACHE_MAX_LEN || !(rec = (uint8_t *)malloc(len)))
        return;
    memcpy(rec, &key, 8);
    memcpy(rec + 8, w, (size_t)n * 4);
    pthread_mutex_lock(&s_fmu);
    if (s_file && nv2a_pcache_put(s_file, 0, rec, len) < 0) {
        XR_ERROR( LOGP "SPIR-V cache: cannot append; off for this run\n");
        nv2a_pcache_close(s_file);
        s_file = NULL;
    }
    pthread_mutex_unlock(&s_fmu);
    free(rec);
}

void nvk_glsl_stats(uint64_t *hits, uint64_t *compiles)
{
    *hits = s_hits;
    *compiles = s_compiles;
}

/* glslang, xemu's sequence. Returns malloc'd words or NULL with err. */
static uint32_t *compile(glslang_stage_t stage, const char *src, uint32_t *nout,
                         char *err, size_t errn)
{
    glslang_input_t in;
    glslang_shader_t *sh;
    glslang_program_t *prog;
    uint32_t *w = NULL;
    size_t n;

    memset(&in, 0, sizeof in);
    in.language = GLSLANG_SOURCE_GLSL;
    in.stage = stage;
    in.client = GLSLANG_CLIENT_VULKAN;
    in.client_version = GLSLANG_TARGET_VULKAN_1_3;
    in.target_language = GLSLANG_TARGET_SPV;
    /* SPIR-V 1.6 where the device has the demote feature on (discard is
     * OpDemoteToHelperInvocation there); 1.5 where it has not (OpKill). */
    in.target_language_version = spv_demote() ? GLSLANG_TARGET_SPV_1_6 : GLSLANG_TARGET_SPV_1_5;
    in.code = src;
    in.default_version = 450;
    in.default_profile = GLSLANG_NO_PROFILE;
    in.force_default_version_and_profile = 0;
    in.forward_compatible = 0;
    in.messages = GLSLANG_MSG_DEFAULT_BIT;
    in.resource = glslang_default_resource();

    sh = glslang_shader_create(&in);
    if (!sh) {
        snprintf(err, errn, "glslang_shader_create failed");
        return NULL;
    }
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        snprintf(err, errn, "%s%s", glslang_shader_get_info_log(sh),
                 glslang_shader_get_info_debug_log(sh));
        glslang_shader_delete(sh);
        return NULL;
    }
    prog = glslang_program_create();
    glslang_program_add_shader(prog, sh);
    if (!glslang_program_link(prog, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
        snprintf(err, errn, "link: %s%s", glslang_program_get_info_log(prog),
                 glslang_program_get_info_debug_log(prog));
        glslang_program_delete(prog);
        glslang_shader_delete(sh);
        return NULL;
    }
    glslang_program_SPIRV_generate(prog, stage);
    n = glslang_program_SPIRV_get_size(prog);
    if (n && (w = (uint32_t *)malloc(n * 4)) != NULL)
        glslang_program_SPIRV_get(prog, w);
    else
        snprintf(err, errn, "no SPIR-V: %s", glslang_program_SPIRV_get_messages(prog)
                 ? glslang_program_SPIRV_get_messages(prog) : "?");
    *nout = (uint32_t)n;
    glslang_program_delete(prog);
    glslang_shader_delete(sh);
    return w;
}

int nvk_glsl_spirv(enum nvk_stage stage, const char *src, const uint32_t **words,
                   size_t *n, int *compiled, char *err, size_t errn)
{
    uint64_t key;
    SpvEntry *e;
    uint32_t *w, nw = 0;
    int fresh;

    key = nv2a_fnv64(&stage, sizeof stage, NV2A_FNV64_INIT);
    key = nv2a_fnv64(src, strlen(src), key);
    if (!key)
        key = 1;
    *compiled = 0;
    pthread_mutex_lock(&s_lock);
    if (!s_loaded) {
        load(0);
        s_loaded = 1;
    }
    if (s_cap && (e = slot(key))->words) {
        *words = e->words;
        *n = e->n;
        s_hits++;
        pthread_mutex_unlock(&s_lock);
        return 1;
    }
    if (!s_glslang_up) {
        glslang_initialize_process();
        s_glslang_up = 1;
    }
    /* Compiled without the lock (glslang's shader and program objects are
     * per call), so one thread's compile does not hold up another's lookup:
     * the ack thread's draw against the pre-warm thread's key list. */
    pthread_mutex_unlock(&s_lock);
    w = compile(stage == NVK_STAGE_VERTEX ? GLSLANG_STAGE_VERTEX
                : stage == NVK_STAGE_COMPUTE ? GLSLANG_STAGE_COMPUTE
                : stage == NVK_STAGE_GEOMETRY ? GLSLANG_STAGE_GEOMETRY : GLSLANG_STAGE_FRAGMENT,
                src, &nw, err, errn);
    if (!w)
        return 0;
    pthread_mutex_lock(&s_lock);
    s_compiles++;
    *compiled = 1;
    fresh = !(s_cap && slot(key)->words);   /* else another thread compiled it meanwhile */
    insert(key, w, nw);                 /* frees w when the key is there */
    if (s_cap && (e = slot(key))->words) {
        *words = e->words;
        *n = e->n;
        pthread_mutex_unlock(&s_lock);
        if (fresh)
            store(key, *words, (uint32_t)*n);   /* a table's words are never freed */
        return 1;
    }
    pthread_mutex_unlock(&s_lock);
    snprintf(err, errn, "SPIR-V cache: out of memory");
    return 0;
}

unsigned nvk_vsh_glsl_flags(void)
{
    static int flags = -1;
    if (flags < 0) {
        const struct nvk_core *c = nvk_core_get();
        const char *fc = recomp_env(RENV_VSH_FC), *ex = recomp_env(RENV_VSH_EXACT);
        const char *tr = recomp_env(RENV_VSH_TRUNC);
        unsigned f = 0;
        if (c && !(fc && fc[0] == '0')) {
            if (c->ftz32)
                f |= D3D8_GLSL_DENORM_FTZ;
            if (c->szinp32)
                f |= D3D8_GLSL_SZ_INF_NAN;
        }
        if (c && c->cull_distance)
            f |= D3D8_GLSL_CULL_RANGE;
        if (ex && ex[0] != '0')
            f |= D3D8_GLSL_VSH_EXACT;
        if (tr && tr[0] != '0')
            f |= D3D8_GLSL_VSH_RZ;
        if (!c)
            return f;           /* no device yet: the device's part later */
        flags = (int)f;
    }
    return (unsigned)flags;
}

#define GS_VARS(X) \
    X(0, "", "vec4", "d0") X(1, "", "vec4", "d1") X(2, "", "vec4", "t0") \
    X(3, "", "vec4", "t1") X(4, "", "vec4", "t2") X(5, "", "vec4", "t3") \
    X(6, "", "float", "fog") X(7, "", "float", "wz") X(8, "", "vec4", "b0") \
    X(9, "", "vec4", "b1") X(10, "flat ", "vec4", "pc")
#define GS_DECL(l, q, t, n) \
    "layout(location = " #l ") in " t " i_" n "[];\n" \
    "layout(location = " #l ") " q "out " t " o_" n ";\n"
#define GS_COPY(l, q, t, n) "        o_" n " = i_" n "[i];\n"

static const char s_wbuf_gs_main[] =
    D3D8_GLSL_VPCONSTS
    GS_VARS(GS_DECL)
    /* nv2a_wbuf_slope (nv2a_backend_common.c), step for step: what each
     * part is for is said there. */
    "int bx, by, top, left;\n"
    "bool right_half, first;\n"
    "void cover_none() { bx = by = left = 0; top = -1; right_half = false; first = true; }\n"
    /* row's covered pixels, f to l - 1 */
    "void cover(int row, int f, int l) {\n"
    "    if (f >= l) return;\n"
    "    if (top < 0) { top = row; by = row & ~3; }\n"
    "    if (first || f < left) {\n"
    "        if (first || (f & ~3) < bx) right_half = row < by + 2 && (f & 3) >= 2;\n"
    "        else if ((f & 3) < 2 && row < by + 2) right_half = false;\n"
    "        left = f; bx = f & ~3; first = false;\n"
    "    }\n"
    "}\n"
    /* The usual triangle, without doubles (they cost the Steam Deck 0.5 ms
     * of GPU time a mission frame): in front of the eye, its corners whole
     * sixteenths of a pixel within 1024 of the origin, so that the area and
     * the covered pixels are exact in 32-bit integers, and with no sum
     * that cancels more than 8 of a float's 24 bits (ga, qa: the sums of
     * the terms' sizes), so the slope holds to about 1 in 10000. False: any
     * other, for slope() below. */
    "bool slope_fast(vec2 px[3], float w[3], ivec4 clip, out float res) {\n"
    "    ivec2 p[3];\n"
    "    res = 0.0;\n"
    "    cover_none();\n"
    "    for (int i = 0; i < 3; i++) {\n"
    "        vec2 u = px[i] * 16.0;\n"
    "        if (!(w[i] >= 1.0e-4 && w[i] < 1.0e15) || !all(lessThan(abs(u), vec2(16384.0)))\n"
    "                || any(notEqual(u, floor(u)))) return false;\n"
    "        p[i] = ivec2(u);\n"
    "    }\n"
    "    ivec2 lo = min(p[0], min(p[1], p[2])), hi = max(p[0], max(p[1], p[2]));\n"
    "    if (lo.x >= clip.z * 16 || hi.x <= clip.x * 16) return true;\n"
    "    ivec2 e1 = p[1] - p[0], e2 = p[2] - p[0];\n"
    "    int area = e1.x * e2.y - e1.y * e2.x;\n"
    "    if (area == 0) return true;\n"
    "    vec2 f1 = vec2(e1), f2 = vec2(e2);\n"
    "    int y0 = clamp(lo.y >> 4, clip.y, clip.w), y1 = clamp((hi.y + 15) >> 4, clip.y, clip.w);\n"
    "    for (int row = y0; row < y1; row++) {\n"
    "        int yc = row * 16 + 8, f = clip.z, l = clip.x;\n"
    "        if (top >= 0 && row >= by + 4) break;\n"
    "        for (int i = 0; i < 3; i++) {\n"
    "            ivec2 a = p[i], b = p[i == 2 ? 0 : i + 1];\n"
    "            if ((a.y <= yc) != (b.y <= yc)) {\n"
    "                if (a.y > b.y) { ivec2 t = a; a = b; b = t; }\n"
    /* ceil(x - 1/2) of the edge's x on the row's centre line */
    "                int m = (yc - a.y) * (b.x - a.x) + (a.x - 8) * (b.y - a.y);\n"
    "                int d = 16 * (b.y - a.y), k = m / d;\n"
    "                if (k * d < m) k++;\n"
    "                f = min(f, k); l = max(l, k);\n"
    "            }\n"
    "        }\n"
    "        cover(row, max(f, clip.x), min(l, clip.z));\n"
    "    }\n"
    "    if (first) return true;\n"
    "    float d1 = (w[0] - w[1]) / (w[0] * w[1]), d2 = (w[0] - w[2]) / (w[0] * w[2]);\n"
    "    vec2 g = vec2(d1 * f2.y - d2 * f1.y, d2 * f1.x - d1 * f2.x) * (16.0 / float(area));\n"
    "    vec2 ga = (abs(d1) * abs(f2.yx) + abs(d2) * abs(f1.yx)) * (16.0 / abs(float(area)));\n"
    "    vec2 t = vec2(float(bx) + 3.0, float(by) + (right_half ? 1.0 : 3.0)) - px[0];\n"
    "    float q = 1.0 / w[0] + dot(g, t), qa = 1.0 / w[0] + dot(ga, abs(t));\n"
    "    q = max(q, 0.5 / max(w[0], max(w[1], w[2])));\n"
    "    if (q * 256.0 < qa || max(abs(g.x), abs(g.y)) * 256.0 < max(ga.x, ga.y)) return false;\n"
    "    q = max(abs(g.x), abs(g.y)) / q / q;\n"
    "    if (!(q < 1.0e29)) return false;\n"
    "    res = q;\n"
    "    return true;\n"
    "}\n"
    "double slope(dvec3 h[3], ivec4 clip) {\n"
    "    cover_none();\n"
    "    double det = dot(h[0], cross(h[1], h[2]));\n"
    "    if (!(abs(det) > 0.0lf) || isinf(det) || isnan(det)) return 0.0lf;\n"
    "    dvec3 pl = (cross(h[1], h[2]) + cross(h[2], h[0]) + cross(h[0], h[1])) / det;\n"
    "    dvec2 p[4];\n"
    "    int n = 0;\n"
    "    const double eps = 1.0e-4lf;\n"
    "    for (int i = 0; i < 3; i++) {\n"
    "        dvec3 u = h[i], v = h[(i + 1) % 3];\n"
    "        if (u.z >= eps) p[n++] = u.xy / u.z;\n"
    "        if ((u.z >= eps) != (v.z >= eps))\n"
    "            p[n++] = (u.xy + (eps - u.z) / (v.z - u.z) * (v.xy - u.xy)) / eps;\n"
    "    }\n"
    "    if (n < 3) return 0.0lf;\n"
    "    dvec2 lo = p[0], hi = p[0];\n"
    "    for (int i = 1; i < n; i++) { lo = min(lo, p[i]); hi = max(hi, p[i]); }\n"
    "    if (!(lo.x < double(clip.z)) || !(hi.x > double(clip.x))) return 0.0lf;\n"
    "    int y0 = int(clamp(floor(lo.y), double(clip.y), double(clip.w)));\n"
    "    int y1 = int(clamp(ceil(hi.y), double(clip.y), double(clip.w)));\n"
    "    for (int row = y0; row < y1; row++) {\n"
    "        double yc = double(row) + 0.5lf, xl = 1.0e30lf, xr = -1.0e30lf;\n"
    "        if (top >= 0 && row >= by + 4) break;\n"
    "        for (int i = 0; i < n; i++) {\n"
    "            dvec2 a = p[i], b = p[(i + 1) % n];\n"
    "            if ((a.y <= yc) != (b.y <= yc)) {\n"
    "                double xc = a.x + (yc - a.y) * (b.x - a.x) / (b.y - a.y);\n"
    "                xl = min(xl, xc); xr = max(xr, xc);\n"
    "            }\n"
    "        }\n"
    "        if (!(xl < xr) || xr <= double(clip.x) || xl >= double(clip.z)) continue;\n"
    "        int f = int(clamp(ceil(xl - 0.5lf), double(clip.x), double(clip.z)));\n"
    "        int l = int(clamp(ceil(xr - 0.5lf), double(clip.x), double(clip.z)));\n"
    "        cover(row, f, l);\n"
    "    }\n"
    "    if (first) return 0.0lf;\n"
    "    double q = dot(pl, dvec3(double(bx) + 3.0lf, double(by) + (right_half ? 1.0lf : 3.0lf), 1.0lf));\n"
    "    double qmin = 0.0lf;\n"
    "    for (int i = 0; i < n; i++) {\n"
    "        double qi = 0.5lf * dot(pl, dvec3(p[i], 1.0lf));\n"
    "        if (i == 0 || qi < qmin) qmin = qi;\n"
    "    }\n"
    "    q = max(q, qmin);\n"
    "    if (!(abs(q) > 0.0lf)) return 0.0lf;\n"
    "    q = max(abs(pl.x), abs(pl.y)) / (q * q);\n"
    "    return q < 1.0e30lf ? q : 0.0lf;\n"
    "}\n"
    "void main() {\n"
    "    vec2 px[3];\n"
    "    float w[3], s;\n"
    "    for (int i = 0; i < 3; i++) {\n"
    "        vec4 g = gl_in[i].gl_Position;\n"
    /* the console's pixels, as the vertex shader snapped them (i_pc,
     * D3D8_GLSL_POINT_VS); a w of infinity, which it made 1.84467e19, is 1,
     * as the executor's */
    "        w[i] = g.w == 1.84467e+19 ? 1.0 : g.w;\n"
    "        px[i] = i_pc[i].xy * vp.pp1.yz;\n"
    "    }\n"
    "    if (WBUF_DOUBLE || !slope_fast(px, w, ivec4(vp.pp0), s)) {\n"
    "        dvec3 h[3];\n"
    "        for (int i = 0; i < 3; i++) h[i] = dvec3(dvec2(i_pc[i].xy) * dvec2(vp.pp1.yz) * double(w[i]), double(w[i]));\n"
    "        s = float(slope(h, ivec4(vp.pp0)));\n"
    "    }\n"
    "    float add = vp.pp1.x * s * vp.fog_param.w;\n"
    "    for (int i = 0; i < 3; i++) {\n"
    GS_VARS(GS_COPY)
    "        o_wz = i_wz[i] + add;\n"
    "        vec4 g = gl_in[i].gl_Position;\n"
    /* the corners' depth, for a fragment shader that writes none; as the
     * vertex shader's end (d3d8_vsh_glsl.c) */
    "        if (vp.spec_ctl.w == 2u)\n"
    "            g.z = o_wz > 0.0 ? 0.0009765625 * vp.fog_param.w * (1.0 / o_wz - 1.0) * g.w : g.w;\n"
    "        else\n"
    "            g.z += add * g.w;\n"
    "        if (g.z > g.w && g.z <= g.w * 1.000001) g.z = g.w;\n"
    "        gl_Position = g;\n";

const char *nvk_wbuf_gs_glsl(int clip)
{
    static char src[2][16384];
    const char *e = recomp_env(RENV_PB_GPU_REWRITE);   /* "double": the fast way off, for A/B */
    const struct nvk_core *c = nvk_core_get();
    const int cull = clip && (nvk_vsh_glsl_flags() & D3D8_GLSL_CULL_RANGE);
    const char *dist = !clip ? "" : cull ? " float gl_ClipDistance[2]; float gl_CullDistance[2];"
                                         : " float gl_ClipDistance[2];";
    char *s = src[clip != 0];
    int n;

    if (!c || !c->geom_f64)
        return NULL;
    n = snprintf(s, sizeof src[0],
                 "#version 450\n"
                 "#define WBUF_DOUBLE %s\n"
                 "layout(triangles) in;\n"
                 "layout(triangle_strip, max_vertices = 3) out;\n"
                 /* gl_PointSize unread: the block is the vertex shader's */
                 "in gl_PerVertex { vec4 gl_Position; float gl_PointSize;%s } gl_in[];\n"
                 "out gl_PerVertex { vec4 gl_Position;%s };\n"
                 "%s%s%s"
                 "        EmitVertex();\n"
                 "    }\n"
                 "    EndPrimitive();\n"
                 "}\n", e && e[0] == 'd' ? "true" : "false", dist, dist, s_wbuf_gs_main,
                 clip ? "        gl_ClipDistance[0] = gl_in[i].gl_ClipDistance[0];\n"
                        "        gl_ClipDistance[1] = gl_in[i].gl_ClipDistance[1];\n" : "",
                 cull ? "        gl_CullDistance[0] = gl_in[i].gl_CullDistance[0];\n"
                        "        gl_CullDistance[1] = gl_in[i].gl_CullDistance[1];\n" : "");
    return n > 0 && (size_t)n < sizeof src[0] ? s : NULL;
}

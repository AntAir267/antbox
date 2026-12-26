/**
 * vk_prewarm_vk tables|quit|slow <scratch dir>: nv2a_pb_vulkan.c compiled in
 * with room for 32 vertex programs and 8 combiner shaders.
 *
 *   tables  a start with an empty cache; 20 new vertex programs, which must
 *           not have the key list or the SPIR-V cache read again; more
 *           programs and combiner states than the tables hold, which must not
 *           be built again at every draw. Leaves its key list.
 *   quit    a start with that list and a slow compiler: the window's quit
 *           hooks end the pre-warm before the device's end.
 *   slow    a compile longer than the way out waits: it goes on without it.
 */
#define VS_MAX 32
#define FS_MAX 8
#define nvk_glsl_reload test_glsl_reload
#define nv2a_pcache_open test_pcache_open
#define nvk_glsl_spirv test_glsl_spirv
#include "../../src/d3d/nv2a_pb_vulkan.c"
#include "xbox_memory_layout.h"
#undef nvk_glsl_reload
#undef nv2a_pcache_open
#undef nvk_glsl_spirv

/* The kernel's hooks into generated code, which a test has none of. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

void nvk_glsl_reload(void);
nv2a_pcache *nv2a_pcache_open(const char *path, const char *version, char *msg, size_t msg_len);
int nvk_glsl_spirv(enum nvk_stage stage, const char *src, const uint32_t **words, size_t *n,
                   int *compiled, char *err, size_t errn);

static int s_reloads, s_opens, s_shaders, s_slow_ms, s_bad;

void test_glsl_reload(void)
{
    __atomic_fetch_add(&s_reloads, 1, __ATOMIC_SEQ_CST);
    nvk_glsl_reload();
}
nv2a_pcache *test_pcache_open(const char *path, const char *version, char *msg, size_t msg_len)
{
    __atomic_fetch_add(&s_opens, 1, __ATOMIC_SEQ_CST);
    return nv2a_pcache_open(path, version, msg, msg_len);
}
int test_glsl_spirv(enum nvk_stage stage, const char *src, const uint32_t **words, size_t *n,
                    int *compiled, char *err, size_t errn)
{
    __atomic_fetch_add(&s_shaders, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_pc_warming, __ATOMIC_ACQUIRE)) {
        usleep((unsigned)s_slow_ms * 1000u);
        /* Past the main thread's end: a validation layer is gone by atexit. */
        if (s_slow_ms > 1000 && __atomic_load_n(&s_pc_stop, __ATOMIC_ACQUIRE)) {
            snprintf(err, errn, "the process is ending");
            return 0;
        }
    }
    return nvk_glsl_spirv(stage, src, words, n, compiled, err, errn);
}

static void check(int ok, const char *what)
{
    s_bad += !ok;
    fprintf(stderr, "[vk-prewarm] %-64s %s\n", what, ok ? "PASS" : "FAIL");
}

static void settle(void)
{
    int i;
    for (i = 0; i < 2000 && __atomic_load_n(&s_pc_warming, __ATOMIC_ACQUIRE); i++)
        usleep(5000);
}

/* A program of the title's, `i` apart from the others: mov oPos, v0;
 * mov oD0, v3.<swizzle i>. */
static VsEntry *program(uint32_t i)
{
    struct nv2a_pb_vsh *v = (struct nv2a_pb_vsh *)(uintptr_t)nv2a_pb_vsh_state();
    uint32_t k;
    memset(v->prog, 0, 2 * sizeof v->prog[0]);
    for (k = 0; k < 2; k++) {
        uint32_t o = k ? 3u : 0u;
        v->prog[k][1] = (1u << 21) | (o << 9) | (k ? i & 0xFFu : 0x1Bu);
        v->prog[k][2] = 2u << 26;
        v->prog[k][3] = (0xFu << 12) | (1u << 11) | (o << 3) | k;
    }
    v->prog_dwords += 8;
    v->start = 0;
    return vs_cache();
}

/* A draw's combiners, `i` apart from the others: one stage, r0 = v0 * v0
 * through different input mappings. */
static VkShaderModule combiner(uint32_t i)
{
    struct nv2a_pb_vsh v = *nv2a_pb_vsh_state();
    v.rc_set = 1;
    v.rc_ctl = 1;
    v.rc_cicw[0] = ((i & 7u) << 5 | 4u) << 24 | ((i >> 3 & 7u) << 5 | 4u) << 16;
    v.rc_cocw[0] = 0xC00u;
    v.rc_fcw0 = 0xCu;
    v.rc_fcw1 = 0x1C80u;
    return fs_select(&v);
}

static int tables(void)
{
    int opens, i, k, n, same = 1, plain = 1;
    VkShaderModule m[FS_MAX];

    settle();
    opens = s_opens;
    s_reloads = 0;
    for (i = 0; i < 20; i++)
        same = same && program((uint32_t)i) != NULL;
    settle();
    check(same, "20 new vertex programs are built");
    check(s_opens == opens && !s_reloads, "without the caches read again");
    pc_warm_start();                    /* a pre-build in another process */
    settle();
    check(s_opens == opens + 1 && s_reloads == 1, "a pre-build's keys are read");

    for (i = 0; i < FS_MAX; i++)
        m[i] = combiner((uint32_t)i);
    n = s_shaders;
    for (k = 0; k < 50; k++) {
        for (i = 0; i < FS_MAX; i++)
            same = same && m[i] != s_fs_basic && combiner((uint32_t)i) == m[i];
        for (i = FS_MAX; i < FS_MAX + 5; i++)
            plain = plain && combiner((uint32_t)i) == s_fs_basic;
    }
    check(same && plain, "past the table a combiner state draws plain");
    check(s_shaders == n, "and is not built at every draw");

    for (i = 20; i < VS_MAX; i++)
        same = same && program((uint32_t)i) != NULL;
    settle();
    n = s_shaders;
    for (k = 0; k < 20; k++)
        for (i = VS_MAX; i < VS_MAX + 3; i++)
            plain = plain && !program((uint32_t)i);
    check(same && plain, "past the table a vertex program draws nothing");
    check(s_shaders == n, "nor is it built at every draw");
    return s_bad;
}

static int quit(int stuck)
{
    uint64_t t0;
    double ms;
    int n;

    usleep(50000);
    check(__atomic_load_n(&s_pc_warming, __ATOMIC_ACQUIRE), "the pre-warm runs");
    t0 = now_ns();
    recomp_quit_hook_run(RECOMP_QUIT_SETTLE);
    recomp_quit_hook_run(RECOMP_QUIT_HOLD);
    recomp_quit_hook_run(RECOMP_QUIT_HELPERS);
    ms = (double)(now_ns() - t0) / 1e6;
    n = s_shaders;
    fprintf(stderr, "[vk-prewarm] the way out took %.0f ms\n", ms);
    if (stuck) {
        check(ms > 1000.0 && ms < 4000.0, "a stuck compile is not waited for to its end");
        return s_bad;
    }
    check(!__atomic_load_n(&s_pc_warming, __ATOMIC_ACQUIRE), "the quit hooks end it");
    check(ms < 1000.0, "at its next shader");
    pc_warm_begin(0, PCW_ROUND);
    usleep(100000);
    check(!__atomic_load_n(&s_pc_warming, __ATOMIC_ACQUIRE) && s_shaders == n,
          "and none starts after");
    check(nvk_backend_quiesce(0) == 1, "the teardown's own call finds it quiet");
    return s_bad;
}

int main(int argc, char **argv)
{
    static uint8_t xbe[0x1000];
    struct nv2a_host_opts o;
    uint32_t v;
    char p[1100];
    int tab = argc > 2 && !strcmp(argv[1], "tables"), slow = argc > 2 && !strcmp(argv[1], "slow");

    setvbuf(stderr, NULL, _IONBF, 0);
    if (argc < 3)
        return 2;
    memset(&o, 0, sizeof o);
    o.shader_cache = argv[2];
    nv2a_host_opts_set(&o);
    if (tab) {
        static const char *const f[] = { "vk_pipelines.bin", "vk_spirv.bin" };
        for (v = 0; v < 2; v++) {
            snprintf(p, sizeof p, "%s/%s", argv[2], f[v]);
            remove(p);
        }
    }
    recomp_env_set(RENV_PCACHE_THREADS, "1");
    s_slow_ms = tab ? 0 : slow ? 4000 : 50;
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);
    v = sizeof xbe;  memcpy(xbe + 0x108, &v, 4);
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe))
        return 1;
    if (!init()) {
        fprintf(stderr, "[vk-prewarm] no Vulkan device: skipped\n");
        return 77;
    }
    if (tab)
        tables();
    else
        quit(slow);
    fprintf(stderr, "[vk-prewarm] %s: %s\n", argv[1], s_bad ? "FAIL" : "PASS");
    return s_bad ? 1 : 0;
}

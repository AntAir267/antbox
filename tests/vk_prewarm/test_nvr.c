/**
 * vk_prewarm_nvr <scratch dir>: the native renderer's pipeline cache file and
 * the way out of its pre-warm (nvr_backend.c, compiled in).
 */
#include "../../src/nvr/nvr_backend.c"
#include "xbox_memory_layout.h"

#include <sys/stat.h>
#include <unistd.h>

/* The kernel's hooks into generated code, which a test has none of. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

static int s_bad;

static void check(int ok, const char *what)
{
    s_bad += !ok;
    fprintf(stderr, "[nvr-prewarm] %-62s %s\n", what, ok ? "PASS" : "FAIL");
}

static long size_of(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? (long)st.st_size : -1;
}

/* A pre-warm in one long compile. */
static void *stuck_main(void *arg)
{
    usleep(400000);
    __atomic_store_n(&s_warm_finished, 1, __ATOMIC_RELEASE);
    return arg;
}

int main(int argc, char **argv)
{
    static uint8_t xbe[0x1000];
    struct nv2a_host_opts o;
    uint32_t v;
    uint64_t t0;
    char tmp[1110];
    FILE *f;
    int r;

    setvbuf(stderr, NULL, _IONBF, 0);
    if (argc < 2)
        return 2;
    memset(&o, 0, sizeof o);
    o.shader_cache = argv[1];
    nv2a_host_opts_set(&o);
    memcpy(xbe, "XBEH", 4);
    v = 0x00010000u; memcpy(xbe + 0x104, &v, 4);
    v = sizeof xbe;  memcpy(xbe + 0x108, &v, 4);
    v = 0x00010200u; memcpy(xbe + 0x120, &v, 4);
    v = 0x00010800u ^ 0x5B6D40B6u; memcpy(xbe + 0x158, &v, 4);
    if (!xbox_MemoryLayoutInit(xbe, sizeof xbe))
        return 1;
    if (!init()) {
        fprintf(stderr, "[nvr-prewarm] no Vulkan device: skipped\n");
        return 77;
    }

    /* The save: over the last one, and one that cannot be written. */
    remove(s_blob_path);
    s_pso_new = 1;
    blob_save(1);
    check(!s_pso_new && size_of(s_blob_path) > 0, "the cache is saved");
    snprintf(tmp, sizeof tmp, "%s.tmp", s_blob_path);
    mkdir(tmp, 0755);
    s_pso_new = 3;
    blob_save(1);
    check(s_pso_new == 3, "a save that fails is still to be done");
    rmdir(tmp);
    blob_save(1);
    check(!s_pso_new && size_of(s_blob_path) > 0 && size_of(tmp) < 0, "and is, over the last one");
    s_pso_new = 2;
    s_blob_saving = 1;
    blob_save(1);
    s_blob_saving = 0;
    check(s_pso_new == 2, "one asked for while another runs is not forgotten");
    s_pso_new = 0;
    f = fopen(s_blob_path, "wb");
    fputs("not a pipeline cache", f);
    fclose(f);
    blob_load();
    check(size_of(s_blob_path) < 0 && s_pcache, "a damaged file is removed");

    /* The way out. */
    s_warm_finished = 0;
    s_warm_running = pthread_create(&s_warm_th, NULL, stuck_main, NULL) == 0;
    s_pso_new = 1;
    t0 = mono_ns();
    r = nvk_backend_quiesce(50);
    check(r == 0 && mono_ns() - t0 < 300000000ull, "a stuck pre-warm is not waited for");
    recomp_quit_hook_run(RECOMP_QUIT_SETTLE);
    recomp_quit_hook_run(RECOMP_QUIT_HELPERS);
    check(!s_warm_running && !s_pso_new && size_of(s_blob_path) > 0,
          "the quit hooks end the pre-warm and save the cache");
    check(nvk_backend_quiesce(0) == 1, "and again is nothing");

    fprintf(stderr, "[nvr-prewarm] %s\n", s_bad ? "FAIL" : "PASS");
    return s_bad ? 1 : 0;
}

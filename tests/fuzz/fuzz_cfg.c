/*
 * fuzz_cfg - the toolkit's config reader (src/enhance/recomp_cfg.c), which
 * reads the player's and the port's .toml-like files: any text, then every
 * key it kept read back through each typed getter and each array element.
 */
#include "fuzz.h"
#include "recomp_cfg.h"

#include <stdlib.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static const char *const choices[] = { "off", "on", "auto", NULL };
    char err[256], *text;
    recomp_cfg *cfg;
    size_t i, n;

    if (size > 1 << 20)
        return 0;
    text = (char *)malloc(size + 1);
    if (!text)
        return 0;
    memcpy(text, data, size);
    text[size] = 0;
    cfg = recomp_cfg_load_string(text, "fuzz.toml", err, sizeof err);
    free(text);
    if (!cfg)
        return 0;
    n = recomp_cfg_count(cfg);
    for (i = 0; i < n && i < 4096; i++) {
        const char *key = recomp_cfg_key_at(cfg, i);
        size_t a, al;
        if (!key)
            continue;
        (void)recomp_cfg_type_of(cfg, key);
        (void)recomp_cfg_string(cfg, key, "");
        (void)recomp_cfg_int(cfg, key, 0);
        (void)recomp_cfg_float(cfg, key, 0.0);
        (void)recomp_cfg_bool(cfg, key, 0);
        (void)recomp_cfg_choice(cfg, key, choices, -1);
        (void)recomp_cfg_find(cfg, key);
        (void)recomp_cfg_line(cfg, key);
        al = recomp_cfg_array_len(cfg, key);
        for (a = 0; a < al && a < 256; a++) {
            (void)recomp_cfg_array_type(cfg, key, a);
            (void)recomp_cfg_array_string(cfg, key, a, "");
            (void)recomp_cfg_array_int(cfg, key, a, 0);
            (void)recomp_cfg_array_float(cfg, key, a, 0.0);
            (void)recomp_cfg_array_bool(cfg, key, a, 0);
        }
    }
    (void)recomp_cfg_name(cfg);
    recomp_cfg_free(cfg);
    return 0;
}

/* recomp_fixes.c - per-game fixes (recomp_fixes.h). */
#include "recomp_fixes.h"
#include "recomp_env.h"

#include <stdio.h>
#include <string.h>

unsigned char recomp_fix_on_[RFIX_COUNT + 1];
volatile int recomp_fixes_ready_;

typedef struct {
    const char *name;
    int kind;
    const char *games, *symptom, *cause, *evidence, *source;
} fix_row;

static const fix_row s_rows[RFIX_COUNT + 1] = {
#define RFIX_ROW_(id, name, kind, games, symptom, cause, evidence, source) \
    { name, kind, games, symptom, cause, evidence, source },
    RECOMP_FIXES(RFIX_ROW_)
#undef RFIX_ROW_
    { NULL, 0, NULL, NULL, NULL, NULL, NULL }
};

static int s_logged;

int recomp_fix_find(const char *name)
{
    for (int i = 0; i < RFIX_COUNT; i++)
        if (strcmp(s_rows[i].name, name) == 0) return i;
    return -1;
}

const char *recomp_fix_name(recomp_fix_id id)
{
    return (unsigned)id < RFIX_COUNT ? s_rows[id].name : "?";
}

/* Apply one comma list; `from` names it in messages. With `dry`, only count
 * and report the names it does not know. */
static int apply_(const char *list, const char *from, int dry)
{
    int unknown = 0;
    const char *p = list;
    while (p && *p) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char name[64];
        while (n && (*p == ' ' || *p == '\t')) { p++; n--; }
        while (n && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
        if (n && n < sizeof name) {
            memcpy(name, p, n);
            name[n] = 0;
            int off = name[0] == '-';
            const char *nm = name + off;
            int i = recomp_fix_find(nm);
            if (strcmp(nm, "none") == 0) {
                if (!dry) memset(recomp_fix_on_, 0, sizeof recomp_fix_on_);
            } else if (strcmp(nm, "help") == 0) {
                if (!dry) recomp_fixes_print(stderr);
            } else if (i < 0) {
                if (from)
                    fprintf(stderr, "  fixes: %s names an unknown fix \"%s\" (RECOMP_FIX=help lists them)\n",
                            from, nm);
                unknown++;
            } else if (!dry) {
                recomp_fix_on_[i] = (unsigned char)!off;
            }
        } else if (n) {
            if (from) fprintf(stderr, "  fixes: %s has a name too long to be a fix\n", from);
            unknown++;
        }
        p = e ? e + 1 : NULL;
    }
    return unknown;
}

static int apply(const char *list, const char *from) { return apply_(list, from, 0); }

static void log_once(void)
{
    if (s_logged) return;
    s_logged = 1;
    char buf[512];
    size_t len = 0;
    buf[0] = 0;
    for (int i = 0; i < RFIX_COUNT; i++) {
        if (!recomp_fix_on_[i]) continue;
        int w = snprintf(buf + len, sizeof buf - len, "%s%s", len ? ", " : "", s_rows[i].name);
        if (w < 0 || (size_t)w >= sizeof buf - len) break;
        len += (size_t)w;
    }
    fprintf(stderr, "  fixes: %s\n", len ? buf : "none");
}

static const char *s_game_list;

void recomp_fixes_init(void)
{
    if (recomp_fixes_ready_) return;
    memset(recomp_fix_on_, 0, sizeof recomp_fix_on_);
    if (s_game_list) apply_(s_game_list, NULL, 0);   /* reported when it was set */
    const char *env = recomp_env(RENV_FIX);
    if (env) apply(env, "RECOMP_FIX");
#if defined(_MSC_VER)
    recomp_fixes_ready_ = 1;
#else
    __atomic_store_n(&recomp_fixes_ready_, 1, __ATOMIC_RELEASE);
#endif
    log_once();
}

int recomp_fixes_set(const char *list)
{
    int unknown = 0;
    if (recomp_fixes_ready_) {
        /* Late: the game's choice still applies, RECOMP_FIX again on top. */
        unknown = apply(list, "the game");
        const char *env = recomp_env(RENV_FIX);
        if (env) apply(env, "RECOMP_FIX");
        s_logged = 0;
        log_once();
        return unknown;
    }
    s_game_list = list;
    unknown = apply_(list, "the game", 1);
    recomp_fixes_init();
    return unknown;
}

void recomp_fixes_print(void *file)
{
    FILE *f = (FILE *)file;
    fprintf(f, "per-game fixes (turn on from the game's main with recomp_fixes_set, or RECOMP_FIX=name,-name):\n");
    for (int i = 0; i < RFIX_COUNT; i++) {
        const fix_row *r = &s_rows[i];
        fprintf(f, "  %s%s [%s]\n    games: %s\n    symptom: %s\n    cause: %s\n",
                r->name, recomp_fix_on_[i] ? " (on)" : "",
                r->kind == RFIX_WORKAROUND ? "workaround" : "measured", r->games, r->symptom, r->cause);
    }
}

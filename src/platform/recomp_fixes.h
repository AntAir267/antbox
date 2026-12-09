/*
 * recomp_fixes.h - per-game fixes: built into AntBox, off unless a game turns
 * them on, each one catalogued once so the next game can look it up.
 *
 * A fix lands in one of three places (ANTBOX.md "Per-game fixes"):
 *   core       matches a reference (hardware tests, xemu, ...) and every
 *              game passes with it: always on, no switch, not listed here.
 *   per-game   here: helps the games named, unproven or wrong for others.
 *   game-only  a hook into one game's own code: in that game's repo.
 * A per-game fix that is shown hardware-correct and passes every game moves
 * to core and its row goes. One with no known cause is a WORKAROUND, to be
 * replaced by the real fix.
 *
 * A game turns fixes on from its main, before the guest runs:
 *     recomp_fixes_set("xapi_port_order");
 * RECOMP_FIX (a comma list: name, -name, or "none") is applied after that, for
 * A/B runs. RECOMP_FIX=help prints the catalogue. The fixes in effect are
 * logged once at start.
 *
 * Code asks with recomp_fix_on(RFIX_XAPI_PORT_ORDER): an array load.
 *
 * docs/FIXES-CATALOGUE.md is generated from the rows below
 * (python3 tools/fixes/catalogue.py; --check fails when it is stale).
 *
 * Row: F(ID, "name", kind, "games verified on", "symptom", "cause",
 *        "evidence", "source")
 * kind: RFIX_MEASURED   the cause is known and measured on the games named
 *       RFIX_WORKAROUND the symptom goes, the cause is not known
 */
#ifndef RECOMP_FIXES_H
#define RECOMP_FIXES_H

#ifdef __cplusplus
extern "C" {
#endif

#define RECOMP_FIXES(F) \
    F(XAPI_PORT_ORDER, "xapi_port_order", RFIX_MEASURED, \
      "Test Drive 2002 (XDK 4361)", \
      "the scripted or first pad is player 3; a title that reads player 1 only ignores it", \
      "XAPI numbers a pad's slot from the root-hub port as the console wires it: front ports 1-4 " \
      "are root ports 3, 4, 1, 2. With two root ports and the pad on the first, the pad is slot 2", \
      "measured on TD2002 by which port block the title's Start store wrote: root 1 -> slot 2, " \
      "2 -> 3, 3 -> 0, 4 -> 1; HC1 never driven (td2002-native DESIGN.md \"Pad input\")", \
      "Test Drive 2002 native port, 2026-11-30") \
    /* end */

typedef enum {
#define RFIX_ENUM_(id, name, kind, games, symptom, cause, evidence, source) RFIX_##id,
    RECOMP_FIXES(RFIX_ENUM_)
#undef RFIX_ENUM_
    RFIX_COUNT
} recomp_fix_id;

enum { RFIX_MEASURED, RFIX_WORKAROUND };

extern unsigned char recomp_fix_on_[RFIX_COUNT + 1];
extern volatile int recomp_fixes_ready_;
void recomp_fixes_init(void);

/* The fix is in effect. */
static inline int recomp_fix_on(recomp_fix_id id)
{
#if defined(_MSC_VER)
    if (!recomp_fixes_ready_)
#else
    if (!__atomic_load_n(&recomp_fixes_ready_, __ATOMIC_ACQUIRE))
#endif
        recomp_fixes_init();
    return recomp_fix_on_[id];
}

/* The game's own choice: a comma list of names ("-name" turns one off).
 * Call before the guest runs; RECOMP_FIX is applied after it. Returns the
 * number of names it did not know (each is reported). */
int recomp_fixes_set(const char *list);

/* By name, or -1. */
int recomp_fix_find(const char *name);
const char *recomp_fix_name(recomp_fix_id id);

/* The catalogue, to a stream (RECOMP_FIX=help). */
void recomp_fixes_print(void *file);

#ifdef __cplusplus
}
#endif

#endif /* RECOMP_FIXES_H */

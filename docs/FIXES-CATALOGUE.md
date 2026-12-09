# Per-game fixes

Generated from `src/platform/recomp_fixes.h` by `tools/fixes/catalogue.py`; edit the header, not this page.

A per-game fix is built into AntBox and off unless a game turns it on, from its main:
`recomp_fixes_set("name,name")`. `RECOMP_FIX=name,-name` changes the set for an A/B run;
`RECOMP_FIX=help` prints this list. A fix shown hardware-correct that every game passes with
moves into the core and leaves this page. A **workaround** makes a symptom go without a known
cause, and waits for the real fix.

Looking for a symptom? Search this page for what you see.

## `xapi_port_order` (measured)

- **Games verified on:** Test Drive 2002 (XDK 4361)
- **Symptom:** the scripted or first pad is player 3; a title that reads player 1 only ignores it
- **Cause:** XAPI numbers a pad's slot from the root-hub port as the console wires it: front ports 1-4 are root ports 3, 4, 1, 2. With two root ports and the pad on the first, the pad is slot 2
- **Evidence:** measured on TD2002 by which port block the title's Start store wrote: root 1 -> slot 2, 2 -> 3, 3 -> 0, 4 -> 1; HC1 never driven (td2002-native DESIGN.md "Pad input")
- **Source:** Test Drive 2002 native port, 2026-11-30

# Game checks: look check and timing runs

Two rules for a game's own check (its `tools/check.sh` or the like), both learnt on
Double-S.T.E.A.L 2.

## Look check: compare the window with the dumps

A check that counts frame dumps says the dumps exist, not that they are right. DS2's dumps
read its X1R5G5B5 frames as R5G6B5 for months (fixed in AntBox 7dcfbb3e); every check "had
its dumps" and every golden frame was compared against equally wrong pictures. The window
was right all along, because the presenter decodes the frame on its own path.

`tools/look/look_check.sh` runs the game in a window with the same flips listed for both
`RECOMP_WINDOW_SHOT` (the presenter's pixels) and `RECOMP_FB_DUMP_AT` (the dump from guest
memory), then `tools/look/compare_shots.py` pairs `<out>/wwin_flipNNNNN.bmp` with
`<out>/fflip_NNNNN.bmp`, scales both to one small grid and fails a pair whose mean absolute
difference, any channel's mean, or its share of strongly green or magenta cells moved too far
(`--max-mad`, `--max-channel`, `--max-cast`). It prints a line a pair and writes
`<out>/look.json`.

In a game's check, with its own route in the environment:

```bash
LOOK_AT=300,600,900,1200 LOOK_OUT=work/runs/look LOOK_SECS=100 \
RECOMP_PAD_SCRIPT="7000:start,9000:start,13000:a" \
    "$ANTBOX/tools/look/look_check.sh" bin/mygame --save-dir work/save || fail look
```

Pick flips where the picture holds still for a frame or two (a menu, a pause): the window
shot of a dropped flip is the next frame shown, under that frame's number. Exit codes: 0 pass,
1 a pair over a threshold, 2 no pairs (no window shots or no dumps), 3 no display.

Window shots need a display. On the farm that is a PC with one:
`tools/check.sh look` on a PC with the game and a graphics card. It does not
run headless; keep it as its own step of the check.

`compare_shots.py DIR` works on any directory of such pairs, e.g. a run made by hand.

## Timing runs: frame dumps off

A frame dump syncs the GPU and reads the frame back: about 27 ms on the Deck, so a frametime
run with dumps on measures the dumps. With `RECOMP_TRACE=frametime=<file>` and any of
`RECOMP_FB_DUMP`, `RECOMP_FB_DUMP_AT`, `RECOMP_FB_DUMP_FLIPS` (and `RECOMP_PB_REPORT_MS` with
them), or `RECOMP_WINDOW_SHOT`, the runtime prints at startup:

```
  [FRAMETIME] WARNING: frame dumps are on (RECOMP_FB_DUMP, ...): ...
```

The frametime CSV's last column, `dump`, counts the frame dumps written in that frame. An
analysis that must run with dumps skips rows with `dump > 0` (`tools/bench/run.py` does). The
column is appended, so readers by column name (`csv.DictReader`) are unaffected.

A game's timing check should fail on the warning line rather than hope:

```bash
grep -q 'FRAMETIME\] WARNING: frame dumps' work/runs/deck/run.log && fail "timing run with dumps"
```

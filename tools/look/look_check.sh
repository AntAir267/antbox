#!/usr/bin/env bash
# tools/look/look_check.sh BIN [ARGS...]: run a game in a window, saving at the same flips both what
# the window shows (RECOMP_WINDOW_SHOT) and the frame dump (RECOMP_FB_DUMP_AT), then compare them
# picture for picture (tools/look/compare_shots.py). It catches a dump that decodes the frame wrong
# (Double-S.T.E.A.L 2's X1R5G5B5 read as R5G6B5, fixed in AntBox 7dcfbb3e), which a check that only
# counts its dumps cannot see. Exit: compare_shots.py's (0 pass, 1 a pair over a threshold, 2 no
# pairs), or 3 when there is no display to open a window on.
#
# The game's own check calls it with its route: the pad script and anything else in the
# environment pass through to the game, ARGS go on its command line.
#
#   LOOK_AT=300,600,900       flips to shoot and dump (default 300,600,900,1200,1500,1800)
#   LOOK_OUT=work/runs/look   where the pictures and run.log go (emptied first)
#   LOOK_SECS=100             how long the game runs (SIGINT then, as timeout -s INT)
#   LOOK_COMPARE="--max-cast 0.08"   more arguments for compare_shots.py
#   PYTHON=python3
#
# Window shots need a display: on a test farm, a PC with one. RECOMP_HEADLESS
# is cleared for the run.
set -u
if [[ $# -lt 1 ]]; then
    sed -n '2,20p' "$0"
    exit 2
fi
HERE="$(cd "$(dirname "$0")" && pwd)"
BIN=$1; shift
AT=${LOOK_AT:-300,600,900,1200,1500,1800}
OUT=${LOOK_OUT:-work/runs/look}
SECS=${LOOK_SECS:-100}
PY=${PYTHON:-python3}

if [[ -z "${DISPLAY:-}" && -z "${WAYLAND_DISPLAY:-}" && "$(uname)" == Linux ]]; then
    echo "look: no DISPLAY or WAYLAND_DISPLAY: window shots need a display"
    exit 3
fi
rm -rf "$OUT"; mkdir -p "$OUT"
echo "look: $BIN at flips $AT, $SECS s, into $OUT"
env -u RECOMP_HEADLESS \
    RECOMP_WINDOW_SHOT="$AT" RECOMP_WINDOW_SHOT_PREFIX="$OUT/w" \
    RECOMP_FB_DUMP="$OUT/f" RECOMP_FB_DUMP_AT="$AT" \
    timeout -s INT "$SECS" "$BIN" "$@" > "$OUT/run.log" 2>&1
rc=$?
echo "exit $rc" >> "$OUT/run.log"
echo "look: game exit $rc, $(grep -ac 'window shot:' "$OUT/run.log") window shots," \
     "$(grep -ac -i 'crash report\|SIGSEGV\|fatal' "$OUT/run.log") crash lines (log: $OUT/run.log)"
# shellcheck disable=SC2086
"$PY" "$HERE/compare_shots.py" "$OUT" --win-prefix w --dump-prefix f \
    --json "$OUT/look.json" ${LOOK_COMPARE:-}

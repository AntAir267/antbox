#!/usr/bin/env bash
# tests/stubgame/check_win.sh OUT_DIR: judge a run of the Windows package (run.cmd's out folder,
# copied back) with the Linux run's own check (check.py): the same result file, the same log lines,
# and on the cpu backend the same frames to the bit (expected_frames.txt). Exit 0 = PASS.
#   STUBGAME_VULKAN=auto|1|0   as in run.sh: auto skips Vulkan when no device came up (the program
#                              then ends with 0 all the same: a crash or a hang there is a failure)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
O="${1:?usage: check_win.sh OUT_DIR}"
PY="${PYTHON:-python3}"
ok=1
check() {   # backend, check.py's extra arguments...
    local R="$O/$1"; shift
    local rc; rc="$(tr -d ' \r\n' < "$R/exit.txt" 2>/dev/null || true)"
    [[ "$rc" == 0 ]] && echo "PASS exit code 0" || { echo "FAIL exit code ${rc:-none: it did not end} (want 0)"; ok=0; }
    [[ -f "$R/log.txt" ]] || { echo "FAIL no $R/log.txt"; ok=0; return; }
    "$PY" "$HERE/check.py" --asm "$HERE/stub.asm" --expected "$HERE/expected_result.txt" \
        --result "$R/save/TDATA/stub_result.txt" --log "$R/log.txt" "$@" || ok=0
}
echo "==> Windows run: cpu backend"
mapfile -t FR < <(sed -n 's/\r$//; s/.*\[GPU\] dump .*\(frame_[^\/\\]*\.bmp\): frame at flip.*/\1/p' "$O/cpu/log.txt" 2>/dev/null)
check cpu --frames 2 --frame-sha "$HERE/expected_frames.txt" "${FR[@]/#/--frame=$O/cpu/}"
if [[ "${STUBGAME_VULKAN:-auto}" != 0 ]]; then
    echo "==> Windows run: vulkan backend"
    planned="$(tr -d ' \r\n' < "$O/vulkan-planned.txt" 2>/dev/null || true)"
    if [[ "$planned" == 0 ]]; then
        echo "SKIP vulkan: not run (this build has no shader compiler)"
        [[ "${STUBGAME_VULKAN:-auto}" == 1 ]] && ok=0
    elif grep -q "\[vulkan\] backend up" "$O/vulkan/log.txt" 2>/dev/null; then
        mapfile -t FR < <(ls "$O"/vulkan/frame_flip_*.bmp 2>/dev/null)
        check vulkan "${FR[@]/#/--frame=}"
    elif [[ "$(tr -d ' \r\n' < "$O/vulkan/exit.txt" 2>/dev/null || true)" != 0 ]]; then
        echo "FAIL vulkan: planned (${planned:-unknown}), but it crashed or never ended ($O/vulkan)"; ok=0
    else
        echo "SKIP vulkan: no device came up ($O/vulkan/log.txt)"
        [[ "${STUBGAME_VULKAN:-auto}" == 1 ]] && ok=0
    fi
fi
echo "stubgame on Windows: $([[ $ok == 1 ]] && echo PASS || echo FAIL)"
[[ $ok == 1 ]]

#!/usr/bin/env bash
# tests/stubgame/run.sh: the whole chain with no game files. Assembles the stub game (stub.asm)
# into an XBE (mkxbe.py), runs the real pipeline over it (xbe_parser, disasm, func_id,
# abi_analysis, recomp), builds the generated C against the runtime (CMakeLists.txt beside this),
# runs it headless and checks its result file, its log and its frames (check.py). Exit 0 = PASS.
#
#   tests/stubgame/run.sh [WORK_DIR]          (default build/stubgame)
#
# Environment:
#   PYTHON=<python 3 with capstone>     default python3
#   CC / CXX                            default clang-20 / clang++-20 when present, else clang / clang++
#   JOBS=<n>                            build jobs (default CI_JOBS, else nproc)
#   STUBGAME_GEN_ONLY=1                 stop after the recompiler (tools/ci/win.sh builds the rest)
#   STUBGAME_VULKAN=auto|1|0            also run the Vulkan backend: auto (default) when the build
#                                       has it, skipped when no device comes up; 1 makes a missing
#                                       device a failure
# Needs: nasm, cmake, ninja, clang + lld, and the runtime's development packages
# (tools/ci/stub.sh lists them for Ubuntu).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
HERE="$ROOT/tests/stubgame"
W="${1:-$ROOT/build/stubgame}"
mkdir -p "$W"
W="$(cd "$W" && pwd)"
PY="${PYTHON:-python3}"
if command -v clang-20 >/dev/null; then CC="${CC:-clang-20}"; CXX="${CXX:-clang++-20}"; fi
CC="${CC:-clang}"; CXX="${CXX:-clang++}"
JOBS="${JOBS:-${CI_JOBS:-$(nproc)}}"
T0=$SECONDS
step() { echo "==> $*"; }
fail() { echo "stubgame: FAIL ($*)"; exit 1; }

"$PY" -c 'import capstone' 2>/dev/null || fail "$PY has no capstone (apt: python3-capstone)"
command -v nasm >/dev/null || fail "no nasm"

step "assemble the stub and write its XBE"
mkdir -p "$W/game"
"$PY" "$HERE/mkxbe.py" "$W/game/default.xbe"

step "recompile: xbe_parser, disasm, func_id, abi_analysis, recomp"
X="$W/game/default.xbe"; O="$W/xr"; GEN="$W/gen"
rm -rf "$O" "$GEN"; mkdir -p "$O"
run_tool() {   # name, log, args...
    local name=$1 log=$2; shift 2
    (cd "$ROOT" && "$PY" -m "tools.$name" "$@") > "$log" 2>&1 || { tail -20 "$log"; fail "$name"; }
}
run_tool xbe_parser "$O/xbe_parser.log" "$X" --json "$O/analysis.json" --quiet
run_tool disasm "$O/disasm.log" "$X" --analysis-json "$O/analysis.json" -o "$O/disasm"
run_tool func_id "$O/func_id.log" "$X" --functions "$O/disasm/functions.json" \
    --strings "$O/disasm/strings.json" --xrefs "$O/disasm/xrefs.json" -o "$O/func_id"
run_tool abi_analysis "$O/abi.log" "$X" --functions "$O/disasm/functions.json" \
    --identified "$O/func_id/identified_functions.json" --output-dir "$O/abi"
run_tool recomp "$O/recomp.log" "$X" --all --split 250 --disasm-dir "$O/disasm" \
    --func-id-dir "$O/func_id" --abi-dir "$O/abi" --gen-dir "$GEN" -o "$O/recomp"
grep -E "functions \(.* failed\)" "$O/recomp.log" || true
grep -qE "\(0 failed\)" "$O/recomp.log" || fail "the recompiler failed on some functions ($O/recomp.log)"

[[ "${STUBGAME_GEN_ONLY:-0}" == 1 ]] && { echo "stubgame: generated code in $GEN"; exit 0; }

step "build ($CC, $JOBS jobs)"
B="$W/build"
if [[ -f "$B/CMakeCache.txt" ]] && ! grep -qx "CMAKE_HOME_DIRECTORY:INTERNAL=$HERE" "$B/CMakeCache.txt"; then
    rm -rf "$B"
fi
if [[ ! -f "$B/build.ninja" ]]; then
    cmake -S "$HERE" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
        -DSTUBGAME_GEN_DIR="$GEN" -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
        > "$W/configure.log" 2>&1 || { tail -30 "$W/configure.log"; fail "configure"; }
fi
nice ninja -C "$B" -j"$JOBS" stubgame > "$W/build.log" 2>&1 || {
    grep -m20 -E "error|FAILED" "$W/build.log"; fail "build"; }
VK=0
grep -q "XBOXRECOMP_HAVE_VULKAN" "$B/build.ninja" && VK=1

# One run: backend, run dir. Its own HOME and cache dirs, so nothing lands in the user's.
# Every kernel call logged (the default budget is 200 a run; the stub makes a few dozen, more while
# it waits for the GPU), so DbgPrint's lines are always there.
run_game() {
    local backend=$1 R=$2
    rm -rf "$R"; mkdir -p "$R/save" "$R/home"
    local debug="fb_dump=$R/frame_,fb_dump_flips=1"
    [[ $backend == vulkan ]] && debug="fb_dump=$R/frame_,fb_dump_at=0-9"
    (cd "$R" && env HOME="$R/home" XDG_CACHE_HOME="$R/home/.cache" XDG_DATA_HOME="$R/home/.local/share" \
        XDG_CONFIG_HOME="$R/home/.config" RECOMP_HEADLESS=1 RECOMP_PB_EXEC=1 RECOMP_KERNEL_LOG_BUDGET=1000000 \
        RECOMP_SEH=1 \
        RECOMP_PB_BACKEND="$backend" RECOMP_DEBUG="$debug" \
        timeout 120 "$B/stubgame" --game-dir "$W/game" --save-dir "$R/save") > "$R/log.txt" 2>&1
}
check() {   # run dir, extra check.py args...
    local R=$1; shift
    "$PY" "$HERE/check.py" --asm "$HERE/stub.asm" --expected "$HERE/expected_result.txt" \
        --result "$R/save/TDATA/stub_result.txt" --log "$R/log.txt" "$@"
}

step "run: cpu backend"
R="$W/run-cpu"
rc=0; run_game cpu "$R" || rc=$?
echo "exit code $rc"
# the presented frames (the dumps at each flip), in order
mapfile -t FR < <(sed -n 's/.*\[GPU\] dump \(.*\.bmp\): frame at flip.*/\1/p' "$R/log.txt")
ok=1
check "$R" --frames 2 --frame-sha "$HERE/expected_frames.txt" "${FR[@]/#/--frame=}" || ok=0
[[ $rc == 0 ]] || { echo "FAIL exit code $rc (want 0)"; ok=0; }

if [[ "${STUBGAME_VULKAN:-auto}" != 0 ]]; then
    if [[ $VK == 1 ]]; then
        step "run: vulkan backend"
        R="$W/run-vulkan"
        rc=0; run_game vulkan "$R" || rc=$?
        if ! grep -q "\[vulkan\] backend up" "$R/log.txt"; then
            echo "SKIP vulkan: no device came up ($R/log.txt)"
            [[ "${STUBGAME_VULKAN:-auto}" == 1 ]] && ok=0
        else
            mapfile -t FR < <(ls "$R"/frame_flip_*.bmp 2>/dev/null)
            check "$R" "${FR[@]/#/--frame=}" || ok=0
            [[ $rc == 0 ]] || { echo "FAIL vulkan exit code $rc (want 0)"; ok=0; }
        fi
    else
        echo "SKIP vulkan: the build has no Vulkan backend"
        [[ "${STUBGAME_VULKAN:-auto}" == 1 ]] && ok=0
    fi
fi

echo "stubgame: $([[ $ok == 1 ]] && echo PASS || echo FAIL) in $((SECONDS - T0)) s (work dir $W)"
[[ $ok == 1 ]]

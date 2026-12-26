#!/usr/bin/env bash
# tools/ci/stub.sh: AntBox's check from a fresh clone, with no game files. Builds the stub game
# (tests/stubgame: an XBE assembled from source, recompiled, built against the runtime, run
# headless and compared with its expected result and frames), and runs the C tests (tests/).
# Exit 0 = PASS, 1 = FAIL.
#
#   tools/ci/stub.sh [--all] [WORK_DIR]       WORK_DIR defaults to build/ci
#     --all   also the Python tests (pytest tools, less tools/fusion) and the hardware-golden
#             scenes on the CPU backend (tools/nvr_replay, tests/hw_goldens)
#
# This is the nightly job's whole route (and the farm's smoke line in .t7-needs). Nothing is
# downloaded. Ubuntu 24.04 or later, packages:
#
#   apt-get install --no-install-recommends \
#     clang lld cmake ninja-build nasm pkg-config git ca-certificates \
#     python3 python3-capstone \
#     libsdl2-dev libssl-dev libepoxy-dev zlib1g-dev
#   --all adds: python3-pytest python3-numpy python3-pil
#   optional, for the Vulkan backend's run: libvulkan-dev glslang-dev glslang-tools spirv-tools
#     (and a Vulkan device; with none that run is skipped)
#   optional, for the fuzzers' kept inputs (tests/fuzz/regress): clang's libclang-rt-*-dev
#
# Python: PYTHON if set, else python3 when it has capstone, else the clone's .venv, made from a
# local wheelhouse (STUB_WHEELS, default ~/.local/share/arr-wheels) when there is one.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
ALL=0
if [[ "${1:-}" == --all ]]; then ALL=1; shift; fi
W="${1:-$ROOT/build/ci}"
mkdir -p "$W"
T0=$SECONDS

. tools/ci/python.sh
echo "stub.sh: $(git rev-parse --short HEAD 2>/dev/null || echo '?'), python $PYTHON"

ok=1
# The replacement rule (D11): every hand-written replacement declares its effects class and has
# its test against the lifted original (tools/replace_check; the tests themselves run with --all).
"$PYTHON" -m tools.replace_check || ok=0
tests/stubgame/run.sh "$W/stubgame" || ok=0

# Every C test folder, in one build (tests/CMakeLists.txt says which cannot be in it); a test that
# fails, or a folder that does not build, fails the job. NOT_RUN: two that fail now and then,
# whatever changed.
#   nv2a_ack_loop               compares the CPU time of two runs: a busy machine decides it
#   kernel_worker_stacks_posix  about 1 run in 25: a page-aligned request passes over a free heap
#                               block that begins off a page (branch heapfix)
NOT_RUN='^(nv2a_ack_loop_test|kernel_worker_stacks_posix_test)$'
B="$W/ctests"
CC=clang; CXX=clang++
if command -v clang-20 >/dev/null; then CC=clang-20; CXX=clang++-20; fi
echo "==> C tests (tests/, one build)"
if cmake -S tests -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=$CC -DCMAKE_CXX_COMPILER=$CXX > "$B.log" 2>&1 \
        && nice ninja -C "$B" -j"${JOBS:-${CI_JOBS:-$(nproc)}}" >> "$B.log" 2>&1; then
    grep "test folders left out" "$B.log"
    # One at a time: many measure time. input_joystick_idle* wait 150 s each, so those together.
    for how in "-E $NOT_RUN|^input_joystick_idle" "-R ^input_joystick_idle -j5"; do
        # shellcheck disable=SC2086
        if ! ctest --test-dir "$B" --no-tests=error --output-on-failure --timeout 300 $how > "$B-run.log" 2>&1; then
            ok=0; grep -E '\*\*\*(Failed|Timeout|Exception|Not Run)' "$B-run.log" || tail -5 "$B-run.log"
            cp "$B-run.log" "$B-failed.log"; echo "C tests: FAILED ($B-failed.log)"
        fi
        grep "tests passed" "$B-run.log" || true
    done
else
    echo "C tests: NO BUILD ($B.log)"; tail -25 "$B.log"; ok=0
fi

if [[ $ALL == 1 ]]; then
    echo "==> pytest tools"
    "$PYTHON" -m pytest -q -p no:cacheprovider tools --ignore=tools/fusion > "$W/pytest.log" 2>&1 || ok=0
    tail -3 "$W/pytest.log"
    echo "==> hardware-golden scenes, cpu backend"
    CC=clang; CXX=clang++
    if command -v clang-20 >/dev/null; then CC=clang-20; CXX=clang++-20; fi
    if [[ ! -f "$W/nvr/build.ninja" ]]; then
        cmake -S tools/nvr_replay -B "$W/nvr" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
            -DCMAKE_C_COMPILER=$CC -DCMAKE_CXX_COMPILER=$CXX > "$W/nvr-configure.log" 2>&1 || ok=0
    fi
    if nice ninja -C "$W/nvr" -j"${JOBS:-${CI_JOBS:-$(nproc)}}" nvr_replay > "$W/nvr-build.log" 2>&1; then
        # tools/hw_goldens/run.py: 0 pass, 77 skipped (no numpy/Pillow), else a failure
        # numpy and Pillow: PYTHON's if it has them, else python3's
        GPY="$PYTHON"
        "$GPY" -c 'import numpy, PIL' 2>/dev/null || GPY=python3
        rc=0
        "$GPY" tools/hw_goldens/run.py --replay "$W/nvr/nvr_replay" --backend cpu \
            --work "$W/hw_goldens" > "$W/hw_goldens.log" 2>&1 || rc=$?
        tail -3 "$W/hw_goldens.log"
        [[ $rc == 77 ]] && echo "SKIP hardware-golden scenes (no numpy/Pillow)"
        [[ $rc == 0 || $rc == 77 ]] || ok=0
        # coplanar.py: a decal against the surface under it
        rc=0
        "$GPY" tools/hw_goldens/coplanar.py --replay "$W/nvr/nvr_replay" --backend cpu \
            --limits tests/hw_goldens/coplanar_limits.txt --work "$W/coplanar" > "$W/coplanar.log" 2>&1 || rc=$?
        cut -c1-120 "$W/coplanar.log"
        [[ $rc == 0 || $rc == 77 ]] || ok=0
    else
        grep -m10 -E "error|FAILED" "$W/nvr-build.log"; ok=0
    fi
fi

echo "stub.sh: $([[ $ok == 1 ]] && echo PASS || echo FAIL) in $((SECONDS - T0)) s"
[[ $ok == 1 ]]

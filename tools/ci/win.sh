#!/usr/bin/env bash
# tools/ci/win.sh: AntBox's Windows gate, from Linux and with no game files. Exit 0 = PASS, 1 = FAIL.
#
#   tools/ci/win.sh [--check-only] [WORK_DIR]         WORK_DIR defaults to build/ci-win
#
# 1. Compile check: every C and C++ file under src/ that is for Windows (the others are named,
#    with why, in tools/win/check_compile.py), unoptimised, for both Windows hosts (SDL2 + Vulkan,
#    and the older GDI + Direct3D 11). --check-only stops here.
# 2. Build: the stub game (tests/stubgame: no Xbox code) recompiled, built and linked into
#    stubgame.exe with SDL2, Vulkan and the settings overlay, as a game's Windows build is.
# 3. Package: WORK_DIR/pkg, the folder to run on a Windows PC: run.cmd there, then
#    tests/stubgame/check_win.sh on the out folder it leaves.
# 4. Run it under Wine and check it, when WINE_DIR names a Wine (bin/wine, lib/). Wine is not
#    Windows: a pass here does not replace step 3 on a real PC.
#
# Needs stub.sh's Python and nasm, cmake, ninja, and the sources tools/win/deps.sh names (Zig,
# SDL2, glslang, Vulkan-Headers); it downloads nothing. Those are built once into $XR_WINDEPS
# (default ~/.cache/antbox-windeps).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
ONLY=0
if [[ "${1:-}" == --check-only ]]; then ONLY=1; shift; fi
W="${1:-$ROOT/build/ci-win}"
mkdir -p "$W"; W="$(cd "$W" && pwd)"
export XR_WINDEPS="${XR_WINDEPS:-$HOME/.cache/antbox-windeps}"
JOBS="${JOBS:-${CI_JOBS:-$(nproc)}}"
T0=$SECONDS
step() { echo "==> $* (at $((SECONDS - T0)) s)"; }
fail() { echo "win.sh: FAIL ($*) in $((SECONDS - T0)) s"; exit 1; }

step "dependencies"
tools/win/deps.sh "$XR_WINDEPS" || fail "dependencies"
export ZIG_LOCAL_CACHE_DIR="$W/zig-cache"

configure() {   # build dir, source dir, options...
    local B=$1 S=$2; shift 2
    cmake -S "$S" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
        -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/zig-mingw-x86_64.cmake" -DXR_WINDEPS="$XR_WINDEPS" \
        "$@" > "$B.configure.log" 2>&1 || { tail -30 "$B.configure.log"; fail "configure $B"; }
}
# Vulkan_LIBRARY: FindVulkan wants a name; nothing links it (the loader is opened at run time).
VK=(-DVulkan_INCLUDE_DIR="$XR_WINDEPS/vulkan/include" -DVulkan_LIBRARY=not-linked)

step "compile check, both Windows hosts"
rm -rf "$W/check-vulkan" "$W/check-gdi"
configure "$W/check-vulkan" "$ROOT" "${VK[@]}" -DXBOXRECOMP_ENHANCE=ON -DXBOXRECOMP_OVERLAY=ON
grep -q "XBOXRECOMP_HAVE_VULKAN" "$W/check-vulkan/build.ninja" || fail "the Vulkan backend is not in the build"
configure "$W/check-gdi" "$ROOT" -DXBOXRECOMP_WIN_VULKAN=OFF -DXBOXRECOMP_ENHANCE=ON
for b in check-vulkan check-gdi; do     # the generated build id header
    ninja -C "$W/$b" xr_build_id > "$W/$b.id.log" 2>&1 || { tail -5 "$W/$b.id.log"; fail "build id"; }
done
python3 tools/win/check_compile.py --jobs "$JOBS" "$W/check-vulkan" "$W/check-gdi" || fail "compile check"
if [[ $ONLY == 1 ]]; then echo "win.sh: PASS (compile check only) in $((SECONDS - T0)) s"; exit 0; fi

. tools/ci/python.sh       # one with capstone, for the recompiler
PY="$PYTHON"
step "recompile the stub game"
STUBGAME_GEN_ONLY=1 PYTHON="$PY" tests/stubgame/run.sh "$W/stubgame" || fail "stub game's code"

step "build and link stubgame.exe ($JOBS jobs)"
B="$W/build"
rm -rf "$B"
configure "$B" "$ROOT/tests/stubgame" "${VK[@]}" -DSTUBGAME_GEN_DIR="$W/stubgame/gen" \
    -DXBOXRECOMP_ENHANCE=ON -DXBOXRECOMP_OVERLAY=ON
for d in XBOXRECOMP_HAVE_VULKAN XBOXRECOMP_HAVE_OVERLAY; do
    grep -q -- "-D$d=1" "$B/build.ninja" || fail "stubgame.exe would be built without $d"
done
nice ninja -C "$B" -j"$JOBS" stubgame > "$W/build.log" 2>&1 \
    || { grep -m30 -E "error: |undefined symbol|FAILED:" "$W/build.log"; fail "build ($W/build.log)"; }
[[ "$(head -c2 "$B/stubgame.exe")" == MZ ]] || fail "stubgame.exe is not a Windows program"

step "package"
rm -rf "$W/pkg"; mkdir -p "$W/pkg/game"
cp "$B/stubgame.exe" "$W/pkg/"
cp "$W/stubgame/game/default.xbe" "$W/pkg/game/"
sed 's/$/\r/' tests/stubgame/run.cmd > "$W/pkg/run.cmd"
NOTE="" RUN_VK=1
if [[ -f "$XR_WINDEPS/glslang-standin" ]]; then
    RUN_VK=0
    NOTE="; Vulkan linked but not runnable (no glslang source: tools/win/deps.sh)"
fi
# always written: a copy to the Windows PC never deletes an older package's files
printf '@set STUBGAME_RUN_VULKAN=%s\r\n' "$RUN_VK" > "$W/pkg/settings.cmd"
ls -l "$W/pkg/stubgame.exe"

if [[ -n "${WINE_DIR:-}" ]]; then
    step "run under Wine ($WINE_DIR)"
    export WINEPREFIX="$W/wine/share/pfx" WINEDEBUG="${WINEDEBUG:--all}" WINEDLLPATH="$WINE_DIR/lib/wine" WINESERVER="$WINE_DIR/bin/wineserver"
    export LD_LIBRARY_PATH="$WINE_DIR/lib/x86_64-linux-gnu" WINEDLLOVERRIDES="mscoree,mshtml,winemenubuilder.exe="
    rm -rf "$W/wine"; mkdir -p "$W/wine/share"
    if [[ -d "$WINE_DIR/share/default_pfx" ]]; then     # Proton's: a ready prefix, linked to ../../lib
        cp -a "$WINE_DIR/share/default_pfx" "$WINEPREFIX"
        ln -sfn "$WINE_DIR/lib" "$W/wine/lib"
        ln -sfn ../drive_c "$WINEPREFIX/dosdevices/c:"; ln -sfn / "$WINEPREFIX/dosdevices/z:"
    fi
    timeout 120 "$WINE_DIR/bin/wine" wineboot -u > "$W/wine.log" 2>&1 || fail "wineboot ($W/wine.log)"
    rc=0; timeout 300 "$WINE_DIR/bin/wine" cmd /c "$W/pkg/run.cmd" >> "$W/wine.log" 2>&1 || rc=$?
    "$WINE_DIR/bin/wineserver" -k || true
    unset LD_LIBRARY_PATH
    [[ $rc == 0 ]] || fail "run.cmd ended with $rc under Wine (124: still running after 300 s; $W/wine.log)"
    # out of the package: a run on a real PC must not be judged by files Wine left
    [[ -d "$W/pkg/out" ]] || fail "run.cmd left no out folder ($W/wine.log)"
    rm -rf "$W/wine-out"; mv "$W/pkg/out" "$W/wine-out"; rm -f "$W/pkg/xbox_kernel.log"
    PYTHON="$PY" tests/stubgame/check_win.sh "$W/wine-out" || fail "the run under Wine"
fi
echo "win.sh: PASS in $((SECONDS - T0)) s; package $W/pkg$NOTE"

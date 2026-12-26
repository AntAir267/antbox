#!/usr/bin/env bash
# tools/win/deps.sh: what a Windows cross build of AntBox needs, built from sources already on
# this PC into one prefix. Downloads nothing: a missing source is named, and the exit code is 3.
#
#   tools/win/deps.sh [PREFIX]          (default $XR_WINDEPS, else ~/.cache/antbox-windeps)
#
#   bin/       wrappers: zig cc / c++ / ar / ranlib / rc for x86_64-windows-gnu
#   SDL2       static library, headers, CMake config (zlib licence)
#   glslang    static library, no SPIR-V optimizer (BSD-3-Clause and others, its LICENSE.txt); with
#              no source on this PC, a stand-in (glslang_standin.c) that links and compiles no
#              shader: the file glslang-standin in the prefix says so, and win.sh reports it
#   vulkan/    headers only (Apache-2.0 or MIT); vulkan-1.dll is opened at run time (vk_dyn.h)
#
# Each source is an environment variable, else the first match under XR_SRC_ROOT (the folder this repository is in):
#   ZIG            the zig 0.17 program          (*/third_party/zig-x86_64-linux-*/zig)
#   SDL2_SRC       SDL 2 source tree             (*/third_party/SDL2-2.*)
#   GLSLANG_SRC    glslang source tree, 14 or later: Vulkan 1.3 and glslang/Public/resource_limits_c.h
#                                                (*/third*party/glslang)
#   GLSLANG_HEADERS  for the stand-in: a folder with glslang/ headers (/usr/include: glslang-dev)
#   VULKAN_HEADERS Vulkan-Headers source tree    (*/third*party/Vulkan-Headers)
set -euo pipefail
P="${1:-${XR_WINDEPS:-$HOME/.cache/antbox-windeps}}"
R="${XR_SRC_ROOT:-$(cd "$(dirname "$0")/../../.." && pwd)}"
JOBS="${JOBS:-${CI_JOBS:-$(nproc)}}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
missing=0
# first existing path of a glob that holds the file $1
pick() {
    local probe=$1 d; shift
    for d in "$@"; do [[ -e "$d/$probe" ]] && { echo "$d"; return 0; }; done
    return 0
}
need() {   # what, the path that must exist
    [[ -e "$2" ]] || { echo "deps.sh: missing $1${2:+ (no $2)}"; missing=1; }
}
shopt -s nullglob
if [[ -z "${ZIG:-}" ]]; then
    d="$(pick zig "$R"/*/third_party/zig-x86_64-linux-0.17*)"
    ZIG="${d:+$d/zig}"; ZIG="${ZIG:-$(command -v zig || true)}"
fi
SDL2_SRC="${SDL2_SRC:-$(pick include/SDL_version.h "$R"/*/third_party/SDL2-2.*)}"
GLSLANG_SRC="${GLSLANG_SRC:-$(pick glslang/Public/resource_limits_c.h "$R"/*/third*party/glslang)}"
VULKAN_HEADERS="${VULKAN_HEADERS:-$(pick include/vulkan/vulkan_core.h "$R"/*/third*party/Vulkan-Headers)}"
need "ZIG: Zig 0.17.0 for x86_64 Linux, ziglang.org, MIT" "$ZIG"
need "SDL2_SRC: SDL2 2.32.10 source, github.com/libsdl-org/SDL, zlib licence" \
    "${SDL2_SRC:+$SDL2_SRC/include/SDL_version.h}"
GLSLANG_HEADERS="${GLSLANG_HEADERS:-$(pick glslang/Public/resource_limits_c.h /usr/include)}"
need "GLSLANG_SRC (or glslang-dev's headers): glslang 14+ source, github.com/KhronosGroup/glslang, BSD-3-Clause" \
    "$(g="${GLSLANG_SRC:-$GLSLANG_HEADERS}"; echo "${g:+$g/glslang/Public/resource_limits_c.h}")"
need "VULKAN_HEADERS: Vulkan-Headers, github.com/KhronosGroup/Vulkan-Headers, Apache-2.0" \
    "${VULKAN_HEADERS:+$VULKAN_HEADERS/include/vulkan/vulkan_core.h}"
[[ $missing == 0 ]] || exit 3
ZV="$("$ZIG" version)" || { echo "deps.sh: $ZIG does not run"; exit 3; }
[[ "$ZV" == 0.17.* ]] || { echo "deps.sh: $ZIG is version $ZV, want 0.17"; exit 3; }

# This script empties the prefix to make it again, so it only touches one it made itself.
MARK=.antbox-windeps
if [[ -d "$P" && ! -e "$P/$MARK" && -n "$(ls -A "$P")" ]]; then
    echo "deps.sh: $P has files and was not made by this script; name an empty or new folder"; exit 3
fi
mkdir -p "$P/log"; touch "$P/$MARK"
P="$(cd "$P" && pwd)"

# A prefix made from other sources (their file names, sizes and times), another Zig or another
# version of this script is made again.
sources() {
    local d
    for d in "$SDL2_SRC" "${GLSLANG_SRC:-$GLSLANG_HEADERS/glslang}" "$VULKAN_HEADERS/include"; do
        echo "$d"; find "$d" -name .git -prune -o -type f -printf '%P %s %T@\n' | LC_ALL=C sort
    done
}
ID="$({ cat "$0" "$ROOT/cmake/zig-mingw-x86_64.cmake" "$ROOT/tools/win/glslang_standin.c"; echo "$ZIG $ZV"; sources; } | sha256sum | cut -c1-32)"
if [[ "$(cat "$P/ready" 2>/dev/null)" == "$ID" ]]; then echo "deps.sh: ready in $P"; exit 0; fi
rm -rf "$P/ready" "$P/glslang-standin" "$P/bin" "$P/build" "$P/lib" "$P/include" "$P/vulkan"
mkdir -p "$P/bin" "$P/vulkan"

wrap() {   # name, zig arguments
    printf '#!/bin/sh\nexec "%s" %s "$@"\n' "$ZIG" "$2" > "$P/bin/$1"
    chmod +x "$P/bin/$1"
}
# zig cc turns UBSan on in unoptimised builds and makes __DATE__ an error in optimised ones: both
# off, as with any other compiler.
wrap zig-cc "cc -target x86_64-windows-gnu -fno-sanitize=undefined -Wno-date-time"
wrap zig-c++ "c++ -target x86_64-windows-gnu -fno-sanitize=undefined -Wno-date-time"
wrap zig-ar ar
wrap zig-ranlib ranlib
wrap zig-rc rc

cp -R "$VULKAN_HEADERS/include" "$P/vulkan/"
build() {   # name, source, cmake options...
    local n=$1 s=$2; shift 2
    echo "deps.sh: building $n from $s"
    { cmake -S "$s" -B "$P/build/$n" -G Ninja -DCMAKE_BUILD_TYPE=Release \
          -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/zig-mingw-x86_64.cmake" -DXR_WINDEPS="$P" \
          -DCMAKE_INSTALL_PREFIX="$P" "$@" \
      && ninja -C "$P/build/$n" -j"$JOBS" install; } > "$P/log/$n.log" 2>&1 \
        || { grep -m20 -E "error|Error|FAILED" "$P/log/$n.log"; echo "deps.sh: FAIL $n ($P/log/$n.log)"; exit 1; }
}
build sdl2 "$SDL2_SRC" -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST=OFF
if [[ -n "$GLSLANG_SRC" ]]; then
    build glslang "$GLSLANG_SRC" -DBUILD_SHARED_LIBS=OFF -DENABLE_OPT=OFF -DENABLE_GLSLANG_BINARIES=OFF \
        -DGLSLANG_TESTS=OFF -DBUILD_EXTERNAL=OFF
else
    echo "deps.sh: no glslang source: linking the stand-in, which compiles no shader"
    cp -R "$GLSLANG_HEADERS/glslang" "$P/include/"
    "$P/bin/zig-cc" -O2 -I"$P/include" -c "$ROOT/tools/win/glslang_standin.c" -o "$P/log/standin.o"
    "$P/bin/zig-ar" rcs "$P/lib/libglslang.a" "$P/log/standin.o"
    mkdir -p "$P/lib/cmake/glslang"
    cat > "$P/lib/cmake/glslang/glslangConfig.cmake" <<'C'
get_filename_component(_p "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
foreach(_t glslang glslang-default-resource-limits)
    if(NOT TARGET glslang::${_t})
        add_library(glslang::${_t} STATIC IMPORTED)
        set_target_properties(glslang::${_t} PROPERTIES IMPORTED_LOCATION "${_p}/lib/libglslang.a"
                              INTERFACE_INCLUDE_DIRECTORIES "${_p}/include")
    endif()
endforeach()
set(glslang_VERSION "stand-in")
C
    touch "$P/glslang-standin"
fi
rm -rf "$P/build"
echo "$ID" > "$P/ready"
echo "deps.sh: ready in $P"

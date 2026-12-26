#!/usr/bin/env bash
# export.sh DEST: the tree a fuzz job needs (the toolkit's sources and
# tests/fuzz, as in this working copy), for a test farm. No tools/, no
# handoff notes, nothing of a game's; tools/public/audit.sh must pass on it.
# DEST's out/ and corpus/ are kept (corpus/<harness>/ seeds the next round).
set -eu
SRC=$(cd "$(dirname "$0")/../.." && pwd)
DEST=$1
mkdir -p "$DEST"
# The farm puts each job's results in DEST/work/: kept beside the tree, not sent again.
if [ -d "$DEST/work" ]; then
    mkdir -p "$SRC/build/fuzzresults"
    cp -a "$DEST"/work/*/. "$SRC/build/fuzzresults/" 2>/dev/null || true
    rm -rf "$DEST/work"
fi
# The runtime's CMake files add some tests/ folders of their own: those come too,
# without any data/ folder (recordings made in a game stay home).
TINC=()
for d in $(grep -rho 'tests/[a-z_0-9]\+' "$SRC"/src/*/CMakeLists.txt "$SRC/CMakeLists.txt" | sort -u); do
    TINC+=(--include="/$d/" --include="/$d/**")
done
rsync -a --delete --exclude='/tests/*/data/' "${TINC[@]}" --exclude=/out/ --exclude=/corpus/ --exclude=/crashes_in/ --exclude=/build/ --exclude=.t7-needs \
    --include=/src/ --include=/src/** --include=/include/ --include=/include/** \
    --include=/cmake/ --include=/cmake/** --include=/third_party/ --include=/third_party/** \
    --include=/templates/ --include=/templates/** --include=/tests/ --include=/tests/fuzz/ \
    --include=/tests/fuzz/** --include=/CMakeLists.txt --include=/LICENSE --include=/LICENSES/ \
    --include=/LICENSES/** --include=/NOTICE --exclude='*' "$SRC/" "$DEST/"
printf 'cmd clang-20\ncmd cmake\ncmd python3\npath /usr/lib/llvm-20/lib/clang/20/lib/linux/libclang_rt.fuzzer-x86_64.a\n' > "$DEST/.t7-needs"
bash "$SRC/tools/public/audit.sh" "$DEST"
echo "exported to $DEST"

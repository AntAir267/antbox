#!/usr/bin/env bash
# replay.sh HARNESS DIR...: every file under DIR run once through HARNESS (a
# libFuzzer or replay build); fails on the first input that crashes or trips
# a sanitizer. The regression replays (ctest, tests/fuzz/run.sh replay).
set -u
bin=$1; shift
fail=0; n=0
while IFS= read -r -d '' f; do
    n=$((n + 1))
    if ! "$bin" "$f" >/dev/null 2>"${TMPDIR:-/tmp}/replay.$$.log"; then
        echo "FAIL $(basename "$bin") $f"; tail -25 "${TMPDIR:-/tmp}/replay.$$.log"; fail=1
    fi
done < <(find "$@" -type f ! -name '*.txt' ! -name '*.md' -print0 | sort -z)
rm -f "${TMPDIR:-/tmp}/replay.$$.log"
echo "replay $(basename "$bin"): $n input(s), $([ $fail = 0 ] && echo ok || echo FAILED)"
exit $fail

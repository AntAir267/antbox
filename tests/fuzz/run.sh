#!/usr/bin/env bash
# run.sh: build and run the tests/fuzz harnesses (the farm and cloud jobs
# run this from the root of an exported tree; see ANTBOX.md "Fuzzing").
#
#   run.sh build [libfuzzer|replay] [runtime]   build/fuzz-ENGINE[-rt]
#   run.sh smoke SECS                           each harness SECS s, one process
#   run.sh long SECS                            this shard's harnesses (CI_SHARD=k/N),
#                                               SECS s each, -fork=nproc
#   run.sh replay                               the regress/ inputs, replay builds
#   run.sh merge                                corpus/<h>/ <- minimised union of
#                                               the corpora named in MERGE_FROM
# Results land in out/: corpus/<h>/, crashes/<h>/, logs/<h>.log, stats.txt.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
FZ=$ROOT/tests/fuzz
OUT=$ROOT/out
CC=${CC:-$(command -v clang-20 || command -v clang)}
CXX=${CXX:-$(command -v clang++-20 || command -v clang++)}
JOBS=${FUZZ_JOBS:-$(nproc)}   # FUZZ_JOBS: fewer on a PC with a small job memory cap
HARNESSES="fuzz_xbe_load fuzz_xdvdfs fuzz_tex fuzz_vsh fuzz_combiners fuzz_adpcm fuzz_dsp56k fuzz_apu_gp fuzz_save_import fuzz_cfg fuzz_path"
RT_HARNESSES="fuzz_pb"

maxlen() {
    case $1 in
        fuzz_xdvdfs|fuzz_save_import) echo 262144 ;;
        fuzz_pb|fuzz_apu_gp|fuzz_tex) echo 131072 ;;
        *) echo 65536 ;;
    esac
}

build() {
    local engine=${1:-libfuzzer} rt=${2:-} dir
    dir=$ROOT/build/fuzz-$engine${rt:+-rt}
    cmake -S "$FZ" -B "$dir" -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
        -DFUZZ_ENGINE="$engine" ${rt:+-DFUZZ_RUNTIME=ON} -DCMAKE_BUILD_TYPE=RelWithDebInfo >"$OUT/logs/cmake-$engine${rt:+-rt}.log" 2>&1 \
        || { tail -40 "$OUT/logs/cmake-$engine${rt:+-rt}.log"; return 1; }
    # -k: one harness that does not build leaves the others to run
    local tgt=()
    [ -n "$rt" ] && tgt=(--target $RT_HARNESSES)
    if ! cmake --build "$dir" -j "$JOBS" "${tgt[@]}" -- -k >"$OUT/logs/build-$engine${rt:+-rt}.log" 2>&1; then
        grep -E "error|undefined reference" "$OUT/logs/build-$engine${rt:+-rt}.log" | head -60
        echo "build of $dir had errors (built: $(cd "$dir" && ls fuzz_* 2>/dev/null | tr '\n' ' '))"
        [ -n "$rt" ] && return 1
        return 0
    fi
    echo "built $dir"
}

# Per-input time limit. fuzz_pb: a jump loop runs to the scanner's
# 1M-word limit, each word possibly a draw that builds a fixed-function
# program; under ASan that is ~20-60 s and bounded, not a hang (a real GPU
# would spin on the loop for ever).
tmo() { case $1 in fuzz_pb) echo 120 ;; *) echo 20 ;; esac; }

bin_of() {
    case " $RT_HARNESSES " in *" $1 "*) echo "$ROOT/build/fuzz-libfuzzer-rt/$1" ;; *) echo "$ROOT/build/fuzz-libfuzzer/$1" ;; esac
}

seeds() { python3 "$FZ/make_seeds.py" "$OUT/seeds" >/dev/null; }

# fuzz H SECS FORK: one harness; new inputs into out/corpus/H, crashes into out/crashes/H.
fuzz() {
    local h=$1 secs=$2 fork=$3 bin
    bin=$(bin_of "$h")
    [ -x "$bin" ] || { echo "$h: not built"; return 0; }
    mkdir -p "$OUT/corpus/$h" "$OUT/crashes/$h"
    local extra=()
    [ -d "$ROOT/corpus/$h" ] && extra+=("$ROOT/corpus/$h")
    [ -d "$FZ/regress/$h" ] && extra+=("$FZ/regress/$h")
    local forkargs=()
    [ "$fork" -gt 1 ] && forkargs=(-fork="$fork" -ignore_crashes=1 -ignore_timeouts=1 -ignore_ooms=1)
    ( cd "$OUT/crashes/$h" && \
      ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1:handle_abort=1 \
      UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
      timeout -k 30 $((secs + 240)) "$bin" "${forkargs[@]}" -max_total_time="$secs" -timeout="$(tmo "$h")" -rss_limit_mb=2560 \
        -max_len="$(maxlen "$h")" -print_final_stats=1 -artifact_prefix="$OUT/crashes/$h/" \
        "$OUT/corpus/$h" "$OUT/seeds/$h" "${extra[@]}" ) >"$OUT/logs/$h.log" 2>&1
    local execs
    execs=$(grep -oE '^#[0-9]+' "$OUT/logs/$h.log" | tail -1 | tr -d '#')
    [ -z "$execs" ] && execs=$(grep -oE 'stat::number_of_executed_units: *[0-9]+' "$OUT/logs/$h.log" | awk '{s+=$2} END {print s+0}')
    echo "$h secs=$secs fork=$fork execs=${execs:-0} crashes=$(ls "$OUT/crashes/$h" | grep -cE '^(crash|leak|timeout|oom)-') corpus=$(ls "$OUT/corpus/$h" | wc -l)" \
        | tee -a "$OUT/stats.txt"
}

mode=${1:-smoke}; shift || true
mkdir -p "$OUT/logs"
case $mode in
    build) build "$@" ;;
    smoke)
        secs=${1:-60}
        build libfuzzer || exit 1
        build libfuzzer runtime || echo "runtime build failed: fuzz_pb skipped"
        seeds
        for h in $HARNESSES $RT_HARNESSES; do fuzz "$h" "$secs" 1; done ;;
    long)
        secs=${1:-3600}
        build libfuzzer || exit 1
        build libfuzzer runtime || echo "runtime build failed: fuzz_pb skipped"
        seeds
        k=0; n=1
        if [ -n "${CI_SHARD:-}" ]; then k=${CI_SHARD%/*}; n=${CI_SHARD#*/}; fi
        i=0
        for h in ${ONLY:-$HARNESSES $RT_HARNESSES}; do
            [ $((i % n)) = "$k" ] && fuzz "$h" "$secs" "$JOBS"
            i=$((i + 1))
        done ;;
    replay)
        build replay || exit 1
        fail=0
        if [ -d "$FZ/regress/fuzz_pb" ] && [ -z "${NO_RUNTIME:-}" ]; then
            build replay runtime || fail=1
        fi
        for d in "$FZ"/regress/*/; do
            h=$(basename "$d")
            b=$ROOT/build/fuzz-replay/$h
            case " $RT_HARNESSES " in *" $h "*) b=$ROOT/build/fuzz-replay-rt/$h ;; esac
            [ -x "$b" ] || { echo "replay: $h not built"; [ -n "${NO_RUNTIME:-}" ] || fail=1; continue; }
            "$FZ/replay.sh" "$b" "$d" || fail=1
        done
        exit $fail ;;
    merge)
        build libfuzzer || exit 1
        for h in ${ONLY:-$HARNESSES $RT_HARNESSES}; do
            srcs=()
            for m in ${MERGE_FROM:-}; do [ -d "$m/$h" ] && srcs+=("$m/$h"); done
            [ ${#srcs[@]} = 0 ] && continue
            mkdir -p "$OUT/corpus/$h"
            "$(bin_of "$h")" -merge=1 -max_len="$(maxlen "$h")" "$OUT/corpus/$h" "${srcs[@]}" \
                >"$OUT/logs/merge-$h.log" 2>&1
            echo "$h merged: $(ls "$OUT/corpus/$h" | wc -l) inputs"
        done ;;
    stacks)
        # stacks H N SECS: N single-process runs of harness H (different
        # seeds, in parallel), each stopping at its first crash with the whole
        # stack: for a harness whose crashes depend on state earlier inputs
        # left (fuzz_pb), where a crash file alone does not replay.
        h=$1; n=${2:-8}; secs=${3:-300}
        build libfuzzer || exit 1
        case " $RT_HARNESSES " in *" $h "*) build libfuzzer runtime || exit 1 ;; esac
        seeds
        mkdir -p "$OUT/stacks/$h"
        for i in $(seq 1 "$n"); do
            ( cd "$OUT/stacks/$h" && ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 \
              UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 timeout -k 30 $((secs + 120)) \
              "$(bin_of "$h")" -seed="$i" -max_total_time="$secs" -timeout="$(tmo "$h")" -rss_limit_mb=2560 \
              -max_len="$(maxlen "$h")" -artifact_prefix="$OUT/stacks/$h/run$i-" \
              "$OUT/seeds/$h" ${CORPUS:+"$ROOT/corpus/$h"} >"$OUT/stacks/$h/run$i.log" 2>&1 ) &
            [ $((i % JOBS)) = 0 ] && wait
        done
        wait
        for l in "$OUT/stacks/$h"/run*.log; do
            k=$(grep -E '^ *#[0-9]+ ' "$l" | grep -E '/src/' | head -3 | sed -E 's/.* in ([^ ]+) [^ ]*\/([^/: ]+):([0-9]+).*/\1@\2:\3/' | tr '\n' ' ')
            echo "$(basename "$l") $(grep -oE 'ERROR: [A-Za-z]+: [a-z-]+|runtime error: [^:]*' "$l" | head -1) $k"
        done | tee "$OUT/stacks/$h/summary.txt" ;;
    triage)
        # crashes_in/<h>/<files> (a round's crashes, copied in): each run once
        # for its stack, grouped by the top three frames in AntBox's own code
        # (the stack hash), one per group shrunk with -minimize_crash into
        # out/triage/<h>/<hash>/{min,stack.txt,count}.
        build libfuzzer || exit 1
        build libfuzzer runtime || true
        secs=${1:-60}
        for d in "$ROOT"/crashes_in/*/; do
            h=$(basename "$d"); bin=$(bin_of "$h")
            [ -x "$bin" ] || continue
            for f in "$d"*; do
                [ -f "$f" ] || continue
                log=$(ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
                      timeout 120 "$bin" -timeout=30 -rss_limit_mb=2560 "$f" 2>&1)
                key=$(printf '%s\n' "$log" | grep -E '^ *#[0-9]+ ' | grep -E '/(src|tests/fuzz)/' \
                      | grep -v 'LLVMFuzzerTestOneInput' | head -3 | sed -E 's/.* in ([^ ]+) [^ ]*\/([^/: ]+):([0-9]+).*/\1@\2:\3/' | tr '\n' ' ')
                kind=$(printf '%s\n' "$log" | grep -oE 'ERROR: [A-Za-z]+: [a-z-]+|runtime error: [^:]*|ERROR: libFuzzer: [a-z-]+' | head -1)
                [ -z "$key$kind" ] && { echo "$h $(basename "$f"): no crash on replay"; continue; }
                hash=$(printf '%s|%s' "$kind" "$key" | sha1sum | cut -c1-10)
                g="$OUT/triage/$h/$hash"; mkdir -p "$g"
                if [ ! -f "$g/stack.txt" ]; then
                    printf '%s\n%s\n\n%s\n' "$kind" "$key" "$(printf '%s\n' "$log" | grep -E 'ERROR|runtime error|^ *#[0-9]+ |SUMMARY' | head -30)" > "$g/stack.txt"
                    cp "$f" "$g/first"
                    ( cd "$g" && ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 \
                      "$bin" -minimize_crash=1 -max_total_time="$secs" -timeout=30 -exact_artifact_path="$g/min" "$f" >"$g/minimize.log" 2>&1 )
                    [ -f "$g/min" ] || cp "$f" "$g/min"
                fi
                echo $(( $(cat "$g/count" 2>/dev/null || echo 0) + 1 )) > "$g/count"
            done
        done
        for g in "$OUT"/triage/*/*/; do echo "$(basename "$(dirname "$g")") $(basename "$g") x$(cat "$g/count") $(head -2 "$g/stack.txt" | tr '\n' ' ') min=$(stat -c %s "$g/min")B"; done | tee "$OUT/triage.txt" ;;
    *) echo "run.sh build|smoke|long|replay|merge|triage"; exit 2 ;;
esac

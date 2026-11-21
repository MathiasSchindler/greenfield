#!/bin/sh
set -eu
if [ "$#" -lt 2 ] || [ "$#" -gt 3 ] || { [ "$#" -eq 3 ] && [ "$3" != --quick ]; }; then
    printf 'usage: sh src/tools/scenarios_run.sh PROGRAM NEW_RESULTS_DIRECTORY [--quick]\n' >&2
    exit 2
fi
case "$(uname -s):$(uname -m)" in
    Darwin:arm64) ;;
    *) printf 'Scenario execution currently requires native macOS ARM64.\n' >&2; exit 2 ;;
esac
program=$1
output=$2
: "${TIMEOUT:=timeout}"
: "${TEST_TIMEOUT:=120}"
if [ ! -x "$program" ] || [ -e "$output" ]; then
    printf 'Need an executable benchmark and a new results directory.\n' >&2
    exit 2
fi
if [ "${RT_DIAG_FILE+x}" = x ] || [ "${RT_DIAG_EVENTS+x}" = x ]; then
    printf 'Collect diagnostics separately, not in the performance runner.\n' >&2
    exit 2
fi
command -v "$TIMEOUT" >/dev/null
quick=false
rounds=3
repeats=5
if [ "$#" -eq 3 ]; then quick=true; rounds=1; repeats=2; fi
logical=$(sysctl -n hw.logicalcpu)
if $quick; then
    defaults='1 4'
else
    defaults='1 2 4 8'
    if [ "$logical" -ge 12 ]; then defaults="$defaults 12"; fi
    if [ "$logical" -ge 16 ]; then defaults="$defaults 16"; fi
    case " $defaults " in *" $logical "*) ;; *) defaults="$defaults $logical" ;; esac
fi
widths=${BENCH_WORKERS:-$defaults}
seen=' '
for width in $widths; do
    case "$width" in
        [1-9]|[1-9][0-9]|[12][0-9][0-9]) ;;
        *) printf 'Invalid BENCH_WORKERS.\n' >&2; exit 2 ;;
    esac
    if [ "$width" -gt 256 ]; then
        printf 'BENCH_WORKERS must be in 1..256.\n' >&2; exit 2
    fi
    case "$seen" in *" $width "*) printf 'Duplicate BENCH_WORKERS.\n' >&2; exit 2 ;; esac
    seen="$seen$width "
done
if [ "$seen" = ' ' ]; then
    printf 'BENCH_WORKERS must contain at least one width.\n' >&2
    exit 2
fi
mkdir -p "$(dirname "$output")"
mkdir "$output"
"$TIMEOUT" 10 "$program" --describe > "$output/build.txt"
if ! grep -Eq '^# scenarios schema=1 profile=release(-lto(-O[sz])?)? compiler=' "$output/build.txt"; then
    printf 'Performance collection requires an uninstrumented release build.\n' >&2
    exit 2
fi
{
    date -u
    sw_vers
    uname -mrs
    sysctl hw.model hw.logicalcpu hw.memsize
    uptime
    pmset -g custom
    printf 'Workers: %s\nRounds: %s\nSamples/process: %s\n' "$widths" "$rounds" "$repeats"
    printf 'Per-process timeout: %s seconds; no affinity/QoS changes.\n' "$TEST_TIMEOUT"
    printf 'Requested width does not identify performance/efficiency core placement.\n'
    printf 'Invocation: %s %s %s\n' "$0" "$program" "$output"
} > "$output/environment.txt"
shasum -a 256 "$program" > "$output/binary-sha256.txt"
shasum -a 256 src/tools/bench_scenarios.c src/tools/bench.h src/tools/bench_work.h \
    src/tools/scenarios_run.sh src/tools/scenarios_report.awk src/shared/*.c src/shared/*.h \
    src/shared/arch_macos.S src/linker/lto.sh Makefile > "$output/source-sha256.txt"
printf 'round,family,workers\n' > "$output/run-order.csv"
round=1
while [ "$round" -le "$rounds" ]; do
    directory=$output/round-$round
    mkdir "$directory"
    case "$round" in
        1) families='pipeline scheduling allocation' ;;
        2) families='allocation scheduling pipeline' ;;
        3) families='scheduling pipeline allocation' ;;
    esac
    order=$widths
    if [ "$round" -eq 2 ]; then
        order=
        for width in $widths; do order="$width $order"; done
    fi
    for width in $order; do
        for family in $families; do
            printf 'Round %s: %s, WORKERS=%s\n' "$round" "$family" "$width" >&2
            printf '%s,%s,%s\n' "$round" "$family" "$width" >> "$output/run-order.csv"
            name=$directory/$family-w$width
            if $quick; then set -- "$family" --quick; else set -- "$family"; fi
            if WORKERS=$width "$TIMEOUT" "$TEST_TIMEOUT" "$program" "$@" > "$name.csv" 2> "$name.log"; then
                :
            else
                status=$?
                printf 'FAIL: %s exited %s; see %s.log\n' "$family" "$status" "$name" >&2
                exit "$status"
            fi
            if grep -Fq 'stream window reduced' "$name.log"; then
                printf 'FAIL: stream window reduced; see %s.log\n' "$name" >&2
                exit 1
            fi
            awk -F, -v width="$width" '
                /^#/ || /^family,/ {next}
                $4 != width {exit 1}
            ' "$name.csv"
        done
    done
    round=$((round + 1))
done
summary=$output/summary.csv
if ! awk -v repeats="$repeats" -f src/tools/scenarios_report.awk "$output"/round-*/*.csv > "$summary.tmp"; then
    rm -f "$summary.tmp"
    printf 'FAIL: invalid scenario results; no summary published.\n' >&2
    exit 1
fi
{ head -n 1 "$summary.tmp"; tail -n +2 "$summary.tmp" | LC_ALL=C sort; } > "$summary"
rm -f "$summary.tmp"
shasum -a 256 -c "$output/binary-sha256.txt"
shasum -a 256 -c "$output/source-sha256.txt"
printf 'complete\n' > "$output/complete"
printf 'PASS: scenario matrices, accounting, checksums and per-process summaries\n'

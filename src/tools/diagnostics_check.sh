#!/bin/sh
set -eu
build=$1
report=$2
: "${TIMEOUT:=timeout}"
tmp=$(mktemp -d "$build/diagnostics-check.XXXXXX")
trap 'rm -f "$tmp"/*; rmdir "$tmp"' EXIT HUP INT TERM

for width in 1 4; do
    RT_DIAG_FILE="$tmp/w$width.diag" WORKERS=$width RT_DIAG_EVENTS=4096 \
        "$TIMEOUT" 120 "$build/diagnostics_fixture"
    "$TIMEOUT" 30 "$report" perf "$tmp/w$width.diag" > "$tmp/perf$width.csv"
    awk -F, -v width="$width" '
        /^#/ || /^kind,/ {next}
        NF != 13 {exit 1}
        $1=="counter" && $4=="arena_alloc" {if ($6!=129 || $9!=1041) exit 1; arena++}
        $1=="counter" && $4=="pool_alloc" {if ($6!=1 || $9!=32) exit 1; pool++}
        $1=="counter" && $4=="heap_alloc" {if ($6!=2 || $9!=300017) exit 1; heap++}
        $1=="counter" && $4=="heap_free" {if ($6!=2 || $9!=300017) exit 1; freed++}
        $1=="counter" && $4=="parallel_claim" {if (width==4 && ($6!=128 || $9!=128)) exit 1; claim++}
        $1=="scope" && $4=="par_body" {calls+=$6; completed+=$7; units+=$9; workers++}
        $1=="syscall" && $4=="close" {errors+=$10}
        END {if (arena!=1 || pool!=1 || heap!=1 || freed!=1 || claim!=1 ||
                 calls!=128 || completed!=128 || units!=128 || errors!=1 ||
                 (width==4 && workers<2)) exit 1}
    ' "$tmp/perf$width.csv"
    "$TIMEOUT" 30 "$report" strace "$tmp/w$width.diag" > "$tmp/strace$width.csv"
    awk -F, '
        /^#/ || /^syscall,/ {next}
        NF != 15 {exit 1}
        $1=="close" && $8==-9 && $7=="complete" {badfd++}
        $7=="pending" && ($6!="NA" || $8!="NA") {exit 1}
        END {if (badfd!=1) exit 1}
    ' "$tmp/strace$width.csv"
done

RT_DIAG_FILE="$tmp/pending.diag" WORKERS=1 "$TIMEOUT" 120 "$build/diagnostics_fixture" --pending
"$report" profile "$tmp/pending.diag" > "$tmp/pending.csv"
awk -F, '$4=="stream_sink" && $6==1 && $7==0 && $8==1 {found=1} END {exit !found}' "$tmp/pending.csv"
for capacity in 0 1; do
    RT_DIAG_FILE="$tmp/cap$capacity.diag" RT_DIAG_EVENTS=$capacity WORKERS=4 \
        "$TIMEOUT" 120 "$build/diagnostics_fixture" 2> "$tmp/cap$capacity.log"
    "$report" perf "$tmp/cap$capacity.diag" > "$tmp/cap$capacity.csv" 2> "$tmp/report$capacity.log"
    awk -F, '$1=="counter" && $4=="arena_alloc" {if ($6!=129 || $9!=1041) exit 1; found=1} END {exit !found}' "$tmp/cap$capacity.csv"
done
grep -Fq 'events dropped' "$tmp/cap1.log"
grep -Fq 'summary counts remain complete' "$tmp/report1.log"

expect_failure() {
    expected=$1
    diagnostic=$2
    shift 2
    status=0
    "$TIMEOUT" 30 "$@" > "$tmp/failure.out" 2> "$tmp/failure.log" || status=$?
    if [ "$status" -ne "$expected" ] || ! grep -Fq "$diagnostic" "$tmp/failure.log"; then
        cat "$tmp/failure.log" >&2
        printf 'FAIL: expected %s and diagnostic %s, got %s\n' "$expected" "$diagnostic" "$status" >&2
        exit 1
    fi
}
expect_failure 1 'event recording was disabled' "$report" strace "$tmp/cap0.diag"
shasum -a 256 "$tmp/w1.diag" > "$tmp/exclusive.sha256"
expect_failure 1 'diagnostic exclusive open' env RT_DIAG_FILE="$tmp/w1.diag" WORKERS=1 "$build/diagnostics_fixture"
shasum -a 256 -c "$tmp/exclusive.sha256"
expect_failure 1 'invalid RT_DIAG_EVENTS' env RT_DIAG_FILE="$tmp/invalid.diag" RT_DIAG_EVENTS=bad "$build/diagnostics_fixture"
dd if="$tmp/w1.diag" of="$tmp/truncated.diag" bs=1 count=36 2>/dev/null
expect_failure 1 'incomplete diagnostic file' "$report" profile "$tmp/truncated.diag"
cp "$tmp/w1.diag" "$tmp/version.diag"
printf '\002\000\000\000' | dd of="$tmp/version.diag" bs=1 seek=8 conv=notrunc 2>/dev/null
expect_failure 1 'incomplete diagnostic file' "$report" perf "$tmp/version.diag"
cp "$tmp/w1.diag" "$tmp/trailing.diag"
printf x >> "$tmp/trailing.diag"
expect_failure 1 'incomplete diagnostic file' "$report" strace "$tmp/trailing.diag"
status=0
RT_DIAG_FILE="$tmp/status.diag" WORKERS=1 "$TIMEOUT" 120 "$build/diagnostics_fixture" --failure || status=$?
test "$status" -eq 7
"$report" perf "$tmp/status.diag" > "$tmp/status.csv"
grep -Fq 'status=7' "$tmp/status.csv"
RT_DIAG_FILE="$tmp/recovery.diag" RT_DIAG_EVENTS=0 WORKERS=4 \
    "$TIMEOUT" 120 "$build/runtime_check" 8 64 > "$tmp/recovery.log"
"$report" profile "$tmp/recovery.diag" > "$tmp/recovery.csv"
awk -F, '$4=="stream_map" {errors+=$10} END {exit !(errors>0)}' "$tmp/recovery.csv"
printf 'PASS: diagnostics counts, helpers, syscall errors, pending/drop accounting, recovery, exclusive output and invalid files\n'

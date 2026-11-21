#!/bin/sh
set -eu
program=$1
: "${TIMEOUT:=timeout}"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/scenarios-check.XXXXXX")
trap 'find "$tmp" -type f -exec rm -f {} +; find "$tmp" -depth -type d -exec rmdir {} \;' EXIT HUP INT TERM
for width in 1 4; do
    for family in pipeline scheduling allocation; do
        WORKERS=$width "$TIMEOUT" 120 "$program" "$family" --quick > "$tmp/$family-w$width.csv"
    done
done
awk -v repeats=2 -f src/tools/scenarios_report.awk "$tmp"/*.csv > "$tmp/summary"
awk -F, '
    NR==1 {if (NF!=23) exit 1; next}
    NF!=23 || $14!=1 || $15!=2 {exit 1}
    END {if (NR!=43) exit 1}
' "$tmp/summary"
awk -F, 'BEGIN {OFS=","} /^pipeline,/ {$16=($3==0 ? 10 : 30)} {print}' \
    "$tmp/pipeline-w1.csv" > "$tmp/process-a.csv"
awk -F, 'BEGIN {OFS=","} /^pipeline,/ {$16=($3==0 ? 100 : 300)} {print}' \
    "$tmp/pipeline-w1.csv" > "$tmp/process-b.csv"
awk -v repeats=2 -f src/tools/scenarios_report.awk "$tmp/process-a.csv" "$tmp/process-b.csv" \
    > "$tmp/process-summary"
awk -F, 'NR>1 && ($14!=2 || $15!=4 || $16!=110 || $17!=20 || $18!=200) {exit 1}
    END {if (NR!=13) exit 1}' "$tmp/process-summary"

expect_failure() {
    diagnostic=$1
    shift
    status=0
    "$@" > "$tmp/failure.out" 2> "$tmp/failure.log" || status=$?
    if [ "$status" -eq 0 ] || ! grep -Fq "$diagnostic" "$tmp/failure.log"; then
        cat "$tmp/failure.log" >&2
        printf 'FAIL: expected rejection: %s\n' "$diagnostic" >&2
        exit 1
    fi
}
expect_failure 'unknown scenario family' "$TIMEOUT" 10 "$program" invalid
expect_failure 'usage: bench_scenarios' "$TIMEOUT" 10 "$program" pipeline --invalid
awk 'NR!=5' "$tmp/pipeline-w1.csv" > "$tmp/missing.csv"
expect_failure 'missing repeats' awk -v repeats=2 -f src/tools/scenarios_report.awk "$tmp/missing.csv"
awk -F, 'BEGIN {OFS=","} /^pipeline,copy,/ {$17=0} {print}' \
    "$tmp/pipeline-w1.csv" > "$tmp/bad-copy.csv"
expect_failure 'invalid pipeline accounting' awk -v repeats=2 -f src/tools/scenarios_report.awk "$tmp/bad-copy.csv"
awk -F, 'BEGIN {OFS=","} /^pipeline,borrow,/ {$20="18446744073709551615"} {print}' \
    "$tmp/pipeline-w1.csv" > "$tmp/bad-checksum.csv"
expect_failure 'checksum differs' awk -v repeats=2 -f src/tools/scenarios_report.awk "$tmp/bad-checksum.csv"
mkdir "$tmp/existing"
expect_failure 'new results directory' sh src/tools/scenarios_run.sh "$program" "$tmp/existing" --quick
expect_failure 'Collect diagnostics separately' env RT_DIAG_FILE=unused \
    sh src/tools/scenarios_run.sh "$program" "$tmp/diagnostics" --quick
expect_failure 'Duplicate BENCH_WORKERS' env BENCH_WORKERS='1 1' \
    sh src/tools/scenarios_run.sh "$program" "$tmp/duplicate" --quick
expect_failure 'BENCH_WORKERS must contain at least one width' env BENCH_WORKERS=' ' \
    sh src/tools/scenarios_run.sh "$program" "$tmp/empty-widths" --quick
printf '%s\n' '#!/bin/sh' \
    'if [ "$1" = --describe ]; then' \
    '  printf "%s\n" "# scenarios schema=1 profile=release compiler=warning-test"' \
    'else' \
    '  printf "%s\n" "warning: stream window reduced after item reservation failure" >&2' \
    'fi' > "$tmp/reduced-window"
chmod +x "$tmp/reduced-window"
expect_failure 'FAIL: stream window reduced' env BENCH_WORKERS=1 \
    sh src/tools/scenarios_run.sh "$tmp/reduced-window" "$tmp/reduced" --quick
if [ -e "$tmp/reduced/complete" ] || [ -e "$tmp/reduced/summary.csv" ]; then
    printf 'FAIL: reduced-window results were published.\n' >&2
    exit 1
fi
printf 'PASS: scenario matrices, copy/borrow equivalence, cleanup, worker-independent checksums and report rejection\n'

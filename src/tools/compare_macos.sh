#!/bin/sh
set -eu
if [ "$#" -lt 1 ] || [ "$#" -gt 2 ] ||
   { [ "$#" -eq 2 ] && [ "$2" != --quick ]; }; then
    printf 'usage: sh src/tools/compare_macos.sh OUTPUT_DIRECTORY [--quick]\n' >&2
    exit 2
fi
case "$(uname -s):$(uname -m)" in
    Darwin:arm64) ;;
    *) printf 'Comparison requires native macOS ARM64.\n' >&2; exit 2 ;;
esac
output=$1
build=build/macos/aarch64/release
: "${TIMEOUT:=timeout}"
: "${TEST_TIMEOUT:=120}"
: "${LTO_BUILD:=}"
command -v "$TIMEOUT" >/dev/null
if [ -n "$LTO_BUILD" ]; then
    for tool in bench_memory bench_parallel bench_stream bench_primitives; do
        if [ ! -x "$LTO_BUILD/$tool" ]; then
            printf 'Missing LTO benchmark: %s; build with make LTO=1 all first.\n' "$LTO_BUILD/$tool" >&2
            exit 2
        fi
    done
fi
if [ -e "$output" ]; then
    printf 'Refusing to overwrite existing results: %s\n' "$output" >&2
    exit 2
fi
mkdir -p "$output"
rounds=3
repeats=5
if [ "$#" -eq 2 ]; then
    rounds=1
    repeats=2
    set -- --quick
else
    set --
fi
{
    date -u
    sw_vers
    uname -mrs
    sysctl hw.model hw.ncpu hw.perflevel0.physicalcpu hw.perflevel1.physicalcpu
    "${CC:-clang}" --version
    uptime
    pmset -g custom
    printf 'Three rounds normally; one for --quick. Five samples/process normally; two for --quick.\n'
    printf 'Per-process timeout: %s seconds. No affinity/QoS changes.\n' "$TEST_TIMEOUT"
    printf 'Native/hosted build: %s\nLTO build: %s\n' "$build" "${LTO_BUILD:-disabled}"
} > "$output/environment.txt"
shasum -a 256 "$build/bench_memory" "$build/bench_parallel" \
    "$build/bench_stream" "$build/bench_hosted" "$build/bench_primitives" \
    "$build/bench_primitives_hosted" > "$output/binary-sha256.txt"
wc -c "$build/bench_memory" "$build/bench_parallel" \
    "$build/bench_stream" "$build/bench_hosted" "$build/bench_primitives" \
    "$build/bench_primitives_hosted" > "$output/binary-sizes.txt"
if [ -n "$LTO_BUILD" ]; then
    shasum -a 256 "$LTO_BUILD/bench_memory" "$LTO_BUILD/bench_parallel" \
        "$LTO_BUILD/bench_stream" "$LTO_BUILD/bench_primitives" >> "$output/binary-sha256.txt"
    wc -c "$LTO_BUILD/bench_memory" "$LTO_BUILD/bench_parallel" \
        "$LTO_BUILD/bench_stream" "$LTO_BUILD/bench_primitives" >> "$output/binary-sizes.txt"
fi
otool -L "$build/bench_hosted" > "$output/hosted-libraries.txt"

run() {
    workers=$1
    name=$2
    shift 2
    printf 'Round %s: %s, WORKERS=%s\n' "$round" "$name" "$workers" >&2
    printf '%s,%s,%s\n' "$round" "$name" "$workers" >> "$output/run-order.csv"
    if WORKERS=$workers "$TIMEOUT" "$TEST_TIMEOUT" "$@" \
        > "$directory/$name.csv" 2> "$directory/$name.log"; then
        :
    else
        status=$?
        printf 'FAIL: %s exited %s; see %s\n' "$name" "$status" "$directory/$name.log" >&2
        exit "$status"
    fi
    if ! awk -F, -v width="$workers" -v repeats="$repeats" '
        /^#/ { next }
        /^case,/ { if (NF != 13) exit 1; header++; next }
        {
            if (NF != 13 || $3 != width || $4 > width ||
                ($4 < 1 && $1 != "executor_start") ||
                $9 !~ /^[0-9]+$/ ||
                ($9 == 0 ? $10 != "NA" : $10 !~ /^[0-9]+$/) ||
                $11 !~ /^[0-9]+$/) exit 1
            key = $1 SUBSEP $5 SUBSEP $6 SUBSEP $7
            if ($2 !~ /^[0-9]+$/ || $2 >= ($1 == "executor_start" ? 1 : repeats) ||
                seen[key SUBSEP $2]++) exit 1
            counts[key]++
            expected[key] = $1 == "executor_start" ? 1 : repeats
            if ($1 == "compute_parallel" && $6 == 64 && $4 != width) exit 1
            rows++
        }
        END {
            if (header != 1 || !rows) exit 1
            for (key in counts) if (counts[key] != expected[key]) exit 1
        }
    ' "$directory/$name.csv"; then
        printf 'FAIL: invalid CSV matrix, repeats or worker participation: %s\n' "$directory/$name.csv" >&2
        exit 1
    fi
}

run_variants() {
    mode=$1
    width=$2
    shift 2
    for variant in $order; do
        case "$variant" in
            native) program=$build/bench_$mode ;;
            lto) program=$LTO_BUILD/bench_$mode ;;
            hosted)
                if [ "$mode" = primitives ]; then program=$build/bench_primitives_hosted
                else program=$build/bench_hosted; fi ;;
        esac
        case "$mode" in
            memory|primitives) name=$variant-$mode ;;
            *) name=$variant-$mode-$width ;;
        esac
        if [ "$variant" = hosted ] && [ "$mode" != primitives ]; then
            run "$width" "$name" "$program" "$mode" "$@"
            if [ "$mode" = parallel ]; then
                run "$width" "hosted-static-$width" "$program" parallel-static "$@"
            fi
        else
            run "$width" "$name" "$program" "$@"
        fi
    done
}

for round in 1 2 3; do
    if [ "$round" -gt "$rounds" ]; then break; fi
    directory=$output/round-$round
    mkdir "$directory"
    if [ -n "$LTO_BUILD" ]; then
        case "$round" in
            1) order='native lto hosted' ;;
            2) order='lto hosted native' ;;
            3) order='hosted native lto' ;;
        esac
    elif [ "$round" -eq 2 ]; then order='hosted native'
    else order='native hosted'; fi
    run_variants memory 1 "$@"
    run_variants primitives 1 "$@"
    for workers in 1 2 4 8; do
        run_variants parallel "$workers" "$@"
        run_variants stream "$workers" "$@"
    done
done
awk -F, '
    /^#/ || /^case,/ { next }
    $1 ~ /^arena_/ || $1 == "clock_reads" || $1 == "executor_start" { next }
    {
        name = $1
        if (name == "malloc_mixed_reuse_alloc") name = "heap_mixed_reuse_alloc"
        if (name == "malloc_mixed_free") name = "heap_mixed_free"
        if (name == "malloc_32_reuse_alloc") name = "pool_reuse_alloc"
        if (name == "malloc_32_free") name = "pool_free"
        key = name SUBSEP $5 SUBSEP $7 SUBSEP $8
        value = "checksum:" $11
        if (key in sums && sums[key] != value) exit 1
        sums[key] = value
    }
' "$output"/round-*/*.csv
shasum -a 256 -c "$output/binary-sha256.txt"
printf 'PASS: comparison processes, CSV shapes, repeats, widths, participation, checksums and binary hashes\n'

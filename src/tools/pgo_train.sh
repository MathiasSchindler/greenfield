#!/bin/sh
set -eu
if [ "$#" -ne 2 ]; then
    printf 'usage: pgo_train.sh GENERATE_BUILD NEW_PROFILE_DIRECTORY\n' >&2
    exit 2
fi
build=$1
output=$2
: "${TIMEOUT:=timeout}"
: "${TEST_TIMEOUT:=120}"
: "${LLVM_PROFDATA:=llvm-profdata}"
if [ -e "$output" ]; then
    printf 'Refusing to overwrite PGO profiles: %s\n' "$output" >&2
    exit 2
fi
mkdir -p "$output"
{
    date -u
    uname -smrv
    "$LLVM_PROFDATA" --version
    printf 'Quick workloads at widths 1/4/8; full workloads and width 2 held out.\n'
} > "$output/training.txt"
shasum -a 256 src/shared/*.c src/shared/*.h src/tools/*.c src/tools/*.h \
    src/linker/lto.sh Makefile > "$output/source-sha256.txt"
shasum -a 256 "$build/runtime_check" "$build/bench_memory" "$build/bench_parallel" \
    "$build/bench_stream" "$build/bench_primitives" > "$output/binary-sha256.txt"
for tool in runtime_check bench_memory bench_parallel bench_stream bench_primitives; do
    case "$tool" in
        bench_memory|bench_primitives) widths=1 ;;
        *) widths='1 4 8' ;;
    esac
    for width in $widths; do
        if [ "$tool" = runtime_check ]; then set -- 256 512; else set -- --quick; fi
        printf 'Training %s, WORKERS=%s\n' "$tool" "$width"
        WORKERS=$width RT_PROFILE_FILE="$output/$tool-w$width.profraw" \
            "$TIMEOUT" "$TEST_TIMEOUT" "$build/$tool" "$@" \
            > "$output/$tool-w$width.csv" 2> "$output/$tool-w$width.log"
    done
    "$LLVM_PROFDATA" merge --failure-mode=any --num-threads=2 \
        -o "$output/$tool.profdata" "$output/$tool"-w*.profraw
    "$LLVM_PROFDATA" show "$output/$tool.profdata" > "$output/$tool-summary.txt"
    grep -Fq 'Instrumentation level: IR' "$output/$tool-summary.txt"
    if grep -Fq 'Maximum function count: 0' "$output/$tool-summary.txt"; then
        printf 'FAIL: empty profile for %s\n' "$tool" >&2
        exit 1
    fi
done
status=0
(unset RT_PROFILE_FILE; WORKERS=1 "$TIMEOUT" 10 "$build/runtime_check" --width 1) \
    > "$output/missing-path.log" 2>&1 || status=$?
if [ "$status" -ne 1 ] || ! grep -Fq 'PGO: set RT_PROFILE_FILE' "$output/missing-path.log"; then
    printf 'FAIL: missing profile path was not rejected\n' >&2
    exit 1
fi
shasum -a 256 "$output/runtime_check-w1.profraw" > "$output/exclusive-sha256.txt"
status=0
WORKERS=1 RT_PROFILE_FILE="$output/runtime_check-w1.profraw" "$TIMEOUT" 10 \
    "$build/runtime_check" --width 1 > "$output/existing-path.log" 2>&1 || status=$?
if [ "$status" -ne 1 ] || ! grep -Fq 'PGO exclusive profile open' "$output/existing-path.log"; then
    printf 'FAIL: existing profile path was not rejected\n' >&2
    exit 1
fi
shasum -a 256 -c "$output/exclusive-sha256.txt"
shasum -a 256 -c "$output/source-sha256.txt"
printf 'complete\n' > "$output/complete"
printf 'PASS: freestanding PGO collection and indexed per-program profiles\n'

#!/bin/sh
set -eu
build=$1
arch=$2
: "${TIMEOUT:=timeout}"
: "${TEST_TIMEOUT:=120}"
case "$(uname -s):$build" in
    Darwin:*macos*) fault=138 ;;
    Linux:*macos*) printf 'Execution requires macOS ARM64.\n' >&2; exit 2 ;;
    Linux:*) fault=139 ;;
    *) printf 'Execution deferred: these ELF binaries require Linux %s.\n' "$arch" >&2; exit 2 ;;
esac
case "$(uname -m):$arch" in
    x86_64:x86_64|aarch64:aarch64|arm64:aarch64) ;;
    *) printf 'Execution requires native %s hardware.\n' "$arch" >&2; exit 2 ;;
esac
command -v "$TIMEOUT" >/dev/null
ulimit -c 0
log=$(mktemp "$build/check.XXXXXX")
trap 'rm -f "$log"' EXIT HUP INT TERM

if [ "$3" = smoke ]; then
    for workers in 1 2; do
        for tool in bench_memory bench_parallel bench_stream bench_primitives; do
            printf 'Running %s, WORKERS=%s\n' "$tool" "$workers" >&2
            WORKERS=$workers "$TIMEOUT" "$TEST_TIMEOUT" "$build/$tool" --quick
        done
    done
    exit 0
fi

for workers in 1 2 4; do
    printf 'Checking WORKERS=%s, jobs=%s, items=%s\n' "$workers" "$3" "$4" >&2
    WORKERS=$workers "$TIMEOUT" "$TEST_TIMEOUT" "$build/runtime_check" "$3" "$4"
done
WORKERS=0 "$TIMEOUT" 10 "$build/runtime_check" --width 1
WORKERS=100000 "$TIMEOUT" 10 "$build/runtime_check" --width 256

expect_failure() {
    expected=$1
    diagnostic=$2
    shift 2
    status=0
    WORKERS=1 "$TIMEOUT" 10 "$build/runtime_check" "$@" >"$log" 2>&1 || status=$?
    if [ "$status" -ne "$expected" ] ||
       { [ -n "$diagnostic" ] && ! grep -Fq "$diagnostic" "$log"; }; then
        printf 'FAIL: %s: expected exit %s, got %s\n' "$*" "$expected" "$status" >&2
        cat "$log" >&2
        exit 1
    fi
}
for test in align-zero align-three align-large; do
    expect_failure 1 'arena_alloc: bad alignment' --fatal "$test"
done
expect_failure 1 'arena_rewind: bad mark' --fatal bad-mark
expect_failure 1 'arena exhausted' --fatal array-overflow
expect_failure 1 'pool_free: invalid handle' --fatal pool-double
for test in heap-size heap-double large-size large-double foreign-large; do
    expect_failure 1 'heap_free: invalid allocation or size' --fatal "$test"
done
for test in resize-same resize-before-copy; do
    expect_failure 1 'heap_resize: invalid allocation or size' --fatal "$test"
done
for test in guard reserved decommitted; do
    expect_failure "$fault" '' --fatal "$test"
done
status=0
WORKERS=invalid "$TIMEOUT" 10 "$build/runtime_check" --width 1 >"$log" 2>&1 || status=$?
if [ "$status" -ne 1 ] || ! grep -Fq 'WORKERS must be an unsigned decimal integer' "$log"; then
    printf 'FAIL: malformed WORKERS was not rejected\n' >&2
    exit 1
fi
printf 'PASS: fatal paths, guard faults and worker limits\n'

#!/bin/sh
set -eu
if [ "$#" -ne 3 ]; then
    printf 'usage: check.sh BUILD OS ARCH\n' >&2
    exit 2
fi
build=$1
case "$(uname -s):$(uname -m):$2:$3" in
    Darwin:arm64:macos:aarch64|Linux:x86_64:linux:x86_64|Linux:aarch64:linux:aarch64) ;;
    *) printf 'Tutorial execution requires native %s/%s hardware.\n' "$2" "$3" >&2; exit 2 ;;
esac
: "${TIMEOUT:=timeout}"
: "${TEST_TIMEOUT:=30}"
command -v "$TIMEOUT" >/dev/null || {
    printf 'Missing timeout tool: %s; set TIMEOUT to its executable path.\n' "$TIMEOUT" >&2
    exit 1
}
log=$(mktemp "$build/tutorial-check.XXXXXX")
trap 'rm -f "$log"' EXIT HUP INT TERM

run() {
    program=$1
    shift
    WORKERS=$workers "$TIMEOUT" "$TEST_TIMEOUT" "$build/tutorial_$program" "$@"
}

expect_output() {
    expected=$1
    shift
    actual=$(run "$@")
    if [ "$actual" != "$expected" ]; then
        printf 'FAIL: %s: expected "%s", got "%s"\n' "$*" "$expected" "$actual" >&2
        exit 1
    fi
}

for workers in 1 4; do
    expect_output 'hello without libc' hello
    expect_output 'memory: 3 records, sum = 60' memory
    expect_output 'recovery: limit caught; next request succeeded' recovery
    expect_output 'parallel: sum = 333383335000' parallel
    expect_output 'stream: delivered 100 items, sum = 338350' stream
    expect_output 'stream: stopped after 5 items, sum = 55' stream --stop
    for flag in --fail --oom; do
        case "$flag" in
            --fail) diagnostic='warning: stream: mapper rejected item 4' ;;
            --oom) diagnostic='warning: stream: item arena exhausted' ;;
        esac
        status=0
        run stream "$flag" >"$log" 2>&1 || status=$?
        if [ "$status" -ne 1 ] || ! grep -Fxq "$diagnostic" "$log"; then
            printf 'FAIL: stream %s: expected exit 1 and "%s", got %s\n' \
                "$flag" "$diagnostic" "$status" >&2
            cat "$log" >&2
            exit 1
        fi
    done
    printf 'PASS: tutorial examples, stop/error/exhaustion/cleanup, WORKERS=%s\n' "$workers"
done

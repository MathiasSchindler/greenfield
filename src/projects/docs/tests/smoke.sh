#!/bin/sh
set -eu

server=$1
dir=$(mktemp -d)
pid=
cleanup() {
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || :
        wait "$pid" 2>/dev/null || :
    fi
    rm -f "$dir/log" "$dir/ready" "$dir/error" "$dir/reply" "$dir/expected"
    rmdir "$dir"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

fail() {
    echo "docs smoke: $*" >&2
    cat "$dir/error" >&2
    exit 1
}

wait_for_server() {
    tries=0
    while kill -0 "$pid" 2>/dev/null; do
        tries=$((tries + 1))
        [ "$tries" -lt 100 ] || fail "server did not exit"
        sleep .05
    done
    result=0
    wait "$pid" || result=$?
    pid=
}

serve() {
    expected_count=$1
    payload=$2
    : >"$dir/ready"
    : >"$dir/error"
    "$server" "$dir/log" >"$dir/ready" 2>"$dir/error" &
    pid=$!
    tries=0
    while ! read -r ready port count <"$dir/ready"; do
        tries=$((tries + 1))
        [ "$tries" -lt 100 ] && kill -0 "$pid" 2>/dev/null || fail "server did not start"
        sleep .05
    done
    [ "$ready" = ready ] && [ "$count" = "$expected_count" ] || fail "wrong replay count"
    /usr/bin/nc -d -w 3 127.0.0.1 "$port" >"$dir/reply" || fail "idle connection"
    [ ! -s "$dir/reply" ] || fail "unexpected reply to idle connection"
    { printf '\000'; sleep .1; printf '\005%s' "$payload"; } |
        /usr/bin/nc -w 3 127.0.0.1 "$port" >"$dir/reply" || fail "writer connection"
    printf '\000\005%s' "$payload" >>"$dir/expected"
    printf '\000\005%s' "$payload" | cmp - "$dir/reply" || fail "wrong reply"
    cmp "$dir/expected" "$dir/log" || fail "wrong log bytes"
    wait_for_server
    [ "$result" -eq 0 ] || fail "server failed"
}

: >"$dir/log"
serve 0 hello
serve 1 world
printf '\000' >>"$dir/log"
"$server" "$dir/log" >"$dir/ready" 2>"$dir/error" &
pid=$!
wait_for_server
[ "$result" -ne 0 ] || fail "accepted a truncated log"
grep -q 'incomplete record' "$dir/error" || fail "missing corruption diagnostic"
echo 'docs smoke: loopback, cancel, durable reply, and restart replay OK'

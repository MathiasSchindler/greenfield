#!/bin/sh
set -eu
timeout=$1
seconds=$2
display=$3
network=$4
port=$5
shift 5

case "$display" in
    none) serial=stdio ;;
    curses|cocoa) serial=vc:80Cx25C ;;
    *) printf 'Invalid QEMU_DISPLAY: use none, curses, or cocoa.\n' >&2; exit 2 ;;
esac
set -- "$@" -display "$display" -serial "$serial"

case "$network" in
    off) ;;
    outbound)
        printf 'Run `dhcp` at the guest prompt. Guest outbound traffic is enabled; no ports are forwarded.\n'
        set -- "$@" -netdev user,id=gf -device virtio-net-pci,netdev=gf,disable-legacy=on,mq=on,vectors=6
        ;;
    docs|docs-tls|gnd|minecraft)
        case "$port" in
            ''|0*|*[!0-9]*|??????*)
                printf 'The forwarded port must be a decimal port in 1..65535.\n' >&2; exit 2 ;;
        esac
        if [ "$port" -gt 65535 ]; then
            printf 'The forwarded port must be a decimal port in 1..65535.\n' >&2; exit 2
        fi
        if [ "$network" = docs-tls ]; then
            printf 'Run `docs %s --tls &` at the guest prompt; open https://127.0.0.1:%s/ with a client that trusts the certificate.\n' "$port" "$port"
        elif [ "$network" = minecraft ]; then
            printf 'Minecraft starts automatically. Connect a Java Edition client to 127.0.0.1:%s (RAM world).\n' "$port"
        else
            printf 'Run `%s %s` at the guest prompt; open http://127.0.0.1:%s/ on the host.\n' "$network" "$port" "$port"
        fi
        case "$network" in docs|docs-tls) printf 'RAM journal only.\n' ;; esac
        guest_port=$port
        if [ "$network" = minecraft ]; then guest_port=25565; fi
        set -- "$@" -netdev "user,id=gf,restrict=on,hostfwd=tcp:127.0.0.1:$port-10.0.2.15:$guest_port" \
            -device virtio-net-pci,netdev=gf,disable-legacy=on,mq=on,vectors=6
        ;;
    *) printf 'Invalid network profile: use off, outbound, docs, gnd, or minecraft.\n' >&2; exit 2 ;;
esac

status=0
if [ "$seconds" = 0 ]; then
    "$@" || status=$?
else
    "$timeout" --foreground "$seconds" "$@" || status=$?
fi

# isa-debug-exit encodes the guest value as (value << 1) | 1.
if [ "$status" -ne 33 ]; then
    printf 'FAIL: expected guest success exit (33), got %s\n' "$status" >&2
    exit 1
fi

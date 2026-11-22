#!/bin/sh
set -eu
emu=$1
image=$2
timeout=$3
qemu=${4-}

status=0
actual=$("$timeout" 10 "$emu" "$image" --pit-wakes 1) || status=$?
printf '%s\n' "$actual"
expected='arithmetic-carry=0000000000000057
arithmetic-overflow=0000000000000896
cross-page=0123456789abcdef
scalar-extensions=0000000000000001
numeric-extensions=0000000000000001
interrupt-rflags=0000000000000202
userspace-cs=0000000000000023
guest-events=0000000000000001
mini-guest: x86-64 ok'
if [ "$status" -ne 0 ] || [ "$actual" != "$expected" ]; then
    printf 'Differential guest: emulator exit %s or unexpected architectural results\n' "$status" >&2
    exit 1
fi
if [ -n "$qemu" ]; then
    status=0
    reference=$("$timeout" 10 "$qemu" -machine q35,accel=tcg -cpu qemu64,+cx16,+popcnt,+lahf_lm,+rdtscp,+sse3,+ssse3,+sse4.1,+sse4.2 -m 64M -smp 1 -nodefaults \
        -monitor none -nic none -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=4 \
        -kernel "$image" -display none -serial stdio) || status=$?
    if [ "$status" -ne 33 ] || [ "$reference" != "$actual" ]; then
        printf 'Differential guest: QEMU exit %s or result mismatch:\n%s\n' "$status" "$reference" >&2
        exit 1
    fi
    echo 'PASS: emulator and QEMU agree on scalar and SIMD results, paging, exceptions, IRQ frames, and ring transitions'
fi

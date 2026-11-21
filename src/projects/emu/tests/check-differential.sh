#!/bin/sh
set -eu
emu=$1
image=$2
timeout=$3
qemu=${4-}

actual=$("$timeout" 10 "$emu" "$image" --pit-wakes 1)
printf '%s\n' "$actual"
expected='arithmetic-carry=0000000000000057
arithmetic-overflow=0000000000000896
cross-page=0123456789abcdef
interrupt-rflags=0000000000000202
userspace-cs=0000000000000023
mini-guest: x86-64 ok'
if [ "$actual" != "$expected" ]; then
    echo 'Differential guest: unexpected architectural results' >&2
    exit 1
fi
if [ -n "$qemu" ]; then
    status=0
    reference=$("$timeout" 10 "$qemu" -machine q35,accel=tcg -cpu qemu64 -m 64M -smp 1 -nodefaults \
        -monitor none -nic none -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=4 \
        -kernel "$image" -display none -serial stdio) || status=$?
    if [ "$status" -ne 33 ] || [ "$reference" != "$actual" ]; then
        printf 'Differential guest: QEMU exit %s or result mismatch:\n%s\n' "$status" "$reference" >&2
        exit 1
    fi
    echo 'PASS: emulator and QEMU agree on flags, cross-page memory, IRQ frame, and ring transitions'
fi

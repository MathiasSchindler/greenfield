#!/bin/sh
set -eu
emu=$1
image=$2
timeout=$3
qemu=$4

actual=$("$timeout" 15 "$emu" "$image")
status=0
reference=$("$timeout" 15 "$qemu" -machine q35,accel=tcg -cpu max -m 64M -smp 1 -nodefaults \
    -monitor none -nic none -no-reboot -device isa-debug-exit,iobase=0xf4,iosize=4 \
    -kernel "$image" -display none -serial stdio) || status=$?
if [ "$status" -ne 33 ] || [ "$actual" != "$reference" ] ||
    [ "$(printf '%s\n' "$actual" | wc -l | tr -d ' ')" -ne 40 ]; then
    printf 'Crypto differential mismatch (QEMU exit %s).\nEmu:\n%s\nQEMU:\n%s\n' "$status" "$actual" "$reference" >&2
    exit 1
fi
echo 'PASS: QEMU agrees on AES-NI, PCLMULQDQ, SHA, BMI2/ADX results; both completed RDRAND and RDSEED'

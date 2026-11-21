#!/bin/sh
set -eu
emu=$1
iso=$2
timeout=$3
: "${EMU_NM:=llvm-nm}"
image=$(mktemp)
trap 'rm -f "$image"' EXIT
trap 'exit 1' HUP INT TERM
bsdtar -xOf "$iso" boot/kernel.bin >"$image"
symbols=$("$EMU_NM" --defined-only "$image")
address=$(printf '%s\n' "$symbols" | awk '$3 == "pit_init" { sub(/^0+/, "", $1); print ($1 == "" ? "0" : $1) }')
if [ -z "$address" ]; then
    echo 'Tiny64OS check: no pit_init symbol in embedded ELF' >&2
    exit 1
fi
status=0
result=$("$timeout" 10 "$emu" "$image" --until "$address") || status=$?
transcript=$(printf '%s\n' "$result" | tr -d '\r')
printf '%s\n' "$transcript"
if [ "$status" -ne 0 ] ||
    ! printf '%s\n' "$transcript" | grep -Fxq '[serial] COM1 initialized' ||
    ! printf '%s\n' "$transcript" | grep -Eq "^reached rip=0x$address mode=64 cpl=0 retired=[1-9][0-9]* .*idt-limit=0xfff .*pic-mask=0xfffc "; then
    echo 'Tiny64OS check: expected serial output and completed IDT/PIC setup before PIT' >&2
    exit 1
fi
echo 'PASS: unmodified Tiny64OS reached PIT setup through its Multiboot 2 ELF entry'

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

status=0
result=$("$timeout" 10 "$emu" "$image" --pit-wakes 3 2>&1) || status=$?
if [ "$status" -ne 0 ] || ! printf '%s\n' "$result" | grep -Eq '^halted .* pit-irqs=3 ps2-irqs=0$'; then
    printf 'Tiny64OS check: expected three timer IRQs without keyboard input:\n%s\n' "$result" >&2
    exit 1
fi
echo 'PASS: Tiny64OS woke on the PIT without keyboard input'

status=0
result=$("$timeout" 10 "$emu" "$image" --pit-wakes 3 --ps2-input 'help
ticks
' --vga-text 2>&1) || status=$?
transcript=$(printf '%s\n' "$result" | tr -d '\r')
screen=$(printf '%s\n' "$transcript" | awk 'show; /^--- VGA text \(80x25\) ---$/ { show=1 }')
printf '%s\n' "$transcript"
if [ "$status" -ne 0 ] ||
    ! printf '%s\n' "$screen" | grep -Fxq 'tiny64os> help' ||
    ! printf '%s\n' "$screen" | grep -Fxq '  help     - show this help text' ||
    ! printf '%s\n' "$screen" | grep -Eq '^ticks: [1-9][0-9]*$' ||
    ! printf '%s\n' "$transcript" | grep -Eq '^halted .* pit-irqs=([3-9]|[1-9][0-9]+) ps2-irqs=22$'; then
    echo 'Tiny64OS check: expected a shell response via PS/2 IRQs and a positive guest PIT tick count' >&2
    exit 1
fi
echo 'PASS: Tiny64OS handled real PIT/PS/2 IRQs and ran help and ticks in its VGA shell'

status=0
result=$("$timeout" 10 "$emu" "$image" --ps2-input 'panic
' --vga-text 2>&1) || status=$?
if [ "$status" -ne 1 ] ||
    ! printf '%s\n' "$result" | grep -Fxq 'EXCEPTION: Invalid opcode (#6)' ||
    ! printf '%s\n' "$result" | grep -Eq '^halted .*requested device input incomplete'; then
    printf 'Tiny64OS check: expected guest #UD handler to halt before the keyboard release:\n%s\n' "$result" >&2
    exit 1
fi
echo 'PASS: Tiny64OS handled its own #UD exception'

#!/bin/sh
set -eu
firmware=$1
esp=$2
qemu=$3
shift 3

if [ ! -r "$firmware/edk2-x86_64-code.fd" ] || [ ! -r "$firmware/edk2-i386-vars.fd" ]; then
    printf 'OVMF flash images not found at %s; set EFI_DIR.\n' "$firmware" >&2
    exit 2
fi

vars=$(mktemp "${TMPDIR:-/tmp}/greenfield-efi-vars.XXXXXX")
trap 'rm -f "$vars"' EXIT
cp "$firmware/edk2-i386-vars.fd" "$vars"
exec 3<&0
"$qemu" "$@" \
    -drive "if=pflash,unit=0,format=raw,readonly=on,file=$firmware/edk2-x86_64-code.fd" \
    -drive "if=pflash,unit=1,format=raw,file=$vars" \
    -drive "if=none,id=esp,format=raw,readonly=on,file=fat:$esp" \
    -device virtio-blk-pci,drive=esp <&3 3<&- &
guest=$!
stop_guest() {
    kill -TERM "$guest" 2>/dev/null || :
    wait "$guest" || :
    exit "$1"
}
trap 'stop_guest 130' INT
trap 'stop_guest 143' TERM
wait "$guest"

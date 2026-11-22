#!/bin/sh
set -eu
emu=$1
iso=$2
timeout=$3
ram=$4
work=$(mktemp -d)
trap 'rm -f "$work/kernel" "$work/initrd" "$work/serial" "$work/stop" "$work/status"; rmdir "$work"' EXIT
trap 'exit 1' HUP INT TERM

printf 'Alpine check: extracting the kernel.\n' >&2
bsdtar -xOf "$iso" boot/vmlinuz-virt >"$work/kernel"
if [ "${5-}" = --userspace ] || [ "${5-}" = --qemu-userspace ] || [ "${5-}" = --apic-userspace ]; then
    printf 'Alpine userspace check: booting the diskless serial fixture with %s MiB.\n' "$ram" >&2
    node "$(dirname "$0")/check-alpine-init.mjs" "$emu" "$work/kernel" "$6" "$ram" "$5"
    exit
fi
if [ "${5-}" = --smp-bench ]; then
    node "$(dirname "$0")/bench-smp.mjs" "$emu" "$work/kernel" "$6" "$ram" "$7" "$8"
    exit
fi
printf 'Alpine check: extracting the stock initramfs.\n' >&2
bsdtar -xOf "$iso" boot/initramfs-virt >"$work/initrd"
if [ "${5-}" = --platform ]; then
    node "$(dirname "$0")/check-alpine-platform.mjs" "$emu" "$work/kernel" "$work/initrd" "$iso" "$ram" "${6-1}"
    exit
fi
if [ "${5-}" = --bench ]; then
    node "$(dirname "$0")/bench.mjs" "$6" "$emu" --alpine "$work/kernel" "$work/initrd" "$ram" "${7-}"
    exit
fi
if [ "${5-}" = --login ]; then
    printf 'Alpine login check: booting with %s MiB and the original ISO attached read-only.\n' "$ram" >&2
    cmdline='console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200n8 debug nokaslr'
    cmdline="$cmdline virtio_mmio.device=4K@0xd0000000:5 modules=loop,squashfs,sd-mod,usb-storage,virtio_blk,isofs"
    set -- --disk "$iso" --cmdline "$cmdline" --max-steps 9000000000 --until-serial 'localhost login:'
    seconds=240
    login=yes
else
    set -- --max-steps 1500000000 --until-serial 'legacy console [ttyS0] enabled'
    seconds=120
    login=no
fi
printf 'Alpine check: guest serial is quiet until the kernel opens its console.\n' >&2
{
    status=0
    "$timeout" "$seconds" "$emu" "$work/kernel" --initrd "$work/initrd" --ram-mib "$ram" "$@" 2>"$work/stop" || status=$?
    printf '%s\n' "$status" >"$work/status"
} | tee "$work/serial"
status=$(cat "$work/status")
printf '\n'
cat "$work/stop"
if [ "$login" = yes ]; then
    if [ "$status" -ne 0 ] ||
        ! grep -Fq 'Run /init as init process' "$work/serial" ||
        ! grep -Fq 'Installing packages to root filesystem: ok.' "$work/serial" ||
        ! grep -Fq 'localhost login:' "$work/serial" ||
        ! grep -Eq '^disk requests=[1-9][0-9]* read-bytes=[1-9][0-9]*$' "$work/stop"; then
        echo 'Alpine login check: expected stock /init, reads from the read-only ISO, and a serial login prompt' >&2
        exit 1
    fi
    echo 'PASS: stock Alpine reached its serial login prompt after reading the original ISO'
    exit
fi
if [ "$status" -ne 0 ] ||
    ! grep -Eq 'Linux version [^ ]+(-virt|virt)' "$work/serial" ||
    ! grep -Fq 'legacy bootconsole [uart8250] enabled' "$work/serial" ||
    ! grep -Fq 'RAMDISK: [mem ' "$work/serial" ||
    ! grep -Fq 'Inode-cache hash table entries:' "$work/serial" ||
    ! grep -Fq 'SLUB:' "$work/serial" ||
    ! grep -Fq 'rcu: srcu_init:' "$work/serial" ||
    ! grep -Fq 'Console: colour VGA+' "$work/serial" ||
    ! grep -Fq 'legacy console [ttyS0] enabled' "$work/serial" ||
    ! grep -Eq '^reached rip=0xffffffff[0-9a-f]+ mode=64 cpl=0 retired=[1-9][0-9]* ' "$work/stop"; then
    echo 'Alpine check: expected the decompressed kernel, initrd, SLUB, RCU and the normal serial console' >&2
    exit 1
fi
echo 'PASS: unmodified Alpine bzImage reached its normal ttyS0 console after SLUB, RCU and VGA setup'

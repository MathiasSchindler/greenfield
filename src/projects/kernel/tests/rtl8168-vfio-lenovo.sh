#!/usr/bin/env bash
[ -n "${BASH_VERSION:-}" ] || exec bash "$0" "$@"
set -euo pipefail

fail() { printf 'RTL8168 VFIO: %s\n' "$*" >&2; exit 1; }

check_only=false
probe=
case ${1-} in
    '') ;;
    --check) check_only=true ;;
    --probe) probe=test ;;
    --load) probe=load ;;
    *) fail "usage: bash $0 [--check | --probe | --load]" ;;
esac
(( $# <= 1 )) || fail "expected at most one argument"
(( EUID != 0 )) || fail "run as your normal user; this script calls sudo when needed"

pci=/sys/bus/pci
group=/sys/kernel/iommu_groups/7/devices
vfio=/dev/vfio/7
nic=0000:08:00.0
uplink=enxa0cec80299b6
peer=enx3c18a09d527d
devices=("$nic" 0000:03:00.0 0000:01:00.1 0000:01:00.0)
drivers=(r8169 rtw88_8822ce ahci xhci_hcd)

driver_at() {
    local link
    link=$(readlink "$pci/devices/$1/driver") || return
    printf '%s\n' "${link##*/}"
}

for i in "${!devices[@]}"; do
    device=${devices[i]}
    [[ -e "$group/$device" && $(driver_at "$device") == "${drivers[i]}" ]] ||
        fail "$device is no longer in group 7 with driver ${drivers[i]}"
    override=$(< "$pci/devices/$device/driver_override")
    [[ -z "$override" || "$override" == '(null)' ]] || fail "$device has a driver override"
done
for entry in "$group"/*; do
    case ${entry##*/} in
        "$nic"|0000:03:00.0|0000:01:00.1|0000:01:00.0) ;;
        *) [[ $(< "$entry/class") == 0x0604* ]] || fail "unexpected group member: ${entry##*/}" ;;
    esac
done
[[ ! -e "$vfio" ]] || fail "$vfio already exists"
[[ $(< "$group/$nic/vendor") == 0x10ec && $(< "$group/$nic/device") == 0x8168 &&
   $(< "$group/$nic/revision") == 0x15 && $(< "$group/$nic/subsystem_vendor") == 0x17aa &&
   $(< "$group/$nic/subsystem_device") == 0x3728 ]] || fail "unexpected NIC identity"
nic_path=$(readlink -f "$group/$nic")
siblings=("${nic_path%/*}"/????:??:??.?)
[[ ${nic_path%/*} == */0000:02:08.0 && ${#siblings[@]} == 1 &&
   $(< "$group/$nic/reset_method") == bus ]] || fail "unexpected NIC reset scope"

for entry in /sys/class/block/* /sys/class/input/event*/device \
    "/sys/class/net/$peer/device" "/sys/class/net/$uplink/device"; do
    [[ -e "$entry" ]] || fail "missing $entry"
    path=$(readlink -f "$entry")
    for member in "${devices[@]}"; do
        [[ "$path/" != *"/$member/"* ]] || fail "$entry depends on $member"
    done
done
[[ $(< "/sys/class/net/$peer/carrier") == 1 ]] || fail "isolated peer $peer has no carrier"
route=$(ip -4 route get 1.1.1.1)
[[ "$route " == *" dev $uplink "* ]] || fail "no IPv4 route through $uplink"
if [[ -n $(ip -6 route show default) ]]; then
    route=$(ip -6 route get 2606:4700:4700::1111)
    [[ "$route " == *" dev $uplink "* ]] || fail "no IPv6 route through $uplink"
fi
printf 'Host checks passed: %s is the isolated peer, %s is the uplink, and the NIC is alone on its reset bus.\n' "$peer" "$uplink"
if "$check_only"; then exit 0; fi

[[ -t 0 ]] || fail "run from a local interactive terminal"
for tool in qemu-system-x86_64 prlimit setfacl; do
    command -v "$tool" >/dev/null || fail "required tool not found: $tool"
done
[[ -r /dev/kvm && -w /dev/kvm ]] || fail "your user cannot access /dev/kvm"
root=$(cd -- "$(dirname -- "$0")/../../../.." && pwd)
esp="$root/build/kernel/x86_64/uefi/rtl8168-test/esp"
[[ -r "$esp/EFI/BOOT/BOOTX64.EFI" ]] || fail "build the experimental EFI image first"
if [[ -n ${EFI_DIR-} ]]; then
    code="$EFI_DIR/edk2-x86_64-code.fd"
    vars_template="$EFI_DIR/edk2-i386-vars.fd"
else
    code=/usr/share/OVMF/OVMF_CODE_4M.fd
    vars_template=/usr/share/OVMF/OVMF_VARS_4M.fd
fi
[[ -r "$code" && -r "$vars_template" ]] || fail "matching OVMF code and variable images not found"

runner=()
if [[ -n "$probe" ]]; then
    command -v python3 >/dev/null || fail "required tool not found: python3"
    runner=(python3 "$root/src/projects/kernel/tests/rtl8168-vfio-probe.py" "$peer" "$probe")
fi

printf 'The test will temporarily disconnect onboard Ethernet, Wi-Fi, SATA, and chipset USB.\n'
if [[ -z "$probe" ]]; then
    printf 'Keep this terminal open for cleanup. Run rtl8168, rtl8168 test, and exit on separate lines.\n'
fi
sudo -v

# VFIO pins the 128 MiB guest RAM plus firmware and device mappings.
memlock_kib=$((256 * 1024))
soft=$(ulimit -Sl)
if [[ "$soft" != unlimited ]] && (( soft < memlock_kib )); then
    hard=$(ulimit -Hl)
    if [[ "$hard" == unlimited ]] || (( hard >= memlock_kib )); then
        ulimit -Sl "$memlock_kib" || fail "cannot raise this launcher's locked-memory limit"
    else
        memlock_bytes=$((memlock_kib * 1024))
        sudo prlimit --pid "$$" --memlock="$memlock_bytes:$memlock_bytes" ||
            fail "cannot raise this launcher's locked-memory limit"
    fi
fi

sudo modprobe vfio-pci
sudo modprobe vfio_iommu_type1
[[ $(< /sys/module/vfio/parameters/enable_unsafe_noiommu_mode) == N &&
   $(< /sys/module/vfio_iommu_type1/parameters/allow_unsafe_interrupts) == N ]] ||
    fail "VFIO must not use unsafe no-IOMMU mode or unsafe interrupts"
[[ -r /dev/vfio/vfio && -w /dev/vfio/vfio ]] || fail "your user cannot open the VFIO control device"

write_sysfs() { printf '%s\n' "$2" | sudo tee "$1" >/dev/null; }
vars=$(mktemp)
changed=()
acl=false
cleanup() {
    local status=$? i device driver failed=0
    trap - EXIT
    trap '' HUP INT TERM
    if "$acl" && [[ -e "$vfio" ]]; then
        sudo setfacl -x "u:$(id -u)" "$vfio" || failed=1
    fi
    if [[ $(driver_at "$nic") == vfio-pci && ${#changed[@]} != 0 ]]; then
        write_sysfs "$pci/drivers/vfio-pci/unbind" "$nic" || failed=1
    fi
    for (( i=${#changed[@]}-1; i>=0; i-- )); do
        device=${devices[changed[i]]}
        driver=${drivers[changed[i]]}
        write_sysfs "$pci/devices/$device/driver_override" '' || failed=1
        if [[ ! -L "$pci/devices/$device/driver" ]]; then
            write_sysfs "$pci/drivers/$driver/bind" "$device" || failed=1
        fi
        if [[ $(driver_at "$device") != "$driver" ]]; then
            printf 'Could not restore %s to %s.\n' "$device" "$driver" >&2
            failed=1
        fi
    done
    rm -f -- "$vars" || failed=1
    (( failed == 0 )) || fail "cleanup failed; inspect the listed driver bindings before retrying"
    if (( ${#changed[@]} )); then printf 'Original PCI drivers restored.\n'; fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
cp -- "$vars_template" "$vars"

for i in "${!devices[@]}"; do
    device=${devices[i]}
    [[ $(driver_at "$device") == "${drivers[i]}" ]] || fail "$device driver changed during setup"
    changed+=("$i")
    override=greenfield-no-driver
    if [[ "$device" == "$nic" ]]; then override=vfio-pci; fi
    write_sysfs "$pci/devices/$device/driver_override" "$override"
    write_sysfs "$pci/drivers/${drivers[i]}/unbind" "$device"
done
write_sysfs "$pci/drivers/vfio-pci/bind" "$nic"
for (( attempt=0; attempt<50; attempt++ )); do
    [[ ! -c "$vfio" ]] || break
    sleep 0.1
done
[[ -c "$vfio" ]] || fail "$vfio did not appear"
acl=true
sudo setfacl -m "u:$(id -u):rw" "$vfio"

status=0
timeout --foreground --kill-after=5s 120s "${runner[@]}" qemu-system-x86_64 \
    -machine q35,accel=kvm -cpu host -m 128M -nodefaults -nic none \
    -display none -serial stdio -monitor none -no-reboot -device VGA \
    -device isa-debug-exit,iobase=0xf4,iosize=4 \
    -drive "if=pflash,unit=0,format=raw,readonly=on,file=$code" \
    -drive "if=pflash,unit=1,format=raw,file=$vars" \
    -drive "if=none,id=esp,format=raw,readonly=on,file=fat:$esp" \
    -device virtio-blk-pci,drive=esp \
    -device pcie-root-port,id=rtl-port,chassis=1,slot=1 \
    -device vfio-pci,host="$nic",bus=rtl-port,rombar=0 || status=$?
case $status in
    0|33) ;;
    124) fail "guest timed out after 120 seconds" ;;
    *) fail "run exited with status $status" ;;
esac

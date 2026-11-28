#!/bin/sh
set -eu
emu=$1
build=$2
timeout=$3
: "${EMU_NM:=llvm-nm}"
symbols=$("$EMU_NM" --defined-only "$build/kernel.elf")

symbol_address() {
    address=$(printf '%s\n' "$symbols" | awk -v name="$1" '$3 == name { sub(/^0+/, "", $1); print $1 }')
    if [ -z "$address" ]; then
        echo "emu boot check: missing $1 in kernel symbols" >&2
        exit 1
    fi
    printf '%s\n' "$address"
}

until_symbol() {
    address=$(symbol_address "$1")
    root=$(symbol_address "$4")
    result=$("$timeout" 10 "$emu" "$build/kernel.bin" --until "$address" --max-steps 1000000)
    printf '%s\n' "$result"
    pattern="^reached rip=0x$address mode=64 cpl=0 retired=[1-9][0-9]* $2 rsp=0x[1-9a-f][0-9a-f]* cr3=0x$root $5 com1-configured=$3$"
    if ! printf '%s\n' "$result" | grep -Eq "$pattern"; then
        echo "emu boot check: unexpected machine state at $1" >&2
        exit 1
    fi
}

initial='tr=0x0 idt-limit=0x0 lstar=0x0 apic-spurious=0xff pic-mask=0x0'
masked='tr=0x0 idt-limit=0x0 lstar=0x0 apic-spurious=0xff pic-mask=0xffff'
args='rdi=0x[0-9a-f]+ rsi=0x[0-9a-f]+'
until_symbol kernel_main 'rdi=0x2badb002 rsi=0x5000' 0 boot_pml4 "$initial"
until_symbol pages_init 'rdi=0x5000 rsi=0x5000' 1 boot_pml4 "$masked"
until_symbol kernel_start "$args" 1 kernel_root "$masked"
syscall=$(symbol_address syscall_entry)
until_symbol start_program "$args" 1 kernel_root \
    "tr=0x28 idt-limit=0xfff lstar=0x$syscall apic-spurious=0x1ff pic-mask=0xffff"

status=0
editing=$(printf 'ec\tediting-ok\n\033[A\033[D\033[3~K\n')
result=$("$timeout" 10 "$emu" "$build/kernel.bin" --max-steps 12000000 --serial-input "$editing
echo emulator-ok
probe fault
probe
exit
" 2>&1) || status=$?
transcript=$(printf '%s\n' "$result" | tr -d '\r')
printf '%s\n' "$transcript"
if [ "$status" -ne 0 ] ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'kernel: local APIC TSC-deadline timer ready' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'greenfield> echo editing-ok' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'editing-oK' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'greenfield> echo emulator-ok' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'emulator-ok' ||
    ! printf '%s\n' "$transcript" | awk '
        /^greenfield> probe fault$/ { stage = 1; next }
        stage == 1 && /^probe: expecting a page fault on decommitted memory$/ { stage = 2; next }
        stage == 2 && /^exit status 142$/ { stage = 3; next }
        stage == 3 && /^greenfield> probe$/ { stage = 4; next }
        stage == 4 && /^probe: hello from ring 3 on CPU 0$/ { stage = 5; next }
        stage == 5 && /^exit status 7$/ { stage = 6; next }
        stage > 0 && stage < 6 { stage = 0 }
        END { exit stage != 6 }
    ' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'kernel: init exited 0; all allocated pages reclaimed' ||
    ! printf '%s\n' "$transcript" | grep -Eq '^exited .* guest-code=0x10$'; then
    echo 'emu boot check: expected shell commands, the user probe, and clean guest exit' >&2
    exit 1
fi
echo 'PASS: guest CPU setup, shell commands, user fault isolation and VM probe, and clean guest exit'

input=$(printf 'help cat\nedit note\r\none\r\ntwo\r\n.save\r\ncp note copy\necho three >> copy\nls -l\ncat -n copy\nrm -i copy\ny\nls -l\nprobe -v --quick\nuptime\ntime echo clock\ndmesg\nnetinfo\necho recall\n\022recall\nclear\nreboot\n')
result=$("$timeout" 10 "$emu" "$build/kernel.bin" --max-steps 12000000 --serial-input "$input
" 2>&1)
transcript=$(printf '%s\n' "$result" | tr -d '\r')
printf '%s\n' "$transcript"
for line in 'cat [-n] FILE ... (-n numbers lines)' 'edit: saved' '14 copy' \
    '3  three' 'remove copy? [y/N] ' 'probe: SKIP VM (--quick)' 'clock' \
    'driver: none (no PCI network device)' 'reboot: requesting system reset'; do
    printf '%s\n' "$transcript" | grep -Fxq "$line"
done
printf '%s\n' "$transcript" | grep -Eq '^\[[0-9]+\.[0-9]{3} ms\] kernel: x86-64 booted$'
printf '%s\n' "$transcript" | grep -Eq '^uptime: [0-9]+ ms$'
printf '%s\n' "$transcript" | grep -Eq '^elapsed: [0-9]+ ms$'
test "$(printf '%s\n' "$transcript" | grep -Fxc 'recall')" -eq 2
printf '%s\n' "$transcript" | grep -Fq "$(printf '\033[2J\033[Hgreenfield> reboot')"
printf '%s\n' "$transcript" | grep -Eq '^exited .* system-reset$'
echo 'PASS: file utilities, shell search, diagnostic commands, and virtual system reset'

status=0
result=$("$timeout" 10 "$emu" "$build/kernel.bin" --ram-mib 16 --max-steps 12000000 \
    --serial-input 'probe
meminfo
probe --quick -v
exit
' 2>&1) || status=$?
transcript=$(printf '%s\n' "$result" | tr -d '\r')
printf '%s\n' "$transcript"
if [ "$status" -ne 0 ] ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'probe: FAIL vm/commit' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'MemAllocFailures: 1' ||
    ! printf '%s\n' "$transcript" | awk '
        /^MemUsed:/ { used = $2 }
        /^MemPeakUsed:/ { peak = $2 }
        END { exit !(used > 0 && peak > used) }
    ' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'exit status 1' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'probe: SKIP VM (--quick)' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'exit status 7' ||
    ! printf '%s\n' "$transcript" | grep -Fxq 'kernel: init exited 0; all allocated pages reclaimed'; then
    echo 'emu boot check: expected a named probe failure and clean exit under memory pressure' >&2
    exit 1
fi
echo 'PASS: probe named its commit failure under memory pressure'

result=$("$timeout" 15 "$emu" "$build/kernel.bin" --max-steps 45000000 --serial-input 'cpuburn 12 &
cpuburn 12 &
wait 2
ps
wait 1
top 1
exit
' 2>&1) || { printf '%s\n' "$result"; exit 1; }
transcript=$(printf '%s\n' "$result" | tr -d '\r')
printf '%s\n' "$transcript"
printf '%s\n' "$transcript" | awk '
    $3 == 1 && $4 == 0 && $5 == "done" && $16 == "cpuburn" {
        ready = $12; longest = $13; blocked = $14
    }
    $5 == "child" && $16 == "shell" && $14 > 0 { shellWaited = 1 }
    /^top sample 1$/ { sampled = 1 }
    /^Jobs: 0\/8 peak 2 full 0$/ { reaped = 1 }
    END { exit !(ready >= longest && longest > 0 && blocked == 0 && shellWaited && sampled && reaped) }
'
echo 'PASS: deterministic BSP queue wait, job pressure, and top snapshot'

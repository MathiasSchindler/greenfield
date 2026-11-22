#!/bin/sh
set -eu
emu=$1
image=$2
timeout=$3
work=$(mktemp -d)
trap 'rm -f "$work/serial" "$work/stop" "$work/probes"; rmdir "$work"' EXIT
trap 'exit 1' HUP INT TERM

for count in 2 3 4; do
    "$timeout" 35 "$emu" "$image" --cpus "$count" --serial-input 'probe
probe
probe
probe
exit
' >"$work/serial" 2>"$work/stop" || {
        cat "$work/serial" "$work/stop"
        exit 1
    }
    tr -d '\r' <"$work/serial" | sed -n 's/^probe: hello from ring 3 on CPU \([0-9][0-9]*\)$/\1/p' >"$work/probes"
    expected=$(awk -v count="$count" 'BEGIN { for (i = 0; i < 4; i++) print 1 + i % (count - 1) }')
    if ! grep -Fq "kernel: SMP verified $count CPUs" "$work/serial" ||
        [ "$(cat "$work/probes")" != "$expected" ] ||
        ! grep -Fq 'kernel: init exited 0; all allocated pages reclaimed' "$work/serial" ||
        ! grep -Eq '^exited .* cpu=0 guest-code=0x10$' "$work/stop"; then
        cat "$work/serial" "$work/stop"
        echo "SMP check: expected $count CPUs, round-robin ring-3 execution, and clean boot-CPU exit" >&2
        exit 1
    fi
    echo "PASS: Greenfield started $count vCPUs, dispatched ring-3 jobs to APs and exited cleanly"
done

"$timeout" 35 "$emu" "$image" --cpus 2 --serial-input 'cpuburn 30 &
echo responsive
wait
exit
' >"$work/serial" 2>"$work/stop" || {
    cat "$work/serial" "$work/stop"
    exit 1
}
if ! tr -d '\r' <"$work/serial" | awk '
    /^background job 1 started$/ && step == 0 { step = 1 }
    /^responsive$/ && step == 1 { step = 2 }
    /^exit status 11$/ && step == 2 { step = 3 }
    /^kernel: init exited 0; all allocated pages reclaimed$/ && step == 3 { step = 4 }
    END { exit step != 4 }
'; then
    cat "$work/serial" "$work/stop"
    echo 'SMP check: expected shell progress before joining the background CPU job' >&2
    exit 1
fi
echo 'PASS: the two-CPU shell stayed responsive while a background job ran'

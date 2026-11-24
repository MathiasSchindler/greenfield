#!/bin/sh
set -eu
emu=$1
image=$2
timeout=$3
work=$(mktemp -d)
trap 'rm -f "$work/serial" "$work/stop" "$work/probes"; rmdir "$work"' EXIT
trap 'exit 1' HUP INT TERM

for count in 2 3 4 16; do
    threads=1 launches=4 probe=probe
    if [ "$count" -eq 16 ]; then threads=2 launches=15 probe='probe --quick'; fi
    input=$(awk -v n="$launches" -v probe="$probe" 'BEGIN {
        print "cpuinfo"; for (i = 0; i < n; i++) print probe; print "exit"
    }')
    "$timeout" 35 "$emu" "$image" --cpus "$count" --threads-per-core "$threads" --serial-input "$input
" >"$work/serial" 2>"$work/stop" || {
        cat "$work/serial" "$work/stop"
        exit 1
    }
    tr -d '\r' <"$work/serial" | awk '
        /^probe: hello from ring 3 on CPU [0-9]+$/ { cpu = $NF; next }
        /^exit status 7$/ && cpu { print cpu }
        { cpu = 0 }
    ' >"$work/probes"
    expected=$(awk -v count="$count" -v n="$launches" 'BEGIN { for (i = 0; i < n; i++) print 1 + i % (count - 1) }')
    if ! grep -Fq "kernel: SMP verified $count CPUs" "$work/serial" ||
        ! tr -d '\r' <"$work/serial" | grep -Fxq "Online CPUs: $count" ||
        ! tr -d '\r' <"$work/serial" | grep -Fxq "Online physical cores: $((count / threads))" ||
        ! tr -d '\r' <"$work/serial" | grep -Fxq "Threads per core: $threads" ||
        [ "$(cat "$work/probes")" != "$expected" ] ||
        ! grep -Fq 'kernel: init exited 0; all allocated pages reclaimed' "$work/serial" ||
        ! grep -Eq '^exited .* cpu=0 guest-code=0x10$' "$work/stop"; then
        cat "$work/serial" "$work/stop"
        echo "SMP check: expected $count CPUs, round-robin ring-3 execution, and clean boot-CPU exit" >&2
        exit 1
    fi
    echo "PASS: Greenfield started $count vCPUs, dispatched ring-3 jobs to APs and exited cleanly"
done

if "$timeout" 35 "$emu" "$image" --cpus 15 --threads-per-core 2 >"$work/serial" 2>"$work/stop" ||
    ! grep -Fxq 'fatal: emu: CPU count must be divisible by threads per core' "$work/stop"; then
    cat "$work/serial" "$work/stop"
    echo 'SMP check: expected an odd CPU count to be rejected for two-way SMT' >&2
    exit 1
fi

"$timeout" 35 "$emu" "$image" --cpus 2 --serial-input 'cpuinfo
cpuburn 30 &
echo responsive
wait
cpuinfo
exit
' >"$work/serial" 2>"$work/stop" || {
    cat "$work/serial" "$work/stop"
    exit 1
}
if ! tr -d '\r' <"$work/serial" | awk '
    /^AP 1 completed busy ticks: 0 clock errors: 0$/ && step == 0 { step = 1 }
    /^background job 1 started$/ && step == 1 { step = 2 }
    /^responsive$/ && step == 2 { step = 3 }
    /^exit status 11$/ && step == 3 { step = 4 }
    /^AP 1 completed busy ticks: [0-9]+ clock errors: 0$/ && step == 4 &&
        $6 >= 30000000 && $6 < 31000000 { step = 5 }
    /^kernel: init exited 0; all allocated pages reclaimed$/ && step == 5 { step = 6 }
    END { exit step != 6 }
'; then
    cat "$work/serial" "$work/stop"
    echo 'SMP check: expected shell progress and about 30 million AP busy ticks' >&2
    exit 1
fi
echo 'PASS: the two-CPU shell stayed responsive and reported completed AP busy ticks'

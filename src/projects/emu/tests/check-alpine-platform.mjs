import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';

const [emu, kernel, initrd, iso, ram, cpus = '1'] = process.argv.slice(2);
const started = Math.floor(Date.now() / 1000);
const consoleArgs = 'console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200n8 debug nokaslr';
const storageArgs = 'virtio_mmio.device=4K@0xd0000000:5 modules=loop,squashfs,sd-mod,usb-storage,virtio_blk,isofs';
const guest = spawn(emu, [kernel, '--initrd', initrd, '--disk', iso, '--ram-mib', ram, '--apic',
    '--cpus', cpus, '--rtc-host', '--stdin', '--cmdline', `${consoleArgs} ${storageArgs}${cpus === '1' ? '' : ' tsc=reliable'}`,
    '--max-steps', '12000000000']);
const done = once(guest, 'close');
const timer = setTimeout(() => guest.kill('SIGKILL'), 240000);
let output = '', diagnostics = '', inputError, stage = 0, terminalAt = 0, typing;
guest.stdin.on('error', error => { inputError = error; });
guest.stderr.setEncoding('utf8').on('data', chunk => { diagnostics += chunk; process.stderr.write(chunk); });
guest.stdout.setEncoding('utf8').on('data', chunk => {
    process.stdout.write(chunk);
    output += chunk.replaceAll('\r', '');
    if (stage === 0 && /^localhost login: ?$/m.test(output)) {
        stage = 1;
        guest.stdin.write('root\r');
    }
    for (let at; (at = output.indexOf('\x1b[6n', terminalAt)) >= 0;) {
        terminalAt = at + 4;
        guest.stdin.write('\x1b[1;13R');
    }
    if (stage === 1 && /^localhost:[^\n]*# /m.test(output)) {
        stage = 2;
        typing = setTimeout(() => guest.stdin.write("echo CPUs:$(cat /sys/devices/system/cpu/online); " +
            "echo 1 >/proc/sys/vm/nr_hugepages; grep '^HugePages_Total:' /proc/meminfo\r"), 200);
    }
    if (stage === 2 && /^HugePages_Total:\s+1\s*$/m.test(output)) {
        stage = 3;
        guest.stdin.write('poweroff -f\r');
    }
});

try {
    const [code, signal] = await done;
    assert.ifError(inputError);
    assert.equal(signal, null);
    assert.equal(code, 0);
    assert.equal(stage, 3, 'expected a real serial login and one allocated 2 MiB huge page');
    const rtc = Number(/rtc_cmos.*setting system clock.*\((\d+)\)/.exec(output)?.[1]);
    assert(Math.abs(rtc - started) < 120, 'Alpine RTC did not start near the host wall clock');
    assert.match(output, /ACPI: Interpreter enabled/);
    assert.match(output, /HugeTLB: registered 2.00 MiB page size/);
    assert.match(output, new RegExp(`^CPUs:${cpus === '1' ? '0' : `0-${Number(cpus) - 1}`}$`, 'm'));
    if (cpus !== '1') {
        assert.match(output, new RegExp(`smp: Brought up 1 node, ${cpus} CPUs`));
        assert.match(output, /clocksource: Switched to clocksource tsc\n/);
        assert.doesNotMatch(output, /Marking TSC unstable/);
    }
    assert.match(diagnostics, /guest-code=0x10 acpi-s5/);
    console.log(`PASS: stock Alpine login with ${cpus} online vCPU(s), host-seeded RTC, 2 MiB huge page and ACPI S5 shutdown`);
} finally { clearTimeout(timer); clearTimeout(typing); }

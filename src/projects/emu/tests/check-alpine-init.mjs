import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { once } from 'node:events';

const [binary, kernel, initrd, ram, engine] = process.argv.slice(2);
const qemu = engine === '--qemu-userspace';
const apic = engine === '--apic-userspace';
const prompt = 'emu-init> ';
const reply = 'alpine-shell-ok';
const args = qemu
    ? ['-machine', 'pc,accel=tcg', '-m', ram, '-kernel', kernel, '-initrd', initrd,
        '-append', 'console=ttyS0,115200 nokaslr', '-display', 'none', '-monitor', 'none', '-serial', 'stdio']
    : [kernel, '--initrd', initrd, '--ram-mib', ram, '--max-steps', '1750000000',
        '--stdin', '--until-serial', `\n${reply}\r\n${prompt}`, ...(apic ? ['--apic'] : [])];
const guest = spawn(binary, args, { stdio: ['pipe', 'pipe', 'pipe'] });
const done = once(guest, 'close');
const timer = setTimeout(() => guest.kill('SIGKILL'), 120000);
let output = '', diagnostics = '', inputError, sent = false, answered = false;
guest.stderr.setEncoding('utf8').on('data', chunk => {
    process.stderr.write(chunk);
    diagnostics += chunk;
});
guest.stdin.on('error', error => { inputError = error; });
guest.stdout.setEncoding('utf8').on('data', chunk => {
    process.stdout.write(chunk);
    output += chunk.replaceAll('\r', '');
    if (!sent && output.includes(`greenfield-init: Linux userspace ready\n${prompt}`)) {
        sent = true;
        guest.stdin.write(`echo ${reply}\n`);
    }
    if (!answered && sent && output.includes(`\n${reply}\n${prompt}`)) {
        answered = true;
        if (qemu) guest.kill('SIGTERM');
    }
});

try {
    const [status, signal] = await done;
    assert.ifError(inputError);
    assert(answered, 'expected the standalone reply and a second userspace prompt');
    if (qemu) assert(signal === 'SIGTERM' || (signal === null && status === 0), 'QEMU did not stop cleanly');
    else {
        assert.equal(signal, null);
        assert.equal(status, 0);
    }
    if (apic) {
        assert.match(output, /APIC: Switch to symmetric I\/O mode setup/);
        assert.match(diagnostics, /apic-irqs=[1-9]\d* deadline-irqs=[1-9]\d*/);
    }
    console.log('\nPASS: Alpine userspace answered a serial command and displayed the next prompt');
} finally { clearTimeout(timer); }

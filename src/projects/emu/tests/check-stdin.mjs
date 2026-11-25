import assert from 'node:assert/strict';
import { spawn, spawnSync } from 'node:child_process';
import { once } from 'node:events';

const [emu, image, ...options] = process.argv.slice(2);

async function run(eof) {
    const guest = spawn(emu, [image, '--stdin', ...options], { stdio: ['pipe', 'pipe', 'pipe'] });
    const done = once(guest, 'close');
    const timer = setTimeout(() => guest.kill('SIGKILL'), 8000);
    let stdout = '', stderr = '', inputError, phase = 0;
    guest.stdin.on('error', error => { inputError = error; });
    guest.stderr.setEncoding('utf8').on('data', chunk => { stderr += chunk; });
    guest.stdout.setEncoding('utf8').on('data', chunk => {
        stdout += chunk.replaceAll('\r', '');
        if (phase === 0 && stdout.includes('greenfield> ')) {
            phase = 1;
            if (eof) guest.stdin.end();
            else guest.stdin.write('echo stdin-ok\n');
        }
        if (!eof && phase === 1 && stdout.includes('greenfield> echo stdin-ok\nstdin-ok\ngreenfield> ')) {
            phase = 2;
            guest.stdin.end('exit\n');
        }
    });
    try {
        const [status, signal] = await done;
        const detail = `\n${stdout}${stderr}`;
        assert.equal(signal, null, detail);
        assert.ifError(inputError);
        assert.equal(phase, eof ? 1 : 2, detail);
        assert.equal(status, eof ? 1 : 0, detail);
        if (eof) assert.match(stderr, /stdin reached EOF while the guest was waiting/);
        else {
            assert.match(stdout, /\nkernel: init exited 0; all allocated pages reclaimed\n/);
            assert.match(stderr, /guest-code=0x10 serial-irqs=2\n$/);
        }
    } finally { clearTimeout(timer); }
}

await run(false);
await run(true);
console.log('PASS: two guest serial IRQs with delayed stdin, clean exit, and EOF handling');

if (process.platform === 'win32' && !options.length) {
    const guest = spawnSync(emu, [image, '--stdin'], {
        stdio: ['ignore', 'pipe', 'pipe'], encoding: 'utf8', timeout: 8000,
    });
    assert.ifError(guest.error);
    assert.equal(guest.status, 1, guest.stderr);
    assert.match(guest.stderr, /requires a redirected pipe/);
    console.log('PASS: Windows rejects non-pipe stdin explicitly');
}

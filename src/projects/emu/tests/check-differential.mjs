import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync } from 'node:fs';

const [emu, image, ...options] = process.argv.slice(2);
assert(emu && image, 'usage: check-differential.mjs EMU IMAGE [--qemu QEMU] [--record FILE | --compare FILE]');
const args = new Map();
for (let i = 0; i < options.length; i += 2) {
    const key = options[i];
    assert(['--qemu', '--record', '--compare'].includes(key) && options[i + 1] && !args.has(key), `invalid option: ${key}`);
    args.set(key, options[i + 1]);
}
assert(!(args.has('--record') && args.has('--compare')), 'choose --record or --compare');

const expected = `arithmetic-carry=0000000000000057
arithmetic-overflow=0000000000000896
cross-page=0123456789abcdef
decode-after-alias-write=0000000000000009
scalar-extensions=0000000000000001
numeric-extensions=0000000000000001
rep-fault-resume=0000000000000001
interrupt-rflags=0000000000000202
rep-interrupt-resume=0000000000000001
userspace-cs=0000000000000023
guest-events=0000000000000001
mini-guest: x86-64 ok
`;

function run(binary, command, status) {
    const child = spawnSync(binary, command, { encoding: 'utf8', timeout: 15000, windowsHide: true });
    const detail = `${binary}: ${child.error ?? child.signal ?? child.status}\n${child.stdout ?? ''}${child.stderr ?? ''}`;
    assert.ifError(child.error);
    assert.equal(child.signal, null, detail);
    assert.equal(child.status, status, detail);
    return child;
}

function emulate() {
    const { stdout, status, stderr } = run(emu, [image, '--pit-wakes', '1', '--max-steps', '22000000'], 0);
    const retired = /^exited .* retired=([0-9]+) guest-code=0x10\b/m.exec(stderr)?.[1];
    assert(retired && Number.isSafeInteger(Number(retired)), `missing retired count:\n${stderr}`);
    assert.equal(stdout, expected);
    return { status, retired: Number(retired), stdout };
}

const result = emulate();
assert.deepEqual(emulate(), result, 'identical guest runs must have identical results and retired counts');
const snapshot = { sha256: createHash('sha256').update(readFileSync(image)).digest('hex'), ...result };
if (args.has('--compare')) assert.deepEqual(snapshot, JSON.parse(readFileSync(args.get('--compare'), 'utf8')));
process.stdout.write(result.stdout);
console.log(`PASS: deterministic emulator result (${result.retired} retired; image SHA-256 ${snapshot.sha256})`);

if (args.has('--qemu')) {
    const { stdout } = run(args.get('--qemu'), [
        '-machine', 'q35,accel=tcg', '-cpu', 'qemu64,+cx16,+popcnt,+lahf_lm,+rdtscp,+sse3,+ssse3,+sse4.1,+sse4.2',
        '-m', '64M', '-smp', '1', '-nodefaults', '-monitor', 'none', '-nic', 'none', '-no-reboot',
        '-icount', 'shift=0,sleep=off', '-device', 'isa-debug-exit,iobase=0xf4,iosize=4',
        '-kernel', image, '-display', 'none', '-serial', 'stdio',
    ], 33);
    assert.equal(stdout, result.stdout, 'architectural results differ from QEMU');
    console.log('PASS: emulator and QEMU agree on paging, aliased code writes, REP fault/IRQ resumption, and ring transitions');
}
if (args.has('--record')) writeFileSync(args.get('--record'), `${JSON.stringify(snapshot, null, 2)}\n`);

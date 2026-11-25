import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { createEmulator, state } from '../wasm/host.mjs';

const [wasmPath = 'build/wasm64/emu/emu.wasm', imagePath = 'build/kernel/x86_64/kernel.bin'] = process.argv.slice(2);
const [wasm, image] = await Promise.all([readFile(wasmPath), readFile(imagePath)]);
await assert.rejects(createEmulator(wasm, new Uint8Array(64)), /Multiboot 1 header/);
const machine = await createEmulator(wasm, image);
assert.throws(() => machine.send('early'), /not waiting/);
let transcript = '';
function runToStop() {
    for (let n = 0; n < 240; n++) {
        const result = machine.step();
        transcript += result.output;
        if (result.status !== state.more) return result;
    }
    assert.fail(`Guest exceeded 12 million steps:\n${transcript}`);
}

assert.equal(runToStop().status, state.input);
assert.match(transcript, /greenfield> $/);
assert.throws(() => machine.send('x'.repeat(1025)), /1024/);
machine.send('echo wasm-ok\n');
assert.equal(runToStop().status, state.input);
assert.match(transcript, /^wasm-ok\r?$/m);
machine.send('exit\n');
const result = runToStop();
assert.equal(result.status, state.exit);
assert.match(transcript, /all allocated pages reclaimed/);
console.log(`PASS: wasm64 kernel boot, delayed serial shell input, and clean exit (${result.retired} retired)`);

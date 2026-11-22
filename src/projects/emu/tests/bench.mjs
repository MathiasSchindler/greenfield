import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { readFileSync } from 'node:fs';
import { gunzipSync } from 'node:zlib';

const [count, emulator, ...inputs] = process.argv.slice(2);
const alpine = inputs[0] === '--alpine';
const [kernel, loop, pages, fourth, fifth] = alpine ? inputs.slice(1) : inputs;
const baseline = alpine ? fourth : fifth;
const runs = Number(count);
assert(Number.isInteger(runs) && runs >= 1 && runs <= 100, 'benchmark run count must be in 1..100');
let handoff;
if (alpine) {
    const image = readFileSync(kernel);
    const payload = ((image[0x1f1] || 4) + 1) * 512 + image.readUInt32LE(0x248);
    const n = image.readUInt32LE(0x24c);
    assert(payload + n <= image.length && image.readUInt16LE(payload) === 0x8b1f, 'need Alpine’s gzip bzImage');
    const elf = gunzipSync(image.subarray(payload, payload + n));
    assert.equal(elf.readUInt32LE(0), 0x464c457f, 'expected a decompressed kernel ELF');
    handoff = elf.readBigUInt64LE(24).toString(16);
}
const cases = alpine ? [{
    name: 'Alpine launch to Linux version',
    args: [kernel, '--initrd', loop, '--ram-mib', pages, '--until-serial', 'legacy console [ttyS0] enabled'],
    marker: 'Linux version ',
}] : [
    { name: 'launch to prompt', args: [kernel, '--serial-input', 'exit\n'], marker: 'greenfield> ' },
    { name: 'integer and stack loop', args: [loop, '--max-steps', '7000000'], minimum: 6000000 },
    { name: 'four-page read/write loop', args: [pages, '--max-steps', '9000000'], minimum: 8000000 },
    { name: 'REP fill and copy', args: [fourth, '--max-steps', '35000000'], minimum: 9 * 32768, mib: 256 },
];

function run(binary, test) {
    return new Promise((resolve, reject) => {
        const start = process.hrtime.bigint();
        const measurePhases = alpine && binary === emulator;
        const args = measurePhases ? [...test.args, '--time-handoff', handoff] : test.args;
        const child = spawn(binary, args, { stdio: ['ignore', 'pipe', 'pipe'] });
        const timeout = setTimeout(() => child.kill('SIGKILL'), alpine ? 120000 : 10000);
        let output = '', errors = '', checkpoint, failure;
        child.on('error', error => { failure = error; });
        child.stdout.setEncoding('utf8').on('data', chunk => {
            output += chunk;
            if (test.marker && checkpoint === undefined && output.includes(test.marker))
                checkpoint = process.hrtime.bigint();
        });
        child.stderr.setEncoding('utf8').on('data', chunk => { errors += chunk; });
        child.on('close', (status, signal) => {
            const end = process.hrtime.bigint();
            clearTimeout(timeout);
            const retired = Number((alpine ? /^reached .* retired=(\d+)\b/m : /retired=(\d+) guest-code=0x10\b/)
                .exec(errors)?.[1]);
            if (failure || status !== 0 || !Number.isSafeInteger(retired) ||
                (test.marker ? checkpoint === undefined : output !== 'mini-guest: x86-64 ok\n' || retired < test.minimum)) {
                reject(new Error(`${binary}: ${test.name}: ${failure ?? signal ?? status}\n${output}${errors}`));
                return;
            }
            let phases;
            if (measurePhases) {
                phases = Object.fromEntries([...errors.matchAll(/^timing ([\w-]+)-ns=(\d+)$/gm)]
                    .map(([, key, ns]) => [key, Number(ns) / 1e6]));
                if (!['image-load', 'guest-to-handoff', 'kernel-after-handoff'].every(key => Number.isFinite(phases[key]))) {
                    reject(new Error(`incomplete Alpine phase timing:\n${errors}`));
                    return;
                }
            }
            resolve({ ms: Number((checkpoint ?? end) - start) / 1e6, retired, phases });
        });
    });
}

const binaries = baseline ? [baseline, emulator] : [emulator];
for (const test of cases) {
    const samples = binaries.map(() => []);
    if (alpine) console.error(`Alpine benchmark: one warm-up and ${runs} measured boots per executable.`);
    for (const binary of binaries) await run(binary, test);
    for (let i = 0; i < runs; i++) {
        for (let j = 0; j < binaries.length; j++) {
            const k = (i + j) % binaries.length;
            samples[k].push(await run(binaries[k], test));
        }
        if (alpine) console.error(`Alpine benchmark: completed sample ${i + 1}/${runs}.`);
    }
    for (const group of samples)
        assert(group.every(sample => sample.retired === group[0].retired), 'guest instruction counts vary between runs');
    if (!alpine) assert(samples.flat().every(sample => sample.retired === samples[0][0].retired),
        'guest instruction counts differ');
    else if (samples.length === 2 && samples[0][0].retired !== samples[1][0].retired)
        console.error(`Alpine console checkpoint retired instruction counts differ: ${samples[0][0].retired} vs ${samples[1][0].retired}.`);
    for (const [i, group] of samples.entries()) {
        group.sort((a, b) => a.ms - b.ms);
        const median = group[Math.ceil(runs * 0.5) - 1];
        const p95 = group[Math.ceil(runs * 0.95) - 1];
        const speed = test.mib ? `, ${(test.mib * 1000 / median.ms).toFixed(2)} MiB/s` : test.marker ? ''
            : `, ${(median.retired / median.ms / 1000).toFixed(2)} M guest instructions/s`;
        console.log(`${binaries[i]}: ${test.name}: n=${runs}, p50 ${median.ms.toFixed(2)} ms, p95 ${p95.ms.toFixed(2)} ms${speed}`);
        if (median.phases) {
            const labels = Object.keys(median.phases);
            const summary = labels.map(key => {
                const values = group.map(sample => sample.phases[key]).sort((a, b) => a - b);
                return `${key} ${values[Math.ceil(runs * 0.5) - 1].toFixed(2)} ms`;
            });
            console.log(`Alpine phase medians: ${summary.join(', ')}`);
        }
    }
}

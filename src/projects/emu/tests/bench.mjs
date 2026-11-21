import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';

const [count, emulator, kernel, loop, pages, baseline] = process.argv.slice(2);
const runs = Number(count);
assert(Number.isInteger(runs) && runs >= 1 && runs <= 100, 'EMU_BENCH_RUNS must be in 1..100');
const cases = [
    { name: 'launch to prompt', args: [kernel, '--serial-input', 'exit\n'], prompt: true },
    { name: 'integer and stack loop', args: [loop, '--max-steps', '7000000'], minimum: 6000000 },
    { name: 'four-page read/write loop', args: [pages, '--max-steps', '9000000'], minimum: 8000000 },
];

function run(binary, test) {
    return new Promise((resolve, reject) => {
        const start = process.hrtime.bigint();
        const child = spawn(binary, test.args, { stdio: ['ignore', 'pipe', 'pipe'] });
        const timeout = setTimeout(() => child.kill('SIGKILL'), 10000);
        let output = '', errors = '', prompt, failure;
        child.on('error', error => { failure = error; });
        child.stdout.setEncoding('utf8').on('data', chunk => {
            output += chunk;
            if (test.prompt && prompt === undefined && output.includes('greenfield> '))
                prompt = process.hrtime.bigint();
        });
        child.stderr.setEncoding('utf8').on('data', chunk => { errors += chunk; });
        child.on('close', (status, signal) => {
            const end = process.hrtime.bigint();
            clearTimeout(timeout);
            const retired = Number(/retired=(\d+) guest-code=0x10\b/.exec(errors)?.[1]);
            if (failure || status !== 0 || !Number.isSafeInteger(retired) ||
                (test.prompt ? prompt === undefined : output !== 'mini-guest: x86-64 ok\n' || retired < test.minimum)) {
                reject(new Error(`${binary}: ${test.name}: ${failure ?? signal ?? status}\n${output}${errors}`));
                return;
            }
            resolve({ ms: Number((test.prompt ? prompt : end) - start) / 1e6, retired });
        });
    });
}

const binaries = baseline ? [baseline, emulator] : [emulator];
for (const test of cases) {
    const samples = binaries.map(() => []);
    for (const binary of binaries) await run(binary, test);
    for (let i = 0; i < runs; i++) {
        for (let j = 0; j < binaries.length; j++) {
            const k = (i + j) % binaries.length;
            samples[k].push(await run(binaries[k], test));
        }
    }
    assert(samples.flat().every(sample => sample.retired === samples[0][0].retired), 'guest instruction counts differ');
    for (const [i, group] of samples.entries()) {
        group.sort((a, b) => a.ms - b.ms);
        const median = group[Math.ceil(runs * 0.5) - 1];
        const p95 = group[Math.ceil(runs * 0.95) - 1];
        const speed = test.prompt ? '' : `, ${(median.retired / median.ms / 1000).toFixed(2)} M guest instructions/s`;
        console.log(`${binaries[i]}: ${test.name}: n=${runs}, p50 ${median.ms.toFixed(2)} ms, p95 ${p95.ms.toFixed(2)} ms${speed}`);
    }
}

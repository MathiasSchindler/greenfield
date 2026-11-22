import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';

const [emu, kernel, initrd, ram, count, compare = '0'] = process.argv.slice(2);
const samples = Number(count);
assert(Number.isInteger(samples) && samples >= 1 && samples <= 15, 'EMU_SMP_RUNS must be in 1..15');
assert(compare === '0' || compare === '1', 'EMU_SMP_HOST_WORKERS must be 0 or 1');
const cases = [1, 2, 4].map(cpus => ({ cpus, hostWorkers: false }));
if (compare === '1') cases.push({ cpus: 2, hostWorkers: true });
const label = ({ cpus, hostWorkers }) => `${cpus} vCPU(s)${hostWorkers ? ', two host workers' : ''}`;
const times = cases.map(() => []);

async function run({ cpus, hostWorkers }) {
    const start = process.hrtime.bigint();
    const success = `smp-bench: verified ${cpus} pinned workers`;
    const cmdline = 'console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200n8 debug nokaslr tsc=reliable';
    const guest = spawn(emu, [kernel, '--initrd', initrd, '--ram-mib', ram, '--apic', '--cpus', String(cpus),
        '--cmdline', cmdline, '--max-steps', '3000000000', '--until-serial', success,
        ...(hostWorkers ? ['--host-workers'] : [])],
    { env: hostWorkers ? { ...process.env, WORKERS: '2' } : process.env });
    const timer = setTimeout(() => guest.kill('SIGKILL'), 120000);
    let stdout = '', stderr = '', workStart, workEnd, failure;
    guest.on('error', error => { failure = error; });
    guest.stderr.setEncoding('utf8').on('data', chunk => { stderr += chunk; });
    guest.stdout.setEncoding('utf8').on('data', chunk => {
        stdout += chunk;
        if (workStart === undefined && /smp-bench: start\r?\n/.test(stdout)) workStart = process.hrtime.bigint();
        if (workEnd === undefined && stdout.includes(success)) workEnd = process.hrtime.bigint();
        if (stdout.includes('smp-bench: failed')) guest.kill('SIGTERM');
    });
    try {
        const [status, signal] = await new Promise(resolve => guest.once('close', (...result) => resolve(result)));
        assert(!failure && !signal && status === 0 && workStart !== undefined && workEnd !== undefined,
            `benchmark failed on ${cpus} vCPU(s): ${failure ?? signal ?? status}\n${stdout}\n${stderr}`);
        assert.match(stdout, new RegExp(`smp: Brought up 1 node, ${cpus} CPU`));
        assert.doesNotMatch(stdout, /Marking TSC unstable/);
        if (hostWorkers) assert.match(stderr, /^host-worker rounds=[1-9]\d* steps=[1-9]\d*$/m);
        return { work: Number(workEnd - workStart) / 1e6, boot: Number(workStart - start) / 1e6 };
    } finally { clearTimeout(timer); }
}

for (let runIndex = 0; runIndex < samples; runIndex++) {
    for (let i = 0; i < cases.length; i++) {
        const at = (i + runIndex) % cases.length;
        const result = await run(cases[at]);
        times[at].push(result);
        console.log(`${label(cases[at])}, run ${runIndex + 1}: boot ${result.boot.toFixed(1)} ms, work ${result.work.toFixed(1)} ms`);
    }
}
const p50 = (group, key) => group.map(sample => sample[key]).sort((a, b) => a - b)[Math.ceil(samples / 2) - 1];
for (const [i, group] of times.entries()) {
    const work = p50(group, 'work');
    console.log(`${label(cases[i])}: boot p50 ${p50(group, 'boot').toFixed(1)} ms, ` +
        `work p50 ${work.toFixed(1)} ms, ${(p50(times[0], 'work') / work).toFixed(2)}x vs 1 vCPU`);
}

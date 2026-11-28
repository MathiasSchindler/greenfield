import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { writeFileSync } from "node:fs";
import { release } from "node:os";

const [runsArg, workArg, engine, resultsPath, emu, qemu, baseline, candidate] = process.argv.slice(2);
const runs = Number(runsArg), work = Number(workArg);
assert(Number.isInteger(runs) && runs >= 1 && runs <= 30, "SCHEDBENCH_RUNS must be in 1..30");
assert(Number.isInteger(work) && work >= 100000 && work <= 20000000 && work % 4 === 0,
    "SCHEDBENCH_WORK must be in 100000..20000000 and divisible by 4");
assert(["both", "emu", "qemu"].includes(engine), "SCHEDBENCH_ENGINE must be both, emu or qemu");
const accel = process.env.SCHEDBENCH_ACCEL || "tcg,thread=multi";
assert(["tcg,thread=multi", "kvm"].includes(accel), "SCHEDBENCH_ACCEL must be tcg,thread=multi or kvm");

const engines = engine === "both" ? ["emu", "qemu"] : [engine];
const topologies = [[1, 1], [2, 1], [4, 1], [8, 1], [8, 2]];
const policies = { baseline, ready: candidate };
const prompt = "greenfield> ";
const probe = "schedbench fg 1 43";
const usage = "schedbench part ITER SEED & | schedbench fg ITER SEED | schedbench result JOB";
const workloads = {
    equal: Array(8).fill(work),
    uneven: [2, 3, 1, 1, 0.25, 0.25, 0.25, 0.25].map(weight => work * weight),
    mixed: [2, 3, 1, 1, 0.25, 0.25, 0.25, 0.25].map(weight => work * weight),
};

function checksum(iterations, seed) {
    // Exponentiate the affine transform modulo 2^32 instead of re-running the guest loop.
    let m = 1664525, a = 1013904223;
    for (let n = iterations; n; n >>>= 1) {
        if (n & 1) seed = (Math.imul(seed, m) + a) >>> 0;
        a = (Math.imul(m, a) + a) >>> 0;
        m = Math.imul(m, m) >>> 0;
    }
    return seed;
}

function guest(backend, image, cpus, threads, commands) {
    const isEmu = backend === "emu";
    const args = isEmu
        ? [image, "--cpus", String(cpus), "--threads-per-core", String(threads),
            "--max-steps", "1200000000", "--serial-input", `${commands.join("\n")}\n`]
        : ["-machine", "q35", "-accel", accel, "-cpu",
            accel === "kvm" ? "host" : threads === 2 ? "qemu64,+rdrand,topoext=on" : "qemu64,+rdrand",
            "-m", "64M", "-smp", `${cpus},sockets=1,cores=${cpus / threads},threads=${threads}`,
            "-nodefaults", "-monitor", "none", "-nic", "none", "-no-reboot",
            "-device", "isa-debug-exit,iobase=0xf4,iosize=4", "-kernel", image, "-display", "none", "-serial", "stdio"];
    return new Promise((resolve, reject) => {
        const child = spawn(isEmu ? emu : qemu, args, { stdio: [isEmu ? "ignore" : "pipe", "pipe", "pipe"] });
        const start = [], end = [];
        let output = "", stderr = "", failure, sent = 0, cursor = 0;
        const timer = setTimeout(() => {
            failure = new Error("guest exceeded 20 seconds");
            child.kill("SIGKILL");
        }, 20000);
        child.on("error", err => { failure = err; });
        child.stdin?.on("error", err => { failure ??= err; });
        child.stderr.setEncoding("utf8").on("data", chunk => { stderr += chunk; });
        child.stdout.setEncoding("utf8").on("data", chunk => {
            output += chunk;
            if (isEmu) return;
            let at;
            while ((at = output.indexOf(prompt, cursor)) !== -1) {
                const now = process.hrtime.bigint();
                cursor = at + prompt.length;
                if (sent) end[sent - 1] = now;
                if (sent < commands.length) {
                    start[sent] = now;
                    child.stdin.write(`${commands[sent++]}\n`);
                }
            }
        });
        child.on("close", (status, signal) => {
            clearTimeout(timer);
            output = output.replaceAll("\r", "");
            if (failure || status !== (isEmu ? 0 : 33) || (!isEmu && sent !== commands.length) ||
                !output.includes(`Online CPUs: ${cpus}\n`) ||
                !output.includes("kernel: init exited 0; all allocated pages reclaimed")) {
                reject(new Error(`${backend} ${cpus}/${threads}: ${failure ?? signal ?? status}\n${output}\n${stderr}`));
                return;
            }
            resolve({ output, start, end });
        });
    });
}

function estimatedIdleTicks(rows, cpus) {
    if (cpus === 1) return 0;
    const changes = rows.flatMap(r => [
        [r.queued, 1, 0], [r.assigned, -1, r.cpu ? 1 : 0], [r.end, 0, r.cpu ? -1 : 0],
    ]).sort(([a], [b]) => a - b);
    let pending = 0, busy = 0, previous = 0, idle = 0;
    for (const [at, queuedDelta, busyDelta] of changes) {
        if (pending && busy < cpus - 1) idle += at - previous;
        pending += queuedDelta;
        busy += busyDelta;
        previous = at;
    }
    return idle;
}

async function trial(backend, policy, cpus, threads, shape, repetition) {
    const handoff = shape === "handoff";
    const iterations = handoff ? [300000, 2000000, 500000, 500000] : workloads[shape];
    const seeds = iterations.map((_, i) => 0xfedcb000 + repetition * 16 + i);
    const fg = handoff ? 1000000 : shape === "mixed" ? 2 * work : 0;
    const commands = ["cpuinfo",
        ...iterations.map((n, i) => `schedbench part ${n} ${seeds[i]} &`),
        ...(handoff ? [`schedbench fg ${fg} 42`] : fg ? [probe, probe, probe, `schedbench fg ${fg} 42`, probe, probe] : []),
        ...iterations.map((_, i) => `wait ${i + 1}`),
        ...iterations.map((_, i) => `schedbench result ${i + 1}`), "exit"];
    const { output, start, end } = await guest(backend, policies[policy], cpus, threads, commands);
    try {
        assert.deepEqual([...output.matchAll(/^exit status (\d+)$/gm)].map(m => Number(m[1])),
            Array(iterations.length).fill(0), "expected all waits to succeed");
        assert(output.includes(`Online physical cores: ${cpus / threads}\n`) &&
            (cpus === 1 || output.includes(`Threads per core: ${threads}\n`)), "wrong SMT topology");
        assert.deepEqual([...output.matchAll(/^background job (\d+) started$/gm)].map(m => Number(m[1])),
            iterations.map((_, i) => i + 1), "expected all jobs to be accepted");
        const matches = [...output.matchAll(/^schedbench: result (\d+(?: \d+){7})$/gm)];
        assert.equal(matches.length, iterations.length, "missing or duplicated samples");
        const absolute = matches.map(m => m[1].split(" ").map(BigInt));
        const origin = absolute.reduce((at, row) => row[3] < at ? row[3] : at, absolute[0][3]);
        const ticks = at => Number(at - origin);
        const rows = absolute.map(([id, cpu, promoted, queued, assigned, started, ended, check], i) => {
            assert.equal(id, BigInt(i + 1));
            assert(cpu < BigInt(cpus), `bad placement: job ${id} on CPU ${cpu}`);
            assert(promoted === 0n || (promoted === 1n && cpu > 0n && policy === "ready"), "bad promotion");
            assert(queued <= assigned && assigned <= started && started < ended, `bad timestamps: job ${id}`);
            assert.equal(Number(check), checksum(iterations[i], seeds[i]), `bad checksum: job ${id}`);
            return { id: Number(id), cpu: Number(cpu), promoted: Number(promoted), iterations: iterations[i],
                queued: ticks(queued), assigned: ticks(assigned), start: ticks(started), end: ticks(ended),
                checksum: Number(check) };
        });
        let foreground;
        const probes = [], shellNs = [];
        if (fg) {
            const indices = commands.flatMap((cmd, i) => cmd.startsWith("schedbench fg ") ? [i] : []);
            const responses = [...output.matchAll(/^schedbench: fg (\d+) (\d+) (\d+)$/gm)];
            assert.equal(responses.length, indices.length, "missing foreground responses");
            for (const [at, [, begin, finish, check]] of responses.entries()) {
                const i = indices[at], short = commands[i] === probe;
                assert.equal(Number(check), short ? checksum(1, 43) : checksum(fg, 42), "bad foreground checksum");
                const sample = { start: ticks(BigInt(begin)), end: ticks(BigInt(finish)) };
                assert(sample.end > sample.start, "bad foreground timestamps");
                if (!short) foreground = sample;
                else {
                    const loaded = rows.some(r => r.queued <= sample.start && sample.start < r.end);
                    probes.push({ ...sample, loaded });
                    if (loaded && backend === "qemu") shellNs.push(Number(end[i] - start[i]));
                }
            }
        }
        const wallNs = backend === "qemu" ? Number(end[commands.lastIndexOf(`wait ${iterations.length}`)] - start[1]) : null;
        return { backend, policy, cpus, threads, shape, repetition, rows, wallNs, shellNs, foreground, probes,
            idleTicks: estimatedIdleTicks(rows, cpus), makespanTicks: Math.max(...rows.map(r => r.end)),
            apJobs: rows.filter(r => r.cpu).length, promotions: rows.filter(r => r.promoted).length };
    } catch (error) {
        throw new Error(`${backend} ${policy} ${cpus}/${threads} ${shape}: ${error.message}\n${output}`, { cause: error });
    }
}

function nth(values, q) {
    return values.length ? [...values].sort((a, b) => a - b)[Math.ceil(q * values.length) - 1] : null;
}

function summary(rows) {
    const first = rows[0], med = f => nth(rows.map(f), 0.5);
    const iterations = first.rows.reduce((total, row) => total + row.iterations, 0);
    const wait = rows.flatMap(x => x.rows.map(r => r.start - r.queued));
    const shell = rows.flatMap(x => x.shellNs);
    const cpu = Array(first.cpus).fill(0);
    for (const x of rows) for (const r of x.rows) cpu[r.cpu] += r.iterations;
    return {
        backend: first.backend, policy: first.policy, cpus: first.cpus, threads: first.threads,
        shape: first.shape, mIterPerSec: first.wallNs === null ? null : med(x => iterations * 1000 / x.wallNs),
        makespanTicks: med(x => x.makespanTicks), waitP50Ticks: nth(wait, 0.50), waitP99Ticks: nth(wait, 0.99),
        idlePctApprox: med(x => 100 * x.idleTicks / x.makespanTicks),
        cpuIterations: cpu, apJobs: med(x => x.apJobs), promotions: rows.reduce((n, x) => n + x.promotions, 0),
        shellP50Ns: nth(shell, 0.50), shellP99Ns: nth(shell, 0.99),
        shellSamples: shell.length,
        foregroundTicks: first.foreground ? med(x => x.foreground.end - x.foreground.start) : null,
        overlappingRuns: rows.filter(x => x.foreground &&
            x.rows.some(r => r.start < x.foreground.end && x.foreground.start < r.end)).length,
    };
}

const data = [], summaries = [];
const handoff = {};
for (const backend of engines) {
    const errors = await guest(backend, baseline, 1, 1, [
        "cpuinfo", "schedbench part 0 42", "schedbench result 99", "exit",
    ]);
    assert(errors.output.includes(`usage: ${usage}`) && errors.output.includes("exit status 2") &&
        errors.output.includes("schedbench: no completed sample for job") && errors.output.includes("exit status 1"),
        `${backend}: expected invalid input and missing sample to fail`);
    if (backend === "emu") {
        const a = await trial(backend, "baseline", 2, 1, "handoff", 0);
        const b = await trial(backend, "ready", 2, 1, "handoff", 0);
        for (const x of [a, b]) {
            const [first, queued] = x.rows;
            assert(first.cpu === 1 && queued.queued < first.end, "fixture did not queue work behind AP job");
            assert(x.foreground.start < first.end && first.end < x.foreground.end,
                "fixture did not complete AP work during foreground execution");
        }
        assert.equal(a.rows[1].cpu, 0, "baseline must fall back to the boot CPU");
        assert(b.rows[1].cpu === 1 && b.rows[1].promoted && b.rows[1].assigned >= b.rows[0].end,
            "candidate did not hand the oldest unstarted job to the freed AP");
        handoff.emu = { baseline: a, ready: b };
        console.log("PASS: deterministic AP handoff while the boot CPU runs foreground work");
    } else {
        const batch = [];
        for (let i = 0; i < runs; i++) {
            for (const policy of i % 2 ? ["ready", "baseline"] : ["baseline", "ready"])
                batch.push(await trial(backend, policy, 2, 1, "handoff", i));
        }
        handoff.qemu = batch;
        const promoted = batch.reduce((n, x) => n + x.promotions, 0);
        console.log(`qemu 2/1 handoff: ${promoted} pre-start transfers in ${runs} candidate runs`);
    }
    for (const [cpus, threads] of topologies) {
        for (const shape of Object.keys(workloads)) {
            const batch = [];
            for (let i = 0; i < (backend === "emu" ? 1 : runs); i++) {
                for (const policy of i % 2 ? ["ready", "baseline"] : ["baseline", "ready"])
                    batch.push(await trial(backend, policy, cpus, threads, shape, i));
            }
            data.push(...batch);
            for (const policy of Object.keys(policies)) {
                const s = summary(batch.filter(x => x.policy === policy));
                summaries.push(s);
                console.log(`${backend} ${cpus}/${threads} ${shape} ${policy}: ` +
                    `${s.mIterPerSec === null ? "" : `${s.mIterPerSec.toFixed(1)} Miter/s, `}` +
                    `${(s.makespanTicks / 1e6).toFixed(2)}M guest ticks, ` +
                    `queue p50/p99 ${(s.waitP50Ticks / 1e6).toFixed(2)}/${(s.waitP99Ticks / 1e6).toFixed(2)}M ticks, ` +
                    `idle/queued ~${s.idlePctApprox.toFixed(1)}%, AP jobs ${s.apJobs}, promoted ${s.promotions}` +
                    (s.shellP99Ns === null ? "" : `, shell p50/p99 ${(s.shellP50Ns / 1e6).toFixed(2)}/${(s.shellP99Ns / 1e6).toFixed(2)} ms (n=${s.shellSamples})`));
            }
        }
    }
}
if (resultsPath) {
    writeFileSync(resultsPath, `${JSON.stringify({
        host: { platform: process.platform, arch: process.arch, release: release() },
        args: { qemuRuns: runs, work, accel }, summaries, handoff, data,
    }, null, 2)}\n`, { flag: "wx" });
}

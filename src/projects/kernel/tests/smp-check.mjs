import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";

const [seconds, qemu, ...original] = process.argv.slice(2);
const duration = Number(seconds);
assert(qemu && Number.isInteger(duration) && duration > 0 && duration <= 600);
const prompt = "greenfield> ";
for (const cpus of [1, 4]) {
    const teardowns = cpus === 4 ? 16 : 0;
    const commands = ["meminfo", "cpuinfo", "smpprobe fault", "smpprobe guard", "smpprobe",
        ...Array(teardowns).fill("smpprobe teardown"), "bench_parallel --quick",
        "bench_stream --quick", "cpuinfo", "meminfo", "shutdown"];
    const args = [...original];
    args[args.indexOf("-smp") + 1] = `${cpus},sockets=1,cores=${cpus},threads=1`;
    const child = spawn(qemu, args, { stdio: ["pipe", "pipe", "inherit"],
        signal: AbortSignal.timeout(duration * 1000) });
    let output = "", cursor = 0, index = 0, failure;
    child.stdin.on("error", err => { failure ??= err; });
    child.stdout.setEncoding("utf8").on("data", chunk => {
        output += chunk.replaceAll("\r", "");
        while (index < commands.length) {
            const at = output.indexOf(prompt, cursor);
            if (at < 0) break;
            cursor = at + prompt.length;
            child.stdin.write(`${commands[index++]}\n`);
        }
    });
    try {
        assert.equal((await once(child, "close"))[0], 33);
        assert.ifError(failure);
        assert.equal(index, commands.length);
        assert.match(output, /smpprobe fault\nexit status 134/);
        assert.match(output, /smpprobe guard\nexit status 142/);
        assert.match(output, cpus === 1 ? /smpprobe: PASS single-CPU/ : /smpprobe: PASS pinned CPU/);
        assert.equal((output.match(/^smpprobe: teardown workers running$/gm) ?? []).length, teardowns);
        assert.match(output, new RegExp(`# parallel .*requested_workers=${cpus}\\b`));
        assert.match(output, new RegExp(`# stream .*requested_workers=${cpus}\\b`));
        const workers = name => [...output.matchAll(new RegExp(`^${name},\\d+,${cpus},(\\d+),`, "gm"))]
            .map(match => Number(match[1]));
        assert(workers("compute_parallel").some(n => n >= Math.min(cpus, 2)));
        assert(workers("ordered_stream_call").some(n => n >= Math.min(cpus, 2)));
        assert.equal((output.match(/^exit status /gm) ?? []).length, 2, output);
        const free = [...output.matchAll(/^MemFree: (\d+) KiB$/gm)];
        assert.equal(free.length, 2);
        assert.equal(free[0][1], free[1][1], "thread or VM pages leaked");
        assert.match(output, /all allocated pages reclaimed/);
        const bkl = [...output.matchAll(/^CPU (\d+) BKL acquisitions: (\d+) spins: (\d+)$/gm)];
        assert.equal(bkl.length, 2 * cpus);
        for (let i = 0; i < cpus; i++) {
            const [, beforeCpu, beforeAcquires, beforeSpins] = bkl[i];
            const [, afterCpu, afterAcquires, afterSpins] = bkl[cpus + i];
            assert.equal(Number(beforeCpu), i);
            assert.equal(Number(afterCpu), i);
            assert(BigInt(afterAcquires) > BigInt(beforeAcquires), `no BKL activity on CPU ${i}`);
            assert(BigInt(afterSpins) >= BigInt(beforeSpins), `BKL spins decreased on CPU ${i}`);
            if (cpus === 1) assert.equal(afterSpins, "0");
            console.log(`CPU ${i}: ${BigInt(afterAcquires) - BigInt(beforeAcquires)} BKL acquisitions, ` +
                `${BigInt(afterSpins) - BigInt(beforeSpins)} spins during SMP checks`);
        }
        console.log(`PASS: ${cpus} CPUs, thread teardown and fault isolation, VM stress, bench_parallel and bench_stream`);
    } catch (error) {
        throw new Error(output, { cause: error });
    } finally {
        if (child.exitCode === null && child.signalCode === null) child.kill("SIGKILL");
    }
}

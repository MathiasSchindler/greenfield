import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";

const [seconds, qemu, ...original] = process.argv.slice(2);
const duration = Number(seconds);
assert(qemu && Number.isInteger(duration) && duration > 0 && duration <= 600);
const accel = process.env.KERNEL_SMP_ACCEL ?? "tcg";
assert(["tcg", "kvm"].includes(accel), "KERNEL_SMP_ACCEL must be tcg or kvm");
const stressValue = process.env.KERNEL_SMP_STRESS ?? "1";
assert(/^\d+$/.test(stressValue) && Number(stressValue) <= 64,
    "KERNEL_SMP_STRESS must be a whole number in 0..64");
const stress = Number(stressValue);
const smpArg = original.indexOf("-smp") + 1;
const requested = /^(\d+),sockets=1,cores=(\d+),threads=(\d+)$/.exec(original[smpArg]);
assert(smpArg > 0 && requested, "missing QEMU SMP topology");
const max = Number(requested[1]), smt = Number(requested[3]);
const topologies = [[1, 1], [4, 1]];
if (smt > 1 && max / smt > 4) topologies.push([max / smt, 1]);
if (max > 4 || smt > 1) topologies.push([max, smt]);
const prompt = "greenfield> ";
for (const [cpus, threads] of topologies) {
    const teardowns = cpus === 4 ? 16 : cpus > 4 ? 4 : 0;
    const stressRuns = cpus > 1 ? stress : 0;
    const commands = ["meminfo", "cpuinfo", "smpprobe fault", "smpprobe guard", "smpprobe", "smpprobe futex",
        ...(cpus > 1 ? ["smpprobe preempt"] : []),
        ...Array(teardowns).fill("smpprobe teardown"),
        ...Array.from({ length: stressRuns }, () => ["smpprobe stress", "smpprobe stress fault"]).flat(),
        "bench_parallel --quick",
        "bench_stream --quick", "cpuinfo", "meminfo", "shutdown"];
    const args = [...original];
    args[smpArg] = `${cpus},sockets=1,cores=${cpus / threads},threads=${threads}`;
    if (cpus > 4) args[args.indexOf("-m") + 1] = "256M";
    const cpuArg = args.indexOf("-cpu") + 1;
    const cpu = accel === "kvm" ? "host" : args[cpuArg].replace(",topoext=on", "");
    args[cpuArg] = threads > 1 ? `${cpu},topoext=on` : cpu;
    if (accel === "kvm") args[args.indexOf("-machine") + 1] = "q35,accel=kvm";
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
        const vm = /^smpprobe: VM churn ticks=(\d+) AP local changes=(\d+) AP BKL acquisitions=(\d+)$/m.exec(output);
        assert(vm && Number(vm[1]) > 0, "missing VM churn sample");
        const vmBkl = process.env.KERNEL_VM_BKL === "1";
        assert(cpus > 1 && !vmBkl ? Number(vm[2]) > 0 : Number(vm[2]) === 0, "unexpected VM lock path");
        console.log(JSON.stringify({ cpus, vmChurnTicks: Number(vm[1]), apLocalVmChanges: Number(vm[2]),
            apVmBklAcquisitions: Number(vm[3]), vm: vmBkl ? "bkl" : "space-lock" }));
        const futex = /^smpprobe: futex calls=(\d+) ticks=([1-9]\d*)$/m.exec(output);
        assert(futex && Number(futex[1]) === cpus * 40000, "incomplete futex workload");
        const handoffs = /^smpprobe: AP futex round trips=(\d+) ticks=([1-9]\d*)$/m.exec(output);
        assert(handoffs && Number(handoffs[1]) === Math.floor((cpus - 1) / 2) * 256, "incomplete AP handoffs");
        assert.match(output, new RegExp(`^Online CPUs: ${cpus}$`, "m"));
        if (threads > 1) assert.match(output, new RegExp(`^Threads per core: ${threads}$`, "m"));
        console.log(`${accel}, ${cpus / threads} cores x ${threads} threads: ${futex[1]} futex calls in ` +
            `${futex[2]} TSC ticks`);
        if (cpus > 1) console.log(`${handoffs[1]} AP futex round trips in ${handoffs[2]} TSC ticks`);
        if (cpus > 1) {
            assert.match(output, /^smpprobe: AP renewed and switched workers without the BKL$/m);
            console.log("PASS: lone-worker quantum renewal and FIFO switches with zero AP BKL acquisitions");
        }
        assert.equal((output.match(/^smpprobe: teardown workers running$/gm) ?? []).length, teardowns);
        assert.equal((output.match(/^smpprobe: stress handoffs complete; exiting with live workers$/gm) ?? []).length,
            stressRuns);
        assert.equal((output.match(/^smpprobe: stress handoffs complete; faulting worker\nexit status 134$/gm) ?? []).length,
            stressRuns);
        assert.match(output, new RegExp(`# parallel .*requested_workers=${cpus}\\b`));
        assert.match(output, new RegExp(`# stream .*requested_workers=${cpus}\\b`));
        const workers = name => [...output.matchAll(new RegExp(`^${name},\\d+,${cpus},(\\d+),`, "gm"))]
            .map(match => Number(match[1]));
        assert(workers("compute_parallel").some(n => n >= Math.min(cpus, 2)));
        assert(workers("ordered_stream_call").some(n => n >= Math.min(cpus, 2)));
        assert.equal((output.match(/^exit status /gm) ?? []).length, 2 + stressRuns, output);
        const free = [...output.matchAll(/^MemFree: (\d+) KiB$/gm)];
        assert.equal(free.length, 2);
        assert.equal(free[0][1], free[1][1], "thread or VM pages leaked");
        assert.match(output, /all allocated pages reclaimed/);
        const bkl = [...output.matchAll(/^CPU (\d+) BKL acquisitions: (\d+) spins: (\d+) futex fast waits: (\d+) wakes: (\d+) native wakes: (\d+) AP parks: (\d+) renewals: (\d+) switches: (\d+) stops: (\d+) contended: (\d+) wait ticks: (\d+)$/gm)];
        assert.equal(bkl.length, 2 * cpus);
        let nativeWakes = 0n, apWakes = 0n, apParks = 0n, apStops = 0n, totalContended = 0n;
        for (let i = 0; i < cpus; i++) {
            const [, beforeCpu, beforeAcquires, beforeSpins, beforeWaits, beforeWakes, beforeNative, beforeParks] = bkl[i];
            const [, afterCpu, afterAcquires, afterSpins, afterWaits, afterWakes, afterNative, afterParks] = bkl[cpus + i];
            const acquisitions = BigInt(afterAcquires) - BigInt(beforeAcquires);
            const spins = BigInt(afterSpins) - BigInt(beforeSpins);
            const contended = BigInt(bkl[cpus + i][11]) - BigInt(bkl[i][11]);
            const waitTicks = BigInt(bkl[cpus + i][12]) - BigInt(bkl[i][12]);
            totalContended += contended;
            const stops = BigInt(bkl[cpus + i][10]) - BigInt(bkl[i][10]);
            assert(i ? stops >= BigInt(teardowns) : stops === 0n, `missing local teardown stops on CPU ${i}`);
            apStops += stops;
            const native = BigInt(afterNative) - BigInt(beforeNative);
            const parks = BigInt(afterParks) - BigInt(beforeParks);
            nativeWakes += native;
            apParks += parks;
            assert(i ? parks > 0n : parks === 0n, `unexpected AP parking activity on CPU ${i}`);
            if (i) apWakes += native;
            assert.equal(Number(beforeCpu), i);
            assert.equal(Number(afterCpu), i);
            assert(acquisitions >= 0n, `BKL acquisition count regressed on CPU ${i}`);
            assert(contended >= 0n && contended <= acquisitions && spins >= contended,
                `inconsistent BKL contention counters on CPU ${i}`);
            assert(contended ? waitTicks > 0n : waitTicks === 0n && spins === 0n,
                `inconsistent BKL wait timing on CPU ${i}`);
            assert(BigInt(afterWaits) - BigInt(beforeWaits) >= 20000n, `wait fast path missed on CPU ${i}`);
            assert(BigInt(afterWakes) - BigInt(beforeWakes) >= 20000n, `wake fast path missed on CPU ${i}`);
            console.log(`CPU ${i}: ${acquisitions} BKL acquisitions, ${contended} contended, ` +
                `${spins} spins, ${waitTicks} wait ticks during SMP checks`);
        }
        assert(cpus > 1 ? totalContended > 0n : totalContended === 0n, "unexpected BKL contention");
        if (cpus > 1) assert(nativeWakes > 0n, "no native futex wakes bypassed the BKL");
        if (cpus > 2) assert(apWakes > 0n, "no AP woke another native worker without the BKL");
        console.log(`${nativeWakes} futex calls woke native workers without the BKL (${apWakes} on APs)`);
        console.log(`${apParks} AP futex parks bypassed the BKL`);
        if (cpus > 1) console.log(`${apStops} AP stops bypassed the BKL`);
        if (stressRuns) console.log(`PASS: ${2 * stressRuns} mixed teardown runs; all guest pages reclaimed`);
        console.log(`PASS: ${cpus} CPUs, thread teardown and fault isolation, VM stress, bench_parallel and bench_stream`);
    } catch (error) {
        throw new Error(output, { cause: error });
    } finally {
        if (child.exitCode === null && child.signalCode === null) child.kill("SIGKILL");
    }
}

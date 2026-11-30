import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";

const [seconds, qemu, ...args] = process.argv.slice(2);
const duration = Number(seconds);
assert(Number.isInteger(duration) && duration > 0 && duration <= 600);
const signal = AbortSignal.timeout(duration * 1000);
const withMemory = args.slice();
const memory = withMemory.indexOf("-m");
const smp = withMemory.indexOf("-smp");
const machine = withMemory.indexOf("-machine");
assert(memory >= 0 && smp >= 0 && machine >= 0);
const large = process.env.KERNEL_MEMORY_ABOVE_16G === "1";
withMemory[memory + 1] = large ? "17G" : "5G";
withMemory[smp + 1] = "4,sockets=1,cores=4,threads=1";
withMemory[machine + 1] += ",max-ram-below-4g=256M";

const prompt = "greenfield> ";
const commands = [
    ["meminfo", []],
    ["memprobe fault", ["exit status 134"]],
    ["memprobe", ["memprobe: touched 1 GiB and reused pages across a 7 GiB reservation"]],
    ["queryprobe large", ["queryprobe: search ran on distinct secondary CPUs",
        "queryprobe: immutable snapshot, isolated page fault, timeout, and worker replacement verified"]],
    ["queryprobe fault", ["exit status 142"]],
    ["queryprobe", ["queryprobe: search ran on distinct secondary CPUs",
        "queryprobe: immutable snapshot, isolated page fault, timeout, and worker replacement verified"]],
    ["meminfo", []],
    ["shutdown", ["shutdown: powering off guest", "kernel: shutdown complete; all allocated pages reclaimed"]],
];
const guest = spawn(qemu, withMemory, { stdio: ["pipe", "pipe", "inherit"], signal });
let output = "", cursor = 0, index = 0, fault;
guest.on("error", err => { fault ??= err; });
guest.stdin.on("error", err => { fault ??= err; });
guest.stdout.setEncoding("utf8").on("data", chunk => {
    output += chunk.replaceAll("\r", "");
    while (index < commands.length) {
        const found = output.indexOf(prompt, cursor);
        if (found < 0) break;
        cursor = found + prompt.length;
        guest.stdin.write(commands[index++][0] + "\n");
    }
});

try {
    const [exit] = await once(guest, "close");
    if (fault) throw fault;
    assert.equal(exit, 33);
    assert.equal(index, commands.length);
    const memory = [];
    const transcript = output.replace(
        /^MemTotal: (\d+) KiB\nMemFree: (\d+) KiB\nMemUsed: (\d+) KiB\nMemAbove4GiB: (\d+) KiB\nMemPeakUsed: (\d+) KiB\nMemAllocFailures: 0\nMemQuarantined: 0 KiB\n/gm,
        (_, ...fields) => { memory.push(fields.slice(0, 5).map(Number)); return ""; });
    assert.match(transcript, /^kernel: x2?APIC active; legacy PIC masked\nkernel: calibrated local APIC one-shot timer ready\n/);
    assert.equal(transcript.replace(/^kernel: x2?APIC active;[^\n]*\n|^kernel: calibrated local APIC[^\n]*\n|^kernel: SMAP self-test passed: blocked an unguarded user read\n/gm, ""), [
        "kernel: SMP verified 4 CPUs", "kernel: x86-64 booted", "init: starting shell",
        ...commands.flatMap(([command, lines]) => [prompt + command, ...lines]), "",
    ].join("\n"));
    assert.equal(memory.length, 2);
    const [[total, free, used, high, initialPeak], after] = memory;
    assert(high > 4 * 1024 * 1024 && high <= total && total === free + used);
    if (large) assert(total > 16 * 1024 * 1024, "physical memory is still capped at 16 GiB");
    assert.deepEqual(after.slice(0, 4), memory[0].slice(0, 4));
    assert(after[4] >= used + 1024 * 1024 && after[4] > initialPeak && after[4] <= total);
    console.log("PASS: GiB-scale memory above 4 GiB, user fault isolation, AP query recovery, and owner teardown");
} finally {
    if (guest.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
    process.stdout.write(output);
}

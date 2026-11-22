import assert from "node:assert/strict";
import { spawn } from "node:child_process";

const [timeout, seconds, cpus, ...qemu] = process.argv.slice(2);
const prompt = "greenfield> ";
const secondary = Number(cpus) - 1;
const probeCpu = index => secondary ? 1 + index % secondary : 0;
const boot = [
    ...(Number(cpus) > 1 ? [`kernel: SMP verified ${cpus} CPUs`] : []),
    "kernel: x86-64 booted",
    "init: starting shell",
];
const names = Array.from({length: 16}, (_, i) => `f${i}`);
const groups = [names.slice(0, 7), names.slice(7, 14), names.slice(14)];
const files = [
    ["ls"],
    ["touch note"],
    ["ls", "note"],
    ['echo "hello world" > note'],
    ["touch note"],
    ["cat note", "hello world"],
    ["echo plain text", "plain text"],
    ["echo replacement>note"],
    ["cat note", "replacement"],
    ["rm note"],
    ["ls"],
    ["cat note", "file not found", "exit status 1"],
    ["touch ../outside", "invalid file name", "exit status 1"],
    ["echo broken >", "invalid command syntax"],
    ...groups.map(group => ["touch " + group.join(" ")]),
    ["touch extra", "RAM filesystem full", "exit status 1"],
    ["echo full > extra", "cannot redirect: RAM filesystem full"],
    ["ls", ...names],
    ...groups.map(group => ["rm " + group.join(" ")]),
    ["echo keep > saved"],
    ["shutdown", "shutdown: powering off guest", "kernel: shutdown complete; all allocated pages reclaimed"],
];
const exitCommands = [
    "help\r\n", "missing\n", "init\n", "shell\n", "shutdown extra\n", "x".repeat(65) + "\n",
    ...Array(4).fill("probe\n"), "cat saved\n", "shutdown &\n", "cpuburn 300 &\n",
    "jobs\n", "echo responsive\n", "cpuburn 850\n", "jobs\n", "wait\n",
    "jobs\n", "cpuburn 250 &\n", "wait\n", "exit\n",
];
const exitTranscript = [
    ...boot,
    prompt + "help",
    "commands: help, ls, echo, cat, touch, rm, probe, shutdown, exit",
    "hardware: lspci, lsusb, meminfo, cpuinfo",
    "network: dhcp, dig, ping, traceroute, netcat",
    "scheduler: cpuburn [ms] &, docs &, jobs, wait [JOB_ID]",
    prompt + "missing",
    "cannot run command",
    prompt + "init",
    "cannot run command",
    prompt + "shell",
    "cannot run command",
    prompt + "shutdown extra",
    "cannot run command",
    prompt + "x".repeat(64),
    "command too long",
    ...Array.from({ length: 4 }, (_, i) => [
        prompt + "probe", `probe: hello from ring 3 on CPU ${probeCpu(i)}`, "exit status 7",
    ]).flat(),
    prompt + "cat saved",
    "file not found",
    "exit status 1",
    prompt + "shutdown &",
    "command cannot run in background",
    prompt + "cpuburn 300 &",
    "background job 1 started",
    prompt + "jobs",
    "job 1: running",
    prompt + "echo responsive",
    "responsive",
    prompt + "cpuburn 850",
    "exit status 10",
    prompt + "jobs",
    `job 1: exit status ${10 + probeCpu(5)}`,
    ...(secondary ? [] : ["background job was time-sliced"]),
    prompt + "wait",
    `exit status ${10 + probeCpu(5)}`,
    prompt + "jobs",
    "no background job",
    prompt + "cpuburn 250 &",
    "background job 2 started",
    prompt + "wait",
    `exit status ${10 + probeCpu(7)}`,
    prompt + "exit",
    "init: shell exited",
    "kernel: init exited 0; all allocated pages reclaimed",
];

const jobTable = [
    ["cpuburn 300 &", "background job 1 started"],
    ["cpuburn invalid &", "background job 2 started"],
    ["wait 2", "exit status 2"],
    ["wait", `exit status ${secondary ? 11 : 10}`],
    ["wait 2", "no background job"],
    ["wait 4294967296", "usage: wait [JOB_ID]"],
    ...Array.from({ length: 8 }, (_, i) => ["cpuburn invalid &", `background job ${i + 3} started`]),
    ["cpuburn invalid &", "background job table full; run wait"],
    ["wait 10", "exit status 2"],
    ["cpuburn invalid &", "background job 11 started"],
    ["wait 10", "no background job"],
    ["wait 11", "exit status 2"],
    ["exit", "init: shell exited", "kernel: init exited 0; all allocated pages reclaimed"],
];

function check(commands, transcript, guestArgs = qemu) {
    return new Promise((resolve, reject) => {
        const child = spawn(timeout, [seconds, ...guestArgs], { stdio: ["pipe", "pipe", "inherit"] });
        let output = "", at = 0, next = 0, failure;
        child.on("error", err => { failure = err; });
        child.stdin.on("error", err => { failure = err; });
        child.stdout.setEncoding("utf8");
        child.stdout.on("data", chunk => {
            output += chunk.replaceAll("\r", "");
            while (next < commands.length) {
                const found = output.indexOf(prompt, at);
                if (found < 0) break;
                at = found + prompt.length;
                child.stdin.write(commands[next++]);
            }
        });
        child.on("close", (status, signal) => {
            process.stdout.write(output);
            if (failure || status !== 33 || next !== commands.length) {
                reject(new Error("unexpected serial shell transcript or guest exit: " +
                    (failure ?? signal ?? status)));
                return;
            }
            try {
                if (typeof transcript === "function") transcript(output);
                else assert.equal(output, transcript.join("\n") + "\n");
                resolve();
            } catch (error) { reject(error); }
        });
    });
}

await check(files.map(([line]) => line + "\n"), [
    ...boot, ...files.flatMap(([line, ...output]) => [prompt + line, ...output]),
]);
await check(exitCommands, exitTranscript);
await check(["meminfo\n", "probe fault\n", "meminfo\n", "probe\n", "probe invalid\n", "exit\n"], output => {
    const memory = [...output.matchAll(/^MemFree: (\d+) KiB$/gm)];
    assert.equal(memory.length, 2);
    assert.equal(memory[0][1], memory[1][1], "probe fault leaked committed pages");
    assert.match(output, /^greenfield> probe fault\nprobe: expecting a page fault on decommitted memory\nexit status 142\ngreenfield> meminfo$/m);
    assert(output.includes(`greenfield> probe\nprobe: hello from ring 3 on CPU ${probeCpu(1)}\nexit status 7\n`));
    assert.match(output, /^greenfield> probe invalid\nusage: probe \[fault\]\nexit status 1$/m);
    assert.match(output, /all allocated pages reclaimed/);
});
await check(jobTable.map(([line]) => line + "\n"), [
    ...boot, ...jobTable.flatMap(([line, ...output]) => [prompt + line, ...output]),
]);
await check(["lspci\n", "lsusb\n", "meminfo\n", "cpuinfo\n", "lspci extra\n", "exit\n"], output => {
    assert.match(output, /^00:00\.0 8086:29c0 class=060000 rev=[0-9a-f]{2}$/m);
    assert.match(output, /^lsusb: no USB devices enumerated by Greenfield$/m);
    assert.match(output, /^MemTotal: [1-9]\d* KiB$/m);
    assert.match(output, /^MemAbove4GiB: 0 KiB$/m);
    assert.match(output, new RegExp(`^Online CPUs: ${cpus}$`, "m"));
    assert(!output.includes("Firmware CPUs:"));
    assert.match(output, /^usage: lspci$/m);
    assert.match(output, /all allocated pages reclaimed/);
});
const lowMemoryQemu = [...qemu];
lowMemoryQemu[lowMemoryQemu.indexOf("-m") + 1] = "2560K";
await check(["echo keep > saved\n", "docs > saved\n", "docs\n", "cat saved\n", "probe\n", "exit\n"], [
    ...boot,
    prompt + "echo keep > saved",
    prompt + "docs > saved",
    "cannot run command: out of physical memory",
    prompt + "docs",
    "cannot run command: out of physical memory",
    prompt + "cat saved",
    "keep",
    prompt + "probe",
    "probe: FAIL vm/commit",
    "exit status 1",
    prompt + "exit",
    "init: shell exited",
    "kernel: init exited 0; all allocated pages reclaimed",
], lowMemoryQemu);
console.log("PASS: userland commands, RAM filesystem, non-persistence, and guest shutdown");
console.log("PASS: probe page fault isolated to userland with no memory leak, and commit failure named");
console.log("PASS: multiple jobs, selected and oldest waits, capacity, and task record reuse");
console.log("PASS: failed launches under physical memory pressure reclaimed pages and kept redirection targets intact");

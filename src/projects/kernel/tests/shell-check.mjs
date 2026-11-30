import assert from "node:assert/strict";
import { spawn } from "node:child_process";

const [timeout, seconds, cpus, threads, ...qemu] = process.argv.slice(2);
const prompt = "greenfield> ";
const cpuArg = qemu.indexOf("-cpu") + 1;
const cpuFeatures = qemu[cpuArg].split(",");
const apicLine = `kernel: ${cpuFeatures.includes("+x2apic") ? "x2APIC" : "xAPIC"} active; legacy PIC masked`;
const timerLine = "kernel: calibrated local APIC one-shot timer ready";
const smapLine = "kernel: SMAP self-test passed: blocked an unguarded user read";
const secondary = Number(cpus) - 1;
const probeCpu = index => secondary ? 1 + index % secondary : 0;
const boot = [
    apicLine, timerLine,
    ...(Number(cpus) > 1 ? [`kernel: SMP verified ${cpus} CPUs`] : []),
    ...(cpuFeatures.includes("+smap") ? [smapLine] : []),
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
    "commands: help, ls, echo, cat, touch, rm, cp, edit, probe, shutdown, reboot, exit",
    "hardware: lspci, rtl8168, lsusb, meminfo, cpuinfo, dmesg, uptime",
    "network: netinfo, dhcp, dig, ping, traceroute, netcat",
    "scheduler: ps, top, cpuburn [ms] &, docs &, jobs, wait [JOB_ID], time COMMAND",
    "editing: clear the screen with clear; Tab completes; Up/Down recall; Ctrl+R searches",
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

const psHeader = "PID PPID JOB CPU STATE RUN_MS PRIVATE_KIB RESERVED_KIB SHARED_KIB PREEMPT EXIT READY_MS MAX_READY_MS BLOCK_MS AP_TICKS COMMAND";
const processRow = (text, name) => text.split("\n").find(line => line.split(" ")[15] === name)?.split(" ");

function check(commands, transcript, guestArgs = qemu, exit = 33) {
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
            if (failure || status !== exit || next !== commands.length) {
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

const noEntropy = [...qemu];
noEntropy[cpuArg] = "qemu64,-rdrand,-rdseed";
await check([], ["kernel: no working hardware entropy source"], noEntropy, 35);
await check(files.map(([line]) => line + "\n"), [
    ...boot, ...files.flatMap(([line, ...output]) => [prompt + line, ...output]),
]);
await check(exitCommands, exitTranscript);
await check(["cpuburn 1500 &\n", "ps\n", "ps 1\n", "top 2 150\n", "cpuburn invalid &\n",
    "top 2 100\n", "ps\n", "wait 2\n", "ps\n", "wait 1\n", "cpuinfo\n", "ps 999999\n", "top 0\n", "exit\n"], output => {
    const first = output.split(`${prompt}ps\n${psHeader}\n`)[1]?.split(prompt)[0];
    assert.match(first ?? "", /^1 0 - 0 child \d+ \d+ 0 0 0 - 0 0 \d+ - init$/m);
    assert.match(first, /^\d+ 1 - 0 child \d+ \d+ 0 0 0 - \d+ \d+ \d+ - shell$/m);
    const job = /^\d+ \d+ 1 (\d+) (ready|running) (\d+|- )/.exec(first.split("\n").find(line => line.endsWith(" cpuburn")) ?? "");
    assert(job, first);
    assert.equal(Number(job[1]), secondary ? 1 : 0);
    const filtered = output.split(`${prompt}ps 1\n${psHeader}\n`)[1]?.split(prompt)[0];
    assert.equal(filtered?.trim().split("\n").length, 1, filtered);
    assert.match(filtered, /^1 0 - 0 child .* init\n$/);
    const samples = output.split(`${prompt}top 2 150\n`)[1]?.split(prompt)[0];
    assert.match(samples ?? "", /top sample 1[\s\S]*top sample 2/);
    const second = samples.split("top sample 2\n")[1];
    const monitor = processRow(second, "top");
    assert(Number(monitor?.[13]) >= 145, second);
    assert(Number(monitor[11]) < Number(monitor[13]), second);
    const burn = processRow(second, "cpuburn");
    assert(burn, second);
    if (secondary) {
        assert.deepEqual(burn.slice(2, 6), ["1", "1", "running", "-"]);
        assert.deepEqual(burn.slice(11, 15), ["0", "0", "0", "-"]);
        assert.equal(burn[16], "-");
        assert.match(output, /^AP 1 completed busy ticks: [1-9]\d* clock errors: 0$/m);
    }
    else {
        assert(Number(burn[16]) > 0 && Number(burn[16]) <= 100, second);
        assert(Number(burn[11]) >= Number(burn[12]) && Number(burn[12]) > 0, second);
        assert.equal(burn[13], "0");
        assert(second.split("\n")[1].includes(" cpuburn "), second);
    }
    const displays = output.split(`${prompt}ps\n${psHeader}\n`);
    const finished = displays[2].split("\n").find(line => line.endsWith(" cpuburn") && line.split(" ")[2] === "2");
    assert.match(finished ?? "", /^\d+ \d+ 2 \d+ done (?:-|\d+) 0 0 0 \d+ 2 \d+ \d+ 0 (?:-|\d+) cpuburn$/);
    if (Number(finished.split(" ")[3]) > 0) assert(Number(finished.split(" ")[14]) > 0, finished);
    assert.doesNotMatch(displays[3].split(prompt)[0], /^\d+ \d+ 2 \d+ /m);
    assert.match(output, /ps: process not found\nexit status 1/);
    assert.match(output, /usage: top .*\nexit status 2/);
});
console.log("PASS: ps and top separate ready and blocked time and retain completed AP ticks");
await check([
    "ec\tfirst\n",
    "echo draft\x1b[A\x1b[B\n",
    "\x1b[A\x1b[A\n",
    "echo axc\x1b[D\x1b[D\x1b[3~b\x1b[F!\n",
    "echo discard\x03",
    "echo original > sample\n",
    "cat sam\t\n",
    'echo "quoted text" > sam\t\n',
    "cat sam\t\n",
    "history\n",
    "ls\t\x03exit\n",
], output => {
    assert.match(output, /greenfield> echo first\nfirst\n/);
    assert.match(output, /\ndraft\ngreenfield> echo draft\b.*\nfirst\n/);
    assert.match(output, /\nabc!\ngreenfield> echo discard\^C\ngreenfield> /);
    assert.match(output, /greenfield> cat sample \noriginal\n/);
    assert.match(output, /greenfield> cat sample \nquoted text\n/);
    assert.match(output, /greenfield> history\necho first\necho draft\necho first\necho abc!\n/);
    assert.match(output, /greenfield> ls\nls  lspci  lsusb\ngreenfield> ls\^C\ngreenfield> exit\n/);
});
const payload = "x".repeat(52);
const historyEntries = Array.from({ length: 32 }, (_, i) => `echo entry${i}\n`);
await check([
    "touch abcd\n", `echo ${payload} > abc\t\n`, "cat abcd\n",
    ...historyEntries, historyEntries.at(-1), "history\n", "exit\n",
], output => {
    assert(output.includes(`greenfield> echo ${payload} > abcd\ngreenfield> cat abcd\n${payload}\n`));
    assert(output.includes(prompt + "history\n" + historyEntries.slice(1).join("") + "history\n" + prompt + "exit\n"));
});
await check(["meminfo\n", "probe fault\n", "meminfo\n", "probe\n", "probe invalid\n", "exit\n"], output => {
    const memory = [...output.matchAll(/^MemFree: (\d+) KiB$/gm)];
    assert.equal(memory.length, 2);
    assert.equal(memory[0][1], memory[1][1], "probe fault leaked committed pages");
    assert.match(output, /^greenfield> probe fault\nprobe: expecting a page fault on decommitted memory\nexit status 142\ngreenfield> meminfo$/m);
    assert(output.includes(`greenfield> probe\nprobe: hello from ring 3 on CPU ${probeCpu(1)}\nexit status 7\n`));
    assert.match(output, /^greenfield> probe invalid\nusage: probe \[-v\] \[--quick\] \| probe fault\nexit status 1$/m);
    assert.match(output, /all allocated pages reclaimed/);
});
const capacityAt = jobTable.findIndex(([line]) => line === "wait 10");
await check([...jobTable.slice(0, capacityAt), ["ps"], ...jobTable.slice(capacityAt)]
    .map(([line]) => line + "\n"), output => {
    const start = output.indexOf(`${prompt}ps\n${psHeader}\n`);
    const end = output.indexOf(prompt, start + prompt.length);
    assert(start >= 0 && end > start);
    assert.match(output.slice(start, end), /^Jobs: 8\/8 peak 8 full 1$/m);
    assert.equal(output.slice(0, start) + output.slice(end),
        [...boot, ...jobTable.flatMap(([line, ...lines]) => [prompt + line, ...lines])].join("\n") + "\n");
});
await check(["lspci\n", "lsusb\n", "meminfo\n", "cpuinfo\n", "lspci extra\n", "rtl8168\n", "exit\n"], output => {
    assert.match(output, /^00:00\.0 8086:29c0 class=060000 rev=[0-9a-f]{2} driver=unclaimed$/m);
    assert.match(output, /^lsusb: no USB devices enumerated by Greenfield$/m);
    assert.match(output, /^MemTotal: [1-9]\d* KiB$/m);
    assert.match(output, /^MemAbove4GiB: 0 KiB$/m);
    assert.match(output, new RegExp(`^Online CPUs: ${cpus}$`, "m"));
    if (threads === "2") {
        assert.match(output, /^Threads per core: 2$/m);
        assert.match(output, new RegExp(`^Online physical cores: ${Number(cpus) / 2}$`, "m"));
    }
    assert(output.includes(`\nOnline APIC IDs: ${Array.from({length: Number(cpus)}, (_, i) => i).join(" ")}\n`));
    assert(!output.includes("Firmware CPUs:"));
    assert.match(output, /^usage: lspci$/m);
    assert.match(output, /^greenfield> rtl8168\nrtl8168: no Realtek 10ec:8168 Ethernet controller found\nexit status 1$/m);
    assert.match(output, /all allocated pages reclaimed/);
});
if (secondary > 4) {
    const commands = Array(secondary).fill("probe --quick\n");
    await check(["meminfo\n", ...commands, "meminfo\n", "exit\n"], output => {
        const probes = [...output.matchAll(/^probe: hello from ring 3 on CPU (\d+)\nexit status 7$/gm)];
        assert.deepEqual(probes.map(match => Number(match[1])), commands.map((_, i) => probeCpu(i)));
        const free = [...output.matchAll(/^MemFree: (\d+) KiB$/gm)].map(match => match[1]);
        assert.equal(free.length, 2);
        assert.equal(free[0], free[1], "secondary CPU jobs leaked pages");
        assert.match(output, /all allocated pages reclaimed/);
    });
    console.log(`PASS: ring-3 work and page reclamation on all ${secondary} secondary CPUs`);
}
const lowMemoryQemu = [...qemu];
lowMemoryQemu[lowMemoryQemu.indexOf("-m") + 1] = "3104K";
lowMemoryQemu[lowMemoryQemu.indexOf("-smp") + 1] = "1";
await check(["echo keep > saved\n", "docs > saved\n", "docs\n", "cat saved\n", "probe\n", "meminfo\n", "exit\n"], output => {
    const start = output.indexOf(`${prompt}meminfo\n`);
    const end = output.indexOf(prompt, start + prompt.length);
    const metrics = output.slice(start, end);
    assert.match(metrics, /^MemAllocFailures: 3$/m);
    const used = Number(/^MemUsed: (\d+) KiB$/m.exec(metrics)?.[1]);
    const peak = Number(/^MemPeakUsed: (\d+) KiB$/m.exec(metrics)?.[1]);
    assert(peak > used, metrics);
    assert.equal(output.slice(0, start) + output.slice(end), [
    ...boot.filter(line => !line.startsWith("kernel: SMP verified")),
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
    ].join("\n") + "\n");
}, lowMemoryQemu);
await check([
    "help cat\n", "edit note\r\none\r\ntwo\r\n.save\r\n", "cp note new\n", "echo three >> ne\t\n",
    "edit new\n.clear\nchanged\n.quit\n", "edit new > new\n", "ls -l\n", "cat -n new\n",
    "rm -i note new\r\nn\r\ny\r\n", "ls -l\n", "dmesg\n",
    "uptime\n", "time echo elapsed-test\n", "netinfo\n", "probe -v\n", "probe --quick -v\n",
    "echo reverse-first\n", "echo reverse-second\n", "\x12reverse\x12\nclear\nexit\n",
], output => {
    assert.match(output, /help cat\ncat \[-n\] FILE \.\.\. \(-n numbers lines\)\n/);
    assert.match(output, /edit> \.save\nedit: saved\n/);
    assert.match(output, /echo three >> new \n/);
    assert.match(output, /edit> \.quit\nedit: discarded\n/);
    assert.match(output, /edit new > new\ncannot run command\ngreenfield> ls -l\n8 note\n14 new\n/);
    assert.match(output, /ls -l\n8 note\n14 new\n/);
    assert.match(output, /cat -n new\n1  one\n2  two\n3  three\n/);
    assert.match(output, /remove note\? \[y\/N\] \nremove new\? \[y\/N\] \ngreenfield> ls -l\n8 note\ngreenfield> /);
    assert.match(output, /dmesg\n(?:\[\d+\.\d{3} ms\] .*\n)*\[\d+\.\d{3} ms\] kernel: x86-64 booted\n/);
    assert.match(output, /uptime: \d+ ms\n/);
    assert.match(output, /time echo elapsed-test\nelapsed-test\nelapsed: \d+ ms\n/);
    assert.match(output, /netinfo\ndriver: none \(no PCI network device\)\nlink: unknown\nIPv4: not configured\ninterrupts: 0\n/);
    assert.match(output, /probe -v\nprobe: PASS startup .*\nprobe: PASS VM .*\nprobe: PASS syscall checks\n/);
    assert.match(output, /probe --quick -v\nprobe: PASS startup .*\nprobe: SKIP VM \(--quick\)\nprobe: PASS syscall checks\nprobe: hello .*\nexit status 7\n/);
    assert.match(output, /greenfield> echo reverse-first\nreverse-first\ngreenfield> clear\n\x1b\[2J\x1b\[Hgreenfield> exit\n/);
});
await check(["reboot\n"], output => {
    assert.match(output, /greenfield> reboot\nreboot: requesting system reset\n$/);
}, qemu, 0);
console.log("PASS: userland commands, RAM filesystem, non-persistence, and guest shutdown");
console.log("PASS: shell command and file completion, history recall, and cursor editing");
console.log("PASS: probe page fault isolated to userland with no memory leak, and commit failure named");
console.log("PASS: multiple jobs, selected and oldest waits, capacity, and task record reuse");
console.log("PASS: failed launches under physical memory pressure reclaimed pages and kept redirection targets intact");
console.log("PASS: utilities, file editing, reverse history search, timing, diagnostics and system reset");

import { execFileSync, spawn } from "node:child_process";
import { writeFileSync } from "node:fs";
import { release } from "node:os";

const [runsArg, secondsArg, results, qemu, ...args] = process.argv.slice(2);
const runs = Number(runsArg), seconds = Number(secondsArg);
if (!Number.isInteger(runs) || runs < 1 || runs > 200 ||
    !Number.isInteger(seconds) || seconds < 1 || seconds > 600) {
    throw new Error("expected KERNEL_BOOT_RUNS in 1..200 and KERNEL_TIMEOUT in 1..600 seconds");
}

const phases = ["long_mode_entry", "serial_init", "memory_map_and_paging", "before_clock_calibration",
    "clock_calibration", "before_ap_startup", "ap_startup", "remaining_cpu_setup",
    "page_check_and_init_elf", "init_to_shell_elf", "shell_to_prompt"];
const prompt = "greenfield> ";
const mark = /^boot-timing: ([\da-f]{16}(?: [\da-f]{16})*)\r?\n/m;

function boot() {
    const start = process.hrtime.bigint();
    return new Promise((resolve, reject) => {
        const child = spawn(qemu, args, { stdio: ["pipe", "pipe", "inherit"] });
        let output = "", wall, stamps, failure;
        const deadline = setTimeout(() => {
            failure = new Error(`QEMU exceeded ${seconds}s`);
            child.kill("SIGKILL");
        }, seconds * 1000);
        child.on("error", err => { failure = err; });
        child.stdin.on("error", err => { failure ??= err; });
        child.stdout.setEncoding("utf8");
        child.stdout.on("data", chunk => {
            const now = process.hrtime.bigint();
            output += chunk;
            if (wall === undefined && output.includes(prompt)) wall = now - start;
            const timing = !stamps && output.match(mark);
            if (timing) {
                stamps = timing[1].split(" ").map(hex => BigInt("0x" + hex));
                child.stdin.end("exit\n");
            }
        });
        child.on("close", (status, signal) => {
            clearTimeout(deadline);
            if (failure || status !== 33 || wall === undefined || stamps?.length !== phases.length + 1 ||
                stamps.some((n, i) => i && n < stamps[i - 1])) {
                reject(new Error(`boot measurement failed (${failure ?? signal ?? status}):\n${output}`));
                return;
            }
            const deltas = stamps.slice(1).map((n, i) => n - stamps[i]);
            resolve([wall, stamps.at(-1) - stamps[0], ...deltas]);
        });
    });
}

const version = execFileSync(qemu, ["--version"], { encoding: "utf8", timeout: 5000 }).split("\n")[0];
console.log(`${version}; host ${process.platform}/${process.arch} ${release()}`);
console.log(`${runs} sequential boots; host elapsed time and guest TSC ticks`);
const samples = [];
for (let i = 0; i < runs; i++) samples.push(await boot());

function percentiles(column) {
    const values = samples.map(row => row[column]).sort((a, b) => a < b ? -1 : a > b ? 1 : 0);
    return [0.5, 0.95].map(p => values[Math.ceil(p * runs) - 1]);
}
const wall = percentiles(0).map(ns => (Number(ns) / 1e6).toFixed(3));
console.log(`host launch to prompt (ms): p50 ${wall[0]}, p95 ${wall[1]}`);
for (const [i, name] of ["guest_entry_to_prompt", ...phases].entries()) {
    const [p50, p95] = percentiles(i + 1);
    console.log(`${name} (TSC ticks): p50 ${p50}, p95 ${p95}`);
}

if (results) {
    const fields = ["run", "host_prompt_ns", "guest_entry_to_prompt_ticks", ...phases.map(p => p + "_ticks")];
    const csv = [fields.join(","), ...samples.map((row, i) => [i + 1, ...row].join(","))].join("\n") + "\n";
    writeFileSync(results, csv, { flag: "wx" });
    console.log(`Raw samples: ${results}`);
}

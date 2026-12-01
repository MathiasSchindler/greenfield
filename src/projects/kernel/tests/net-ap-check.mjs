import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { createServer } from "node:net";
import { setTimeout as delay } from "node:timers/promises";
import { ethernetFrame, ipv4Packet } from "./network-wire.mjs";

const [seconds, qemu, ...args] = process.argv.slice(2);
const duration = Number(seconds);
assert(qemu && Number.isInteger(duration) && duration > 0 && duration <= 600);
const signal = AbortSignal.timeout(duration * 1000);
const mac = Buffer.of(2, 0, 0, 0, 0, 1), guestMac = Buffer.of(2, 0, 0, 0, 0, 2);
const ip = 0x0a000202, guestIp = 0x0a00020f, port = 19000, workers = 3, rounds = 24;
const compete = process.env.KERNEL_NET_AP_COMPETE === "1";
const fifo = process.env.KERNEL_NET_WAKE_FIFO === "1";
const fixture = createServer().listen(0, "127.0.0.1");
await once(fixture, "listening", { signal });
const connected = once(fixture, "connection", { signal });
const smp = args.indexOf("-smp");
assert(smp >= 0);
args[smp + 1] = "4,sockets=1,cores=4,threads=1";
const guest = spawn(qemu, [...args, "-netdev",
    `stream,id=gf,addr.type=inet,addr.host=127.0.0.1,addr.port=${fixture.address().port}`,
    "-device", "virtio-net-pci,netdev=gf,disable-legacy=on,mac=02:00:00:00:00:02",
], { signal, stdio: ["pipe", "pipe", "inherit"] });
const exited = once(guest, "close");
let output = "", failure, wire;
guest.stdout.setEncoding("utf8").on("data", chunk => { output += chunk.replaceAll("\r", ""); });
guest.stdin.on("error", err => { failure ??= err; });

function request(cpu, sequence) {
    const udp = Buffer.alloc(10);
    udp.writeUInt16BE(17001, 0);
    udp.writeUInt16BE(port + cpu, 2);
    udp.writeUInt16BE(udp.length, 4);
    udp[8] = sequence;
    udp[9] = cpu;
    return ethernetFrame(guestMac, mac, 0x0800, ipv4Packet(ip, guestIp, 17, udp));
}

async function until(test, label, timeout = 250) {
    const deadline = performance.now() + timeout;
    while (!test()) {
        if (failure || guest.exitCode !== null) throw failure ?? new Error("guest exited early");
        if (performance.now() >= deadline) throw new Error(`waiting for ${label}`);
        await delay(1, undefined, { signal });
    }
}

try {
    [wire] = await connected;
    wire.setNoDelay(true);
    wire.on("error", err => { failure ??= err; });
    let input = Buffer.alloc(0), seq = 0, started = 0;
    const got = new Set(), samples = [];
    wire.on("data", chunk => {
        try {
            input = Buffer.concat([input, chunk]);
            while (input.length >= 4) {
                const len = input.readUInt32BE(0);
                assert(len >= 14 && len <= 1514);
                if (input.length < len + 4) break;
                const frame = input.subarray(4, len + 4);
                input = input.subarray(len + 4);
                if (frame.length < 44 || frame[23] !== 17) continue;
                const cpu = frame[43];
                assert(cpu >= 1 && cpu <= workers && !got.has(cpu));
                assert.equal(frame.readUInt16BE(34), port + cpu);
                assert.equal(frame.readUInt16BE(36), 17001);
                assert.equal(frame[42], seq);
                got.add(cpu);
                samples.push(performance.now() - started);
            }
        } catch (error) { failure ??= error; }
    });
    await until(() => output.includes("greenfield> "), "shell", 5000);
    guest.stdin.write(compete ? "netprobe ap-rx-busy\n" : "netprobe ap-rx\n");
    await until(() => output.includes("AP receive burst ready\n"), "AP listeners", 5000);
    const prefix = Buffer.concat(Array.from({ length: 10 }, () => request(0, 0)));
    for (; seq < rounds; seq++) {
        await delay(2, undefined, { signal });
        got.clear();
        started = performance.now();
        wire.write(Buffer.concat([prefix, ...Array.from({ length: workers }, (_, i) => request(i + 1, seq))]));
        try {
            await until(() => got.size === workers, `replies in round ${seq}`);
        } catch (error) {
            throw new Error(`CPUs that replied in round ${seq}: ${[...got].join(", ") || "none"}`, { cause: error });
        }
    }
    await until(() => /AP receive burst complete\ngreenfield> /.test(output), "AP burst completion");
    const stats = /AP receive handoffs=(\d+) repolls=(\d+)\n/.exec(output);
    assert(stats && Number(stats[1]) > 0, "no remote waiter was made runnable by RX delivery");
    assert(Number(stats[2]) > 0, "no pinned receiver repolled its queued descriptors immediately");
    if (compete) {
        const wakes = /CPU 2 wakes=(\d+) preferred=(\d+) mean_ns=(\d+) max_ns=(\d+)\n/.exec(output);
        assert(wakes && Number(wakes[1]) > 0, "no RX wake latency samples");
        assert(fifo ? Number(wakes[2]) === 0 : Number(wakes[2]) > 0, "unexpected RX preference count");
        console.log(JSON.stringify({ policy: fifo ? "fifo" : "bounded-rx-preference", samples: Number(wakes[1]),
            preferred: Number(wakes[2]), meanWaitNs: Number(wakes[3]), maxWaitNs: Number(wakes[4]) }));
    }
    guest.stdin.end("shutdown\n");
    assert.equal((await exited)[0], 33);
    assert.ifError(failure);
    assert.match(output, /all allocated pages reclaimed/);
    samples.sort((a, b) => a - b);
    console.log(JSON.stringify({ requests: samples.length, apWorkers: workers,
        handoffs: Number(stats[1]), repolls: Number(stats[2]),
        p50Ms: +samples[Math.ceil(samples.length * 0.50) - 1].toFixed(2),
        p99Ms: +samples[Math.ceil(samples.length * 0.99) - 1].toFixed(2) }));
    console.log("PASS: three pinned AP listeners shared one Virtio receive queue");
} catch (error) {
    throw new Error(`${error}\n${output}`, { cause: error });
} finally {
    if (guest.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
    wire?.destroy();
    fixture.close();
    await exited.catch(() => {});
}

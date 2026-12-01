import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { createServer } from "node:net";
import { setTimeout as delay } from "node:timers/promises";
import { checksum, ethernetFrame, ipv4Packet, tcpSegment } from "./network-wire.mjs";

const [seconds, qemu, ...args] = process.argv.slice(2);
const duration = Number(seconds);
assert(qemu && Number.isInteger(duration) && duration > 0 && duration <= 600);
const mac = Buffer.of(2, 0, 0, 0, 0, 1), guestMac = Buffer.of(2, 0, 0, 0, 0, 2);
const ip = 0x0a000202, guestIp = 0x0a00020f, port = 18443;
const ip6 = Buffer.from("20010db8000000000000000000000002", "hex");
const guestIp6 = Buffer.from("20010db800000000000000000000000f", "hex");
const request = Buffer.from("GET /health HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
const topology = args.indexOf("-smp");
assert(topology >= 0);
args[topology + 1] = "4,sockets=1,cores=4,threads=1";

function ipv6Checksum(protocol, payload) {
    const meta = Buffer.alloc(8);
    meta.writeUInt32BE(payload.length);
    meta[7] = protocol;
    return checksum(ip6, guestIp6, meta, payload);
}

function frame6(protocol, payload) {
    const header = Buffer.alloc(40);
    header[0] = 0x60;
    header.writeUInt16BE(payload.length, 4);
    header[6] = protocol;
    header[7] = 64;
    ip6.copy(header, 8);
    guestIp6.copy(header, 24);
    return ethernetFrame(guestMac, mac, 0x86dd, Buffer.concat([header, payload]));
}

async function check(workers) {
    const signal = AbortSignal.timeout(duration * 1000);
    const fixture = createServer().listen(0, "127.0.0.1");
    await once(fixture, "listening", { signal });
    const connected = once(fixture, "connection", { signal });
    const guest = spawn(qemu, [...args, "-netdev",
        `stream,id=gf,addr.type=inet,addr.host=127.0.0.1,addr.port=${fixture.address().port}`,
        "-device", "virtio-net-pci,netdev=gf,disable-legacy=on,mac=02:00:00:00:00:02",
    ], { signal, stdio: ["pipe", "pipe", "inherit"] });
    const exited = once(guest, "close");
    let output = "", failure, wire;
    guest.stdout.setEncoding("utf8").on("data", chunk => { output += chunk.replaceAll("\r", ""); });
    guest.stdin.on("error", err => { failure ??= err; });
    const flows = new Map(), samples = [], counts = Array(4).fill(0);
    const flowId = (ipv6, source) => (ipv6 ? 65536 : 0) + source;
    const cpuIds = [1, 2, 3, 0].slice(0, workers);

    function frame(f, flags, data = Buffer.alloc(0)) {
        const tcp = tcpSegment(ip, guestIp, f.port, port, f.seq + (flags === 2 ? 0 : 1),
            flags === 2 ? 0 : f.remote + 1, flags, 32768, data, 1460);
        if (!f.ipv6) return ethernetFrame(guestMac, mac, 0x0800, ipv4Packet(ip, guestIp, 6, tcp));
        tcp.writeUInt16BE(0, 16);
        tcp.writeUInt16BE(ipv6Checksum(6, tcp), 16);
        return frame6(6, tcp);
    }

    function quoted(f) {
        const icmp = Buffer.alloc(8 + f.quote.length);
        icmp[0] = f.ipv6 ? 2 : 3;
        icmp[1] = f.ipv6 ? 0 : 4;
        icmp.writeUInt32BE(f.ipv6 ? 1280 : 1200, 4);
        f.quote.copy(icmp, 8);
        icmp.writeUInt16BE(f.ipv6 ? ipv6Checksum(58, icmp) : checksum(icmp), 2);
        return f.ipv6 ? frame6(58, icmp) : ethernetFrame(guestMac, mac, 0x0800, ipv4Packet(ip, guestIp, 1, icmp));
    }

    function receive(p) {
        const type = p.readUInt16BE(12), ipv6 = type === 0x86dd;
        const header = ipv6 ? 40 : (p[14] & 15) * 4;
        if (p.length < 14 + header + 20 ||
            (ipv6 ? p[20] !== 6 : (type !== 0x0800 || p[23] !== 6))) return;
        const tcp = p.subarray(14 + header, 14 + (ipv6 ? header + p.readUInt16BE(18) : p.readUInt16BE(16)));
        if (tcp.readUInt16BE(0) !== port) return;
        const f = flows.get(flowId(ipv6, tcp.readUInt16BE(2)));
        assert(f, "reply to an unregistered flow");
        const flags = tcp[13], seq = tcp.readUInt32BE(4);
        assert(!(flags & 4), "unexpected TCP reset");
        if (flags & 2) {
            assert(flags & 16);
            assert.equal(tcp.readUInt32BE(8), f.seq + 1);
            if (f.synacks) assert.equal(seq, f.remote, "SYN retry was steered to a different worker");
            f.remote = seq;
            f.quote = Buffer.from(p.subarray(14, 14 + header + 8));
            f.synacks++;
            return;
        }
        assert(f.started && !f.done, "duplicate or premature HTTP response");
        assert.equal(seq, (f.remote + 1) >>> 0);
        assert.equal(tcp.readUInt32BE(8), f.seq + 1 + request.length);
        const text = tcp.subarray((tcp[12] >> 4) * 4).toString("ascii");
        const match = /^HTTP\/1\.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n([0-3])\n$/.exec(text);
        assert(match, text);
        const cpu = Number(match[1]);
        assert(cpuIds.includes(cpu));
        counts[cpu]++;
        samples.push(performance.now() - f.started);
        f.done = true;
    }

    async function until(test, label, timeout = 1000) {
        const deadline = performance.now() + timeout;
        while (!test()) {
            if (failure || guest.exitCode !== null) throw failure ?? new Error("guest exited early");
            if (performance.now() >= deadline) throw new Error(`waiting for ${label}`);
            await delay(1, undefined, { signal });
        }
        assert.ifError(failure);
    }

    try {
        [wire] = await connected;
        wire.setNoDelay(true);
        wire.on("error", err => { failure ??= err; });
        let input = Buffer.alloc(0);
        wire.on("data", chunk => {
            try {
                input = Buffer.concat([input, chunk]);
                while (input.length >= 4) {
                    const len = input.readUInt32BE(0);
                    assert(len >= 14 && len <= 1514);
                    if (input.length < len + 4) break;
                    receive(input.subarray(4, len + 4));
                    input = input.subarray(len + 4);
                }
            } catch (error) { failure ??= error; }
        });
        await until(() => output.includes("greenfield> "), "shell", 5000);
        guest.stdin.write(`netprobe shared ${workers}\n`);
        if (workers > 1) {
            await until(() => output.includes("shared listener incomplete\n"), "partially joined group");
            for (let i = 0; i < 8; i++) {
                const f = { ipv6: Boolean(i & 1), port: 17000 + i, seq: 1000 + i, synacks: 0 };
                flows.set(flowId(f.ipv6, f.port), f);
                wire.write(frame(f, 2));
            }
            await delay(75, undefined, { signal });
            assert([...flows.values()].every(f => !f.synacks), "listener accepted traffic before all workers joined");
            const udp = Buffer.of(0x42, 0x69, 0x48, 0x0c, 0, 9, 0, 0, "g".charCodeAt(0));
            wire.write(ethernetFrame(guestMac, mac, 0x0800, ipv4Packet(ip, guestIp, 17, udp)));
        }
        await until(() => output.includes("shared listener ready\n"), "complete group");
        const begin = performance.now();
        for (let first = 0; first < 128; first += 4) {
            const batch = Array.from({ length: 4 }, (_, n) =>
                ({ ipv6: Boolean(n & 1), port: 20000 + Math.floor((first + n) / 2),
                    seq: 100000 + (first + n) * 1000, synacks: 0 }));
            for (const f of batch) flows.set(flowId(f.ipv6, f.port), f);
            const syn = Buffer.concat(batch.map(f => frame(f, 2)));
            wire.write(syn);
            await until(() => batch.every(f => f.synacks === 1), `SYN batch ${first}`);
            wire.write(syn);
            await until(() => batch.every(f => f.synacks === 2), `retransmitted SYN batch ${first}`);
            wire.write(Buffer.concat(batch.map(quoted)));
            const data = Buffer.concat(batch.map(f => frame(f, 24, request)));
            for (const f of batch) f.started = performance.now();
            wire.write(data);
            await until(() => batch.every(f => f.done), `HTTP batch ${first}`);
        }
        const elapsed = performance.now() - begin;
        await until(() => /shared replies complete\ngreenfield> /.test(output), "worker exit");
        guest.stdin.write("netprobe fault\n");
        await until(() => /netprobe fault\n(?:kernel: virtio-net [^\n]+\n)?exit status 134\ngreenfield> /.test(output),
            "exclusive rebind after teardown");
        guest.stdin.end("shutdown\n");
        assert.equal((await exited)[0], 33);
        assert.ifError(failure);
        assert.match(output, /all allocated pages reclaimed/);
        assert.equal(samples.length, 128);
        for (const id of cpuIds) assert(counts[id] > 0, `CPU ${id} served no flows`);
        samples.sort((a, b) => a - b);
        const percentile = p => +samples[Math.ceil(samples.length * p) - 1].toFixed(2);
        console.log(JSON.stringify({ workers, counts, requests: samples.length,
            fixtureRequestsPerSecond: Math.round(samples.length * 1000 / elapsed),
            p50Ms: percentile(0.5), p99Ms: percentile(0.99) }));
    } catch (error) {
        throw new Error(`${error}\n${output}`, { cause: error });
    } finally {
        if (guest.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
        wire?.destroy();
        fixture.close();
        await exited.catch(() => {});
    }
}

for (const workers of [1, 2, 4]) await check(workers);
console.log("PASS: fixed same-port TCP groups preserve flow affinity and serve HTTP on every worker");

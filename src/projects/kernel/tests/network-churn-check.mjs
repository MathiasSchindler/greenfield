import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { createSocket } from "node:dgram";
import { once } from "node:events";
import { mkdtemp, rm, rmdir, writeFile } from "node:fs/promises";
import { createConnection, createServer } from "node:net";
import { createInterface } from "node:readline";
import { setTimeout as delay } from "node:timers/promises";
import { ethernetFrame, ipv4Packet, tcpSegment } from "./network-wire.mjs";

const [seconds, engine, ...args] = process.argv.slice(2);
const useEmu = engine === "--emu";
const duration = Number(seconds);
assert(engine && (!useEmu || args.length === 2) && Number.isInteger(duration) && duration > 0 && duration <= 600);
const deadline = AbortSignal.timeout(duration * 1000);
const loopback = "127.0.0.1", ip = 0x0a070001, guestIp = 0x0a07002c, serverPort = 9002;
const mac = Buffer.of(2, 0, 0, 0, 0, 1), empty = Buffer.alloc(0);
const SYN = 2, ACK = 16, FIN = 1, RST = 4, PSH = 8;
const fastStart = process.env.KERNEL_TCP_FAST_START === "1";
const loadOnly = process.env.KERNEL_CHURN_LOAD === "1";
const largePools = process.env.KERNEL_TCP_LARGE_POOLS === "1";
const gndLoops = Number(process.env.KERNEL_GND_LATENCY || 0);
assert([0, 1, 2, 4].includes(gndLoops) && !(gndLoops && (useEmu || loadOnly || largePools)));
assert(!loadOnly || !useEmu, "the 600 requests/s load gate requires QEMU");
const now = () => performance.now(), round = ms => Math.round(ms * 100) / 100;
const flows = new Map(), missing = "/network-churn-fixture-missing";
const assets = ["/", "/edit.wasm", "/visual.mjs"];
const rates = useEmu ? [25, 100] : [25, 100, 250];
let wire, udp, guestMac, guest, exited, failure, qmpDir, output = "", nextPort = 40000;
const fixture = createServer(socket => {
    wire = socket;
    socket.setNoDelay(true);
    let input = empty;
    socket.on("data", chunk => {
        try {
            input = Buffer.concat([input, chunk]);
            while (input.length >= 4) {
                const len = input.readUInt32BE(0);
                assert(len >= 14 && len <= 1514);
                if (input.length < len + 4) break;
                receive(input.subarray(4, len + 4));
                input = input.subarray(len + 4);
            }
        } catch (error) {
            wireFailure(error);
        }
    });
    socket.on("error", err => { failure ??= err; });
});

function wireFailure(error) {
    failure ??= error;
    guest?.kill("SIGKILL");
}

function transmit(frame) {
    if (udp) udp.send(frame.subarray(4), error => { if (error) wireFailure(error); });
    else wire.write(frame);
}

function send(f, flags, bytes = empty) {
    const data = tcpSegment(ip, guestIp, f.port, serverPort, f.seq, f.ack, flags, f.window ?? 32768, bytes, 1460);
    f.seq = (f.seq + bytes.length + Number(!!(flags & (SYN | FIN)))) >>> 0;
    transmit(ethernetFrame(guestMac, mac, 0x0800, ipv4Packet(ip, guestIp, 6, data)));
}

function closePeer(f) {
    if (!f.localFin) {
        f.localFin = true;
        send(f, FIN | ACK);
    }
}

function receive(frame) {
    const type = frame.readUInt16BE(12);
    if (type === 0x0806 && frame.length >= 42) {
        const arp = frame.subarray(14, 42);
        const from = frame.subarray(6, 12);
        guestMac = Buffer.from(from);
        if (arp.readUInt16BE(6) !== 1 || arp.readUInt32BE(24) !== ip) return;
        const reply = Buffer.from(arp);
        reply.writeUInt16BE(2, 6);
        arp.copy(reply, 18, 8, 18);
        mac.copy(reply, 8);
        reply.writeUInt32BE(ip, 14);
        transmit(ethernetFrame(from, mac, 0x0806, reply));
        return;
    }
    if (type !== 0x0800 || frame.length < 54 || frame[23] !== 6) return;
    const tcp = frame.subarray(14 + (frame[14] & 15) * 4, 14 + frame.readUInt16BE(16));
    if (tcp.readUInt16BE(0) !== serverPort) return;
    const f = flows.get(tcp.readUInt16BE(2));
    if (!f) return;
    const flags = tcp[13], seq = tcp.readUInt32BE(4);
    if (flags & RST) { f.reset = true; return; }
    if (flags & SYN) {
        assert(flags & ACK);
        assert.equal(tcp.readUInt32BE(8), f.initial + 1);
        f.synReplies = (f.synReplies ?? 0) + 1;
        if (!f.open) {
            f.ack = (seq + 1) >>> 0;
            f.open = true;
        }
        if (!f.unconfirmed) send(f, ACK);
        return;
    }
    const bytes = tcp.subarray((tcp[12] >> 4) * 4), relative = (f.ack - seq) | 0;
    if (f.localFin && tcp.readUInt32BE(8) === f.seq) f.finAck = true;
    if (!bytes.length && !(flags & FIN)) return;
    if (f.holdAck && bytes.length && relative >= bytes.length && relative <= f.data.length) {
        const start = f.data.length - relative;
        assert.deepEqual(bytes, f.data.subarray(start, start + bytes.length), "retransmit changed response bytes");
        if (relative === bytes.length && bytes.length === 5) f.retriedTail = true;
    }
    if (relative >= 0 && relative <= bytes.length) {
        const newBytes = bytes.subarray(relative);
        f.ack = (f.ack + newBytes.length + Number(!!(flags & FIN))) >>> 0;
        if (newBytes.length) {
            f.data = Buffer.concat([f.data, newBytes]);
            assert(f.data.length < 196608);
            const header = f.data.indexOf("\r\n\r\n");
            if (header >= 0) {
                const text = f.data.subarray(0, header).toString("ascii");
                const length = Number(/^Content-Length: (\d+)\r?$/im.exec(text)?.[1]);
                const status = Number(/^HTTP\/1\.1 (\d{3})/.exec(text)?.[1]);
                assert(Number.isInteger(length) && Number.isInteger(status), text);
                if (f.data.length === header + 4 + length)
                    f.response = { status, body: f.data.subarray(header + 4), at: now() };
            }
        }
        if (flags & FIN) {
            f.remoteFin ??= now();
            if (!f.stallFin && !f.localFin) { closePeer(f); return; }
        }
    }
    if (f.holdAt && f.data.length >= f.holdAt) f.holdAck = true;
    if (!f.holdAck && !(f.holdFinAck && (flags & FIN))) send(f, ACK);
}

class FixtureTimeout extends Error {}

async function until(test, label, ms = 1000) {
    const end = now() + ms;
    while (!test()) {
        if (failure || guest.exitCode !== null) throw failure ?? new Error("guest exited early");
        if (now() >= end) throw new FixtureTimeout(label);
        await delay(1, undefined, { signal: deadline });
    }
}

async function readBkl() {
    const start = output.length;
    guest.stdin.write("cpuinfo\n");
    let end;
    await until(() => {
        const topology = output.indexOf("\nOnline CPUs: ", start);
        return topology >= 0 && (end = output.indexOf("greenfield> ", topology)) >= 0;
    }, "cpuinfo snapshot");
    const snapshot = output.slice(start, end);
    const online = /^Online CPUs: (\d+)$/m.exec(snapshot);
    const rows = [...snapshot.matchAll(/^CPU (\d+) BKL acquisitions: (\d+) .* contended: (\d+) wait ticks: (\d+)$/gm)];
    assert(online && rows.length === Number(online[1]), "incomplete BKL snapshot");
    return rows.map(([, cpu, acquisitions, contended, waitTicks], index) => {
        assert.equal(Number(cpu), index);
        return { acquisitions: Number(acquisitions), contended: Number(contended), waitTicks: Number(waitTicks) };
    });
}

async function open({ unconfirmed = false } = {}) {
    const port = nextPort++, initial = port * 1000;
    const f = { port, initial, seq: initial, ack: 0, data: empty, unconfirmed };
    flows.set(port, f);
    try {
        send(f, SYN);
        await until(() => f.open || f.reset, "SYN-ACK timeout", 600);
        return f;
    } catch (error) {
        flows.delete(port);
        throw error;
    }
}

async function dormantClients() {
    const probe = await open();
    const baseline = (await readJson(probe)).metrics;
    assert(atBaseline(baseline));
    const before = (await readJson(probe, "/net-load")).metrics;
    const waiting = [];
    const idleCapacity = baseline.connection_capacity - 1;
    for (let i = 0; i < idleCapacity; i++) waiting.push(await open());
    const full = sample(await readJson(probe));
    assert.deepEqual(full, { buffers: 1, slots: baseline.connection_capacity }, "idle peers consumed payload buffers");
    const saturated = (await readJson(probe, "/net-load")).metrics;
    assert.equal(saturated.awaiting_data, idleCapacity);
    const start = now(), fresh = await open();
    empty404(await request(fresh, missing, true));
    await finish(fresh);
    const freshMs = round(now() - start);
    assert(waiting[0].reset, "the oldest idle preconnect was not notified");
    assert(waiting.slice(1).every(f => !f.reset), "admission reset another idle peer");
    const later = waiting.pop();
    empty404(await request(later, missing, true));
    await finish(later);
    const withoutData = waiting.pop();
    await finish(withoutData);
    const noPayload = sample(await readJson(probe));
    assert.equal(noPayload.buffers, 1, "closing without data retained a payload buffer");
    await waitGauges(probe, atBaseline, 5600);
    const after = (await readJson(probe, "/net-load")).metrics;
    assert.equal(after.reclaimed_idle - before.reclaimed_idle, 1);
    assert.equal(after.idle_timeouts - before.idle_timeouts, idleCapacity - 3);
    assert.equal(after.awaiting_data, 0);
    for (const f of waiting) flows.delete(f.port);
    await finish(probe);
    return { full, freshMs, reusedIdle: true, expiredIdle: idleCapacity - 3 };
}

async function unconfirmedHandshake() {
    const probe = await open();
    const before = (await readJson(probe, "/net-load")).metrics;
    const f = await open({ unconfirmed: true });
    const next = f.seq;
    f.seq = f.initial;
    send(f, SYN);
    f.seq = next;
    f.ack++;
    send(f, ACK);
    f.ack--;
    const pending = (await readJson(probe, "/net-load")).metrics;
    assert.equal(pending.awaiting_data, 0, "an invalid handshake ACK created an idle connection");
    await delay(50, undefined, { signal: deadline });
    assert.equal(f.synReplies, 1, "duplicate SYN forced an immediate SYN-ACK");
    await until(() => f.synReplies > 1, "scheduled SYN-ACK retry", 850);
    const fresh = await open({ unconfirmed: true });
    empty404(await request(fresh, missing, true));
    await finish(fresh);
    const recovered = await waitGauges(probe, atBaseline, 2500);
    const after = (await readJson(probe, "/net-load")).metrics;
    assert.equal(after.handshake_timeouts - before.handshake_timeouts, 1);
    flows.delete(f.port);
    await finish(probe);
    return { synReplies: f.synReplies, expired: true, validatedThirdPacketData: true, recoveryMs: recovered.ms };
}

function sendRequest(f, path, close) {
    assert(!f.response || !f.remoteFin, "request on a closed stream");
    f.data = empty;
    f.response = null;
    send(f, PSH | ACK, Buffer.from(`GET ${path} HTTP/1.1\r\nHost: ${loopback}:${serverPort}\r\nConnection: ${close ? "close" : "keep-alive"}\r\n\r\n`));
}

async function request(f, path, close = false, shed = false) {
    if (f.reset) return null;
    const start = now();
    sendRequest(f, path, close);
    try { await until(() => f.response || f.reset, "HTTP response timeout", shed ? 50 : 750); }
    catch (error) {
        if (!shed || !(error instanceof FixtureTimeout)) throw error;
        // A refused first request did not advance the receiver's sequence.
        f.seq = (f.initial + 1) >>> 0;
        closePeer(f);
        return null;
    }
    return f.reset ? null : { ...f.response, ms: f.response.at - start };
}

async function readJson(f, path = "/net-health") {
    const result = await request(f, path);
    assert(result && result.status === 200, "established probe reset or returned an error");
    return { metrics: JSON.parse(result.body), ms: result.ms };
}

async function setGndReadLimit(bps) {
    const socket = createConnection({ path: `${qmpDir}/qmp`, signal: deadline });
    const lines = createInterface({ input: socket })[Symbol.asyncIterator]();
    try {
        await once(socket, "connect", { signal: deadline });
        const greeting = await lines.next();
        assert(!greeting.done && JSON.parse(greeting.value).QMP, "QEMU monitor greeting missing");
        const command = async (execute, args, id) => {
            socket.write(`${JSON.stringify({ execute, arguments: args, id })}\n`);
            for (;;) {
                const next = await lines.next();
                assert(!next.done, `QEMU monitor closed during ${execute}`);
                const reply = JSON.parse(next.value);
                if (reply.id !== id) continue;
                assert(!reply.error, JSON.stringify(reply));
                return;
            }
        };
        await command("qmp_capabilities", {}, 1);
        await command("block_set_io_throttle", {
            device: "gnddisk", bps: 0, bps_rd: bps, bps_wr: 0, iops: 0, iops_rd: 0, iops_wr: 0,
        }, 2);
    } finally { socket.destroy(); }
}

async function gndLatency() {
    const lanes = [];
    const cpus = new Map();
    const budget = 20;
    const bklBefore = await readBkl();
    for (let attempt = 0; lanes.length < 4 && attempt < 64; attempt++) {
        const flow = await open();
        const { metrics } = await readJson(flow, "/health");
        const { loopCpu, loopCount } = metrics;
        assert(loopCpu >= 0 && loopCpu < gndLoops && loopCount === gndLoops);
        const count = cpus.get(loopCpu) ?? 0;
        if (count === 4 / gndLoops) { await finish(flow); continue; }
        cpus.set(loopCpu, count + 1);
        lanes.push({ flow, cpu: loopCpu });
    }
    assert.equal(lanes.length, 4, "failed to establish a balanced client set");
    const warm = "/api/record/118564595";
    const query = "/api/search?q=Helmut%20Kohl&limit=2";
    const unique = (await readJson(lanes[0].flow, "/api/search?q=Biblioth&prefix=1&limit=25")).metrics.results;
    assert(unique.length >= 16, "full GND snapshot required");
    for (const { flow } of lanes) {
        assert.equal((await readJson(flow, warm)).metrics.id, "118564595");
        assert((await readJson(flow, query)).metrics.results.length > 0);
    }
    const coldSamples = [], warmSamples = [];
    const readCount = async lane => (await readJson(lane.flow, "/health")).metrics.blockReads;
    const distinct = lanes.filter((lane, i) => lanes.findIndex(other => other.cpu === lane.cpu) === i);
    const readsBefore = await Promise.all(distinct.map(readCount));
    const readLimit = 65536;
    await setGndReadLimit(readLimit);
    for (let i = 0; i < 16; i++) {
        const coldLane = lanes[i % 4];
        const warmLane = lanes.find(l => l.cpu !== coldLane.cpu) ?? lanes[(i + 1) % 4];
        const [cold, hot] = await Promise.all([
            request(coldLane.flow, `/api/record/${unique[i].id}`),
            request(warmLane.flow, warm),
        ]);
        assert(cold?.status === 200 && JSON.parse(cold.body).id === unique[i].id);
        assert(hot?.status === 200 && JSON.parse(hot.body).id === "118564595");
        coldSamples.push(cold.ms);
        warmSamples.push(hot.ms);
    }
    await setGndReadLimit(0);
    const readsAfter = await Promise.all(distinct.map(readCount));
    const diskReads = readsAfter.reduce((n, count, i) => n + count - readsBefore[i], 0);
    assert(diskReads > 0, "mixed trial did not read disk");
    console.log(JSON.stringify({ experiment: "gnd-mixed", loops: gndLoops, readLimit,
        coldP99Ms: summary(coldSamples, 0.99), warmP99Ms: summary(warmSamples, 0.99), diskReads }));
    let best = 0;
    for (const [at, rate] of [100, 300, 600, 900, 1200, 1800, 2400].entries()) {
        // Renew connections before the server's per-connection request limit.
        if (at >= 2) for (const lane of lanes) {
            await finish(lane.flow);
            let matched;
            for (let attempt = 0; !matched && attempt < 64; attempt++) {
                const flow = await open();
                const { metrics } = await readJson(flow, "/health");
                if (metrics.loopCpu === lane.cpu) matched = flow;
                else await finish(flow);
            }
            assert(matched, "could not renew a balanced client slot");
            lane.flow = matched;
        }
        const latencies = [], pending = new Set();
        let failed = 0, shed = 0, cursor = 0;
        const offers = Math.min(rate, 900);
        const start = now();
        for (let i = 0; i < offers; i++) {
            const due = start + i * 1000 / rate;
            if (due > now()) await delay(due - now(), undefined, { signal: deadline });
            let lane;
            for (let n = 0; n < lanes.length; n++) {
                const next = lanes[cursor++ % lanes.length];
                if (!next.busy && !next.failed) { lane = next; break; }
            }
            if (!lane) { shed++; continue; }
            lane.busy = true;
            const done = request(lane.flow, i & 1 ? query : warm).then(result => {
                if (result?.status !== 200) { failed++; lane.failed = true; return; }
                latencies.push(result.at - due);
            }, error => {
                if (!(error instanceof FixtureTimeout)) failure ??= error;
                failed++;
                lane.failed = true;
            }).finally(() => { lane.busy = false; pending.delete(done); });
            pending.add(done);
        }
        await Promise.all(pending);
        if (failure) throw failure;
        const p99Ms = latencies.length ? summary(latencies, 0.99) : null;
        if (!failed && !shed && p99Ms !== null && p99Ms <= budget) best = rate;
        console.log(JSON.stringify({ experiment: "gnd-ladder", loops: gndLoops, rate, offers,
            served: latencies.length, shed, failed, p99Ms }));
        if (failed || shed) break;
    }
    assert(best >= 100, "GND failed the lowest offered rate");
    const bklAfter = await readBkl();
    const bkl = bklAfter.map((row, cpu) => ({
        cpu,
        acquisitions: row.acquisitions - bklBefore[cpu].acquisitions,
        contended: row.contended - bklBefore[cpu].contended,
        waitTicks: row.waitTicks - bklBefore[cpu].waitTicks,
    }));
    console.log(JSON.stringify({ experiment: "gnd-budget", loops: gndLoops,
        p99BudgetMs: budget, bestTestedRate: best, bkl }));
}

async function finish(f) {
    closePeer(f);
    await until(() => f.remoteFin && f.finAck, "two-way FIN did not complete");
    flows.delete(f.port);
}

async function firstFlight(window, expected, retry = false) {
    const f = await open({ unconfirmed: retry });
    if (retry) await until(() => f.synReplies > 1, "SYN-ACK retry before first flight");
    f.holdAck = true;
    f.window = window;
    sendRequest(f, "/visual.mjs", false);
    await until(() => f.data.length >= expected || f.reset, "first response flight");
    await delay(25, undefined, { signal: deadline });
    assert.equal(f.data.length, expected, "response bytes sent before the first data ACK");
    f.holdAck = false;
    delete f.window;
    send(f, ACK);
    await until(() => f.response || f.reset, "response completion after releasing ACKs");
    assert(f.response?.status === 200 && f.response.body.length > expected);
    await finish(f);
}

async function loanAcrossCopyRing(expected) {
    const f = await open(), boundary = 16 * 1460;
    f.window = 2 * 1460;
    f.holdAt = boundary;
    sendRequest(f, "/visual.mjs", false);
    await until(() => f.data.length > boundary || f.reset, "loan stalled at the copy ring boundary");
    assert.equal(f.data.length, boundary + 1460, "loan must still respect the advertised window");
    delete f.holdAt;
    f.holdAck = false;
    send(f, ACK);
    await until(() => f.response || f.reset, "continued loan did not complete");
    assert.deepEqual(f.response?.body, expected, "loan changed bytes across the copy ring boundary");
    await finish(f);
}

async function waitGauges(f, test, ms) {
    const start = now();
    for (;;) {
        const { metrics } = await readJson(f);
        const at = now();
        if (test(metrics)) return { ms: round(at - start), metrics };
        assert(at - start < ms, JSON.stringify(metrics));
        await delay(50, undefined, { signal: deadline });
    }
}

const atBaseline = x => x.buffers_used === 1 && x.connection_slots === 1;
const sample = ({ metrics }) => ({ buffers: metrics.buffers_used, slots: metrics.connection_slots });
const empty404 = r => assert(r?.status === 404 && r.body.length === 0, "missing route changed");
const summary = (ms, q) => round(ms.sort((a, b) => a - b)[Math.ceil(q * ms.length) - 1]);

async function teardown(probe, kind) {
    const f = await open();
    f.stallFin = kind === "ack-fin-only";
    f.holdAck = kind === "delay-data-ack";
    empty404(await request(f, missing, true));
    if (f.holdAck) {
        const before = sample(await readJson(probe));
        assert.equal(before.buffers, 2, "unacknowledged data should retain its payload");
        await delay(250, undefined, { signal: deadline });
        const holding = sample(await readJson(probe));
        assert.equal(holding.buffers, 2);
        assert(!f.remoteFin, "server sent FIN before its response was acknowledged");
        f.holdAck = false;
        const ackAt = now();
        send(f, ACK);
        await until(() => f.finAck && f.remoteFin, "delayed-data-ACK FIN");
        const after = await waitGauges(probe, atBaseline, 1500);
        flows.delete(f.port);
        return { kind, before, holding, afterDataAckObservedMs: round(now() - ackAt), released: sample(after) };
    }
    await until(() => f.remoteFin && (f.stallFin || f.finAck), "expected server FIN");
    const first = await waitGauges(probe, x => x.buffers_used === 1, 1500);
    const payloadObservedMs = round(now() - f.remoteFin);
    if (f.stallFin) assert.equal(first.metrics.connection_slots, 2, "half-close should retain only its connection slot");
    const last = await waitGauges(probe, atBaseline, 4000);
    flows.delete(f.port);
    return { kind, payloadObservedMs, first: sample(first),
        slotObservedMs: round(now() - f.remoteFin), released: sample(last) };
}

async function ramp(rate, kind, expected, ms = 800) {
    const probe = await open();
    const baseline = await waitGauges(probe, atBaseline, 4000);
    const admissionBefore = (await readJson(probe, "/net-load")).metrics;
    const offers = Math.floor(rate * ms / 1000), pending = new Set(), latencies = [];
    const heldMs = kind === "delay-data-ack" ? 150 : 0;
    const stallFin = kind === "ack-fin-only";
    let guard;
    if (stallFin && rate > 25) {
        guard = await open();
        guard.stallFin = guard.holdFinAck = true;
        empty404(await request(guard, missing, true));
        await until(() => guard.remoteFin, "guard waiting to acknowledge server FIN");
    }
    const result = { rate, kind, heldMs, offers, responses: 0, served: 0, reset: 0, timeout: 0, shed: 0,
        peakBuffers: 0, peakSlots: 0 };
    const churn = async index => {
        let flow;
        try {
            flow = await open();
            flow.holdAck = heldMs !== 0;
            flow.stallFin = stallFin;
            const path = expected ? assets[index % assets.length] : missing;
            const response = await request(flow, path, true);
            if (!response) { result.reset++; return; }
            if (expected) {
                assert.equal(response.status, 200);
                assert.deepEqual(response.body, expected.get(path));
            } else empty404(response);
            result.responses++;
            if (heldMs) {
                await delay(heldMs, undefined, { signal: deadline });
                flow.holdAck = false;
                send(flow, ACK);
            }
            await until(() => flow.remoteFin && (stallFin || flow.finAck), "churn FIN");
            result.served++;
        } catch (error) {
            if (!(error instanceof FixtureTimeout)) throw error;
            result.timeout++;
        } finally { if (flow) flows.delete(flow.port); }
    };
    const start = now();
    await Promise.all([
        (async () => {
            for (let i = 0; i < offers; i++) {
                await delay(Math.max(0, start + i * 1000 / rate - now()), undefined, { signal: deadline });
                if (pending.size >= (heldMs ? 20 : 12)) { result.shed++; continue; }
                const done = churn(i);
                pending.add(done);
                void done.then(() => pending.delete(done), error => { failure ??= error; });
            }
            await Promise.all(pending);
        })(),
        (async () => {
            for (let at = 0; at < ms; at += 50) {
                await delay(Math.max(0, start + at - now()), undefined, { signal: deadline });
                const { metrics, ms } = await readJson(probe);
                assert(metrics.buffers_used >= 1 && metrics.buffers_used <= metrics.buffer_capacity);
                result.peakBuffers = Math.max(result.peakBuffers, metrics.buffers_used);
                result.peakSlots = Math.max(result.peakSlots, metrics.connection_slots);
                latencies.push(ms);
                if (guard && metrics.connection_slots === metrics.connection_capacity && result.freshClientMs === undefined) {
                    const began = now();
                    const fresh = await open();
                    empty404(await request(fresh, missing, true));
                    await finish(fresh);
                    result.freshClientMs = round(now() - began);
                }
            }
        })(),
    ]);
    if (failure) throw failure;
    if (guard) await finish(guard);
    const after = await waitGauges(probe, atBaseline, 5600);
    const admissionAfter = (await readJson(probe, "/net-load")).metrics;
    if (kind === "finish-both" && rate === 25) assert.equal(result.served, offers, "low-rate clean churn did not complete");
    assert.equal(result.served + result.reset + result.shed + result.timeout, offers);
    result.payloadRefusals = admissionAfter.payload_full - admissionBefore.payload_full;
    result.backlogRefusals = admissionAfter.backlog_full - admissionBefore.backlog_full;
    result.connectionRefusals = admissionAfter.connection_full - admissionBefore.connection_full;
    result.reclaimedCloses = admissionAfter.reclaimed_closes - admissionBefore.reclaimed_closes;
    result.retainedCloses = admissionAfter.retained_closes - admissionBefore.retained_closes;
    result.probe = { count: latencies.length, p50Ms: summary(latencies, 0.5), p99Ms: summary(latencies, 0.99) };
    result.recovery = { ms: after.ms, ...sample(after) };
    result.start = sample(baseline);
    await finish(probe);
    return result;
}

async function sharedAddress(expected, reserve) {
    const probe = await open(), delayed = [];
    const capacity = (await readJson(probe)).metrics.buffer_capacity;
    const addDelayed = async () => {
        const f = await open();
        f.holdAck = true;
        empty404(await request(f, missing, true));
        delayed.push(f);
    };
    for (let i = 1; i < capacity; i++) await addDelayed();
    assert.equal((await readJson(probe)).metrics.buffers_used, capacity, "fixture did not fill main pool");
    const before = (await readJson(probe, "/net-load")).metrics;
    assert.equal(before.retained_in_use, 0);
    const times = [];
    let refused = 0;
    for (let i = 0; i < 12; i++) {
        const start = now(), f = await open(), path = assets[i % assets.length];
        const result = await request(f, path, true, !reserve);
        if (result) {
            assert.equal(result.status, 200);
            assert.deepEqual(result.body, expected.get(path));
            times.push(round(result.at - start));
            await finish(f);
        } else {
            refused++;
            flows.delete(f.port);
        }
    }
    const during = (await readJson(probe, "/net-load")).metrics;
    assert.equal(during.retained_in_use, reserve ? 1 : 0, "expected exactly one transfer under pressure");
    assert.equal(times.length, reserve ? 12 : 0, "unexpected fresh-client result under full pool");
    assert.equal(during.payload_full - before.payload_full, refused);
    for (const f of delayed) {
        assert(!f.remoteFin, "response was not acknowledged yet");
        f.ack -= 5;
        send(f, ACK);
        f.ack += 5;
    }
    await until(() => delayed.every(f => f.retriedTail), "five-byte tail retransmissions", 1150);
    const verifiedPartialRetransmits = delayed.length;
    let fullReserve;
    if (reserve) {
        for (let i = 0; i < 8; i++) await addDelayed();
        const full = (await readJson(probe, "/net-load")).metrics;
        assert.equal(full.retained_in_use, 8);
        const blocked = await open();
        assert.equal(await request(blocked, assets[0], true, true), null, "full reserve did not bound admission");
        flows.delete(blocked.port);
        const first = delayed.shift();
        first.holdAck = false;
        await finish(first);
        const resumed = await open(), result = await request(resumed, assets[0], true);
        assert.equal(result?.status, 200);
        assert.deepEqual(result.body, expected.get(assets[0]));
        await finish(resumed);
        fullReserve = { slots: full.retained_in_use, slowClients: delayed.length + 1,
            refusedWhileFull: true, admittedAfterClose: true };
    }
    for (const f of delayed) {
        f.holdAck = false;
        send(f, ACK);
    }
    await Promise.all(delayed.map(f => finish(f)));
    await waitGauges(probe, atBaseline, 5600);
    const after = (await readJson(probe, "/net-load")).metrics;
    assert.equal(after.retained_in_use, 0, "closing retransmission storage did not drain");
    await finish(probe);
    return { sameSourceIp: true, slowClients: verifiedPartialRetransmits, fastOffers: 12, fastResponses: times.length,
        fastRefused: refused, fastP50Ms: times.length ? summary(times, 0.5) : null,
        fastWorstMs: times.length ? Math.max(...times) : null,
        verifiedPartialRetransmits, retainedCloses: during.retained_closes - before.retained_closes, fullReserve };
}

async function bindUdp(socket) {
    const listening = once(socket, "listening", { signal: deadline });
    socket.bind(0, loopback);
    await listening;
    return socket.address().port;
}

async function startGuest() {
    const options = { signal: deadline, stdio: ["pipe", "pipe", "pipe"] };
    if (useEmu) {
        udp = createSocket("udp4");
        const peerPort = await bindUdp(udp);
        const reservation = createSocket("udp4");
        let guestPort;
        try { guestPort = await bindUdp(reservation); }
        finally { await new Promise(resolve => reservation.close(resolve)); }
        const connected = once(udp, "connect", { signal: deadline });
        udp.connect(guestPort, loopback);
        await connected;
        udp.on("error", wireFailure);
        udp.on("message", frame => {
            try {
                assert(frame.length >= 14 && frame.length <= 1514);
                receive(frame);
            } catch (error) { wireFailure(error); }
        });
        guest = spawn(args[0], [args[1], "--stdin", "--net-host-clock",
            "--net-local", String(guestPort), "--net-peer", String(peerPort),
            "--max-steps", "1500000000"], options);
    } else {
        fixture.listen(0, loopback);
        await once(fixture, "listening", { signal: deadline });
        if (gndLoops) qmpDir = await mkdtemp("/tmp/greenfield-gnd-qmp-");
        guest = spawn(engine, [...args, "-netdev",
            `stream,id=gf,addr.type=inet,addr.host=${loopback},addr.port=${fixture.address().port}`,
            "-device", "virtio-net-pci,netdev=gf,disable-legacy=on,mq=on,vectors=6",
            ...(qmpDir ? ["-qmp", `unix:${qmpDir}/qmp,server=on,wait=off`] : [])], options);
    }
    guest.stdin.on("error", error => { failure ??= error; });
    guest.on("error", error => { failure ??= error; });
    guest.stdout.setEncoding("utf8").on("data", chunk => { output += chunk.replaceAll("\r", ""); });
    exited = once(guest, "close");
    exited.catch(() => {});
}

let diagnostics = "";
async function referenceAssets() {
    const expected = new Map();
    for (const path of assets) {
        const flow = await open(), response = await request(flow, path, true);
        assert(response?.status === 200 && response.body.length > 0, path);
        expected.set(path, response.body);
        await finish(flow);
    }
    return expected;
}

async function checkLargePools() {
    const probe = await open(), peers = [];
    const first = (await readJson(probe)).metrics;
    assert.equal(first.connection_capacity, 512);
    assert.equal(first.buffer_capacity, 256);
    for (let i = 0; i < 224; i += 4) {
        await Promise.all(Array.from({ length: 4 }, async () => {
            const f = await open();
            f.holdAck = true;
            empty404(await request(f, missing, true));
            peers.push(f);
        }));
    }
    const full = (await readJson(probe)).metrics;
    assert.equal(full.buffers_used, peers.length + 1);
    assert(peers.every(f => !f.reset));
    for (let i = 0; i < peers.length; i += 4) {
        for (const f of peers.slice(i, i + 4)) {
            send(f, RST | ACK);
            flows.delete(f.port);
        }
        await delay(1, undefined, { signal: deadline });
    }
    await waitGauges(probe, x => x.buffers_used === 1 && x.connection_slots <= 2, 5600);
    await finish(probe);
    const fresh = await open();
    empty404(await request(fresh, missing, true));
    await finish(fresh);
    console.log("PASS: Docs served with 224 concurrent TCP payloads over direct Ethernet and reclaimed them");
}

async function checkChurn() {
    const teardownResults = [], rampResults = [];
    const probe = await open();
    const first = (await readJson(probe)).metrics;
    assert(atBaseline(first));
    assert.equal(first.connection_capacity, 48);
    assert.equal(first.buffer_capacity, 16);
    const { close_reserve_bytes: reserveBytes } = (await readJson(probe, "/net-load")).metrics;
    assert(Number.isInteger(reserveBytes) && reserveBytes >= 0);
    if (fastStart) {
        await firstFlight(32768, 8 * 1460);
        await firstFlight(4500, 4500);
        await firstFlight(32768, 1460, true);
        console.log("PASS: larger first flight, peer window cap, and SYN-ACK retry fallback");
    }
    for (const kind of ["finish-both", "ack-fin-only", "delay-data-ack"]) {
        const result = await teardown(probe, kind);
        teardownResults.push(result);
        console.log(JSON.stringify({ experiment: "teardown", ...result }));
    }
    await finish(probe);
    const idle = await dormantClients();
    console.log(JSON.stringify({ experiment: "idle-admission", ...idle }));
    const handshake = await unconfirmedHandshake();
    console.log(JSON.stringify({ experiment: "handshake-retry", ...handshake }));
    for (const kind of ["finish-both", "delay-data-ack", "ack-fin-only"]) {
        for (const rate of rates) {
            const result = await ramp(rate, kind);
            rampResults.push(result);
            console.log(JSON.stringify({ experiment: "ramp", ...result }));
        }
    }
    const delayed = rampResults.filter(r => r.kind === "delay-data-ack");
    assert(delayed.some(r => r.peakBuffers === first.buffer_capacity &&
        (reserveBytes ? r.retainedCloses > 0 : r.payloadRefusals > 0)),
        "delayed ACKs did not exercise the full payload pool");
    const retained = rampResults.filter(r => r.kind === "ack-fin-only" && r.rate > 25);
    assert(retained.some(r => r.reclaimedCloses > 0 && r.peakSlots === first.connection_capacity),
        "half-closed peers did not exercise reclaim under connection-slot pressure");
    for (const r of retained) {
        assert.equal(r.served, r.offers, "half-closed records blocked new connections");
        assert.equal(r.backlogRefusals, 0);
        assert.equal(r.connectionRefusals, 0);
        assert(Number.isFinite(r.freshClientMs), "a new well-behaved client was not tested under record pressure");
    }
    const expected = await referenceAssets();
    await loanAcrossCopyRing(expected.get("/visual.mjs"));
    const assetMix = await ramp(rates.at(-1), "asset-mix", expected);
    rampResults.push(assetMix);
    console.log(JSON.stringify({ experiment: "ramp", ...assetMix }));
    const mixed = await sharedAddress(expected, reserveBytes !== 0);
    console.log(JSON.stringify({ experiment: "shared-address", reserveBytes, ...mixed }));
    const recoveryProbe = await open();
    const recovered = (await waitGauges(recoveryProbe, atBaseline, 1500)).metrics;
    assert.equal(recovered.connection_peak, recovered.connection_capacity);
    assert.equal(recovered.pool_peak, recovered.buffer_capacity);
    await finish(recoveryProbe);
    const resultsPath = process.env.KERNEL_CHURN_RESULTS;
    if (resultsPath) await writeFile(resultsPath, `${JSON.stringify({
        engine: useEmu ? "emu" : "qemu", teardownResults, rampResults, reserveBytes, mixed, idle, handshake,
    }, null, 2)}\n`,
        { flag: "wx" });
}

try {
    await startGuest();
    guest.stderr.setEncoding("utf8").on("data", chunk => { diagnostics += chunk; });
    await until(() => output.includes("greenfield> "), "shell boot", 5000);
    guest.stdin.write("dhcp static 10.7.0.44 255.255.255.0 10.7.0.1 10.7.0.1\n");
    await until(() => output.includes("address 10.7.0.44 mask 255.255.255.0 gateway 10.7.0.1 dns 10.7.0.1\ngreenfield> "),
        "static IPv4 configuration", 5000);
    assert(guestMac && (wire || udp), "no guest ARP on fixture");
    guest.stdin.write(gndLoops ? `gnd ${serverPort} --loops=${gndLoops} --no-cache &\n` : `docs ${serverPort} &\n`);
    await until(() => output.includes(`http://${loopback}:${serverPort}${gndLoops ? "/" : ""}\n`),
        "server listener", gndLoops ? 60000 : 5000);
    if (gndLoops) await gndLatency();
    else if (loadOnly) {
        const expected = await referenceAssets();
        const before = await readBkl();
        const result = await ramp(600, "asset-mix", expected, 3000);
        const after = await readBkl();
        assert.equal(after.length, before.length);
        const bkl = after.map((row, cpu) => {
            const acquisitions = row.acquisitions - before[cpu].acquisitions;
            const contended = row.contended - before[cpu].contended;
            const waitTicks = row.waitTicks - before[cpu].waitTicks;
            assert(contended >= 0 && contended <= acquisitions && waitTicks >= 0);
            return { cpu, acquisitions, contended, waitTicks };
        });
        console.log(JSON.stringify({ experiment: "direct-ethernet-load", ...result, bkl }));
        assert.equal(result.served, result.offers, "new connections must complete without resets, timeouts or shedding");
        assert(result.probe.p99Ms <= 20, "healthy-client p99 exceeded 20 ms");
    } else if (largePools) await checkLargePools();
    else await checkChurn();
    guest.stdin.write(useEmu ? "exit\n" : "shutdown\n");
    const [exit, signal] = await exited;
    assert.equal(signal, null);
    assert.equal(exit, useEmu ? 0 : 33);
    assert.match(output, /all allocated pages reclaimed/);
    console.log(gndLoops ? "PASS: GND pinned production loops over direct Ethernet" :
        loadOnly ? "PASS: direct Ethernet load and healthy-client latency budget" :
        "PASS: teardown, admission pressure, shared-address clients and recovery over isolated Ethernet");
} catch (error) {
    throw new Error(`${error}\n${output}${diagnostics}`, { cause: error });
} finally {
    if (guest?.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
    wire?.destroy();
    if (fixture.listening) fixture.close();
    if (udp) await new Promise(resolve => udp.close(resolve));
    await exited?.catch(() => {});
    if (qmpDir) {
        await rm(`${qmpDir}/qmp`, { force: true });
        await rmdir(qmpDir);
    }
}

import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, rm, rmdir, writeFile } from "node:fs/promises";
import { Agent, get } from "node:http";
import { Agent as TlsAgent, get as tlsGet } from "node:https";
import { createConnection, createServer } from "node:net";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { fileURLToPath } from "node:url";
import { connect, splice } from "../../docs/tests/sync_test_client.mjs";

const [profile, image, snapshot] = process.argv.slice(2);
const tls = profile === "docs-https", docs = tls || profile === "docs";
assert(image && (profile === "docs" ? !snapshot : (tls || profile === "gnd") && snapshot),
    "usage: node network-load-check.mjs docs IMAGE | docs-https IMAGE PRIVATE.raw | gnd IMAGE SNAPSHOT.gnd");
const mode = process.env.KERNEL_LOAD_MODE ?? "both";
const rates = (process.env.KERNEL_LOAD_RATES ?? (tls ? "10,25,50,100,175,250,400,700" : "250,1000,3000,6000,10000"))
    .split(",").map(Number);
const stageMs = Number(process.env.KERNEL_LOAD_STAGE_MS ?? 1000);
const p99BudgetMs = Number(process.env.KERNEL_LOAD_P99_MS ?? 20);
const lowRate = Number(process.env.KERNEL_LOAD_LOW_RATE ?? (tls ? 10 : 120));
const warmSockets = Number(process.env.KERNEL_LOAD_WARM_SOCKETS ?? (tls ? 4 : 0));
const rampOnly = tls || process.env.KERNEL_LOAD_RAMP_ONLY === "1";
const emptyResponse = docs && process.env.KERNEL_LOAD_DOCS_EMPTY === "1";
const ram = process.env.KERNEL_LOAD_GND_RAM === "1";
assert(["keepalive", "close", "both"].includes(mode), "KERNEL_LOAD_MODE: keepalive, close or both");
assert(rates.length <= 8 && rates.every((rate, i) => Number.isInteger(rate) && rate > (rates[i - 1] ?? 0) && rate <= 20000),
    "KERNEL_LOAD_RATES: 1..8 increasing rates between 1 and 20000");
assert(Number.isInteger(stageMs) && stageMs >= 500 && stageMs <= 3000, "KERNEL_LOAD_STAGE_MS: 500..3000");
assert(Number.isInteger(p99BudgetMs) && p99BudgetMs >= 1 && p99BudgetMs <= 250, "KERNEL_LOAD_P99_MS: 1..250");
assert(Number.isInteger(lowRate) && lowRate >= 2 && lowRate <= 1000, "KERNEL_LOAD_LOW_RATE: 2..1000");
assert(Number.isInteger(warmSockets) && warmSockets >= 0 && warmSockets <= 6, "KERNEL_LOAD_WARM_SOCKETS: 0..6");
assert(!emptyResponse || rampOnly, "KERNEL_LOAD_DOCS_EMPTY requires ramp-only mode");

const host = "127.0.0.1", probeRate = 20, maxActive = 24, requestMs = 750;
const routes = docs ? (emptyResponse ? ["/load-fixture-missing"] : ["/", "/edit.wasm", "/visual.mjs"]) :
    ["/api/record/118564595", "/api/search?q=Biblioth&prefix=1&limit=20", "/api/record/118564595"];
const expectedStatus = path => emptyResponse && path === routes[0] ? 404 : 200;
const pausedRoute = docs ? "/visual.mjs" : "/api/search?q=Biblioth&prefix=1&limit=100";
const failed = [];
const now = () => performance.now();
const round = value => Math.round(value * 100) / 100;

async function localPort() {
    const server = createServer().listen(0, host);
    try {
        await once(server, "listening", { signal: AbortSignal.timeout(2000) });
        return server.address().port;
    } finally { server.close(); }
}

function request(port, path, agent, signal, budget = requestMs) {
    const local = AbortSignal.timeout(budget);
    return new Promise((ok, reject) => {
        let handshakeMs;
        const req = (tls ? tlsGet : get)({ host, port, path, agent, signal: AbortSignal.any([signal, local]) }, res => {
            const chunks = [];
            let size = 0;
            res.on("data", chunk => {
                size += chunk.length;
                if (size > 1024 * 1024) req.destroy(Object.assign(new Error("response too large"), { code: "BODY_LIMIT" }));
                else chunks.push(chunk);
            });
            res.on("error", err => reject(local.aborted ? "timeout" : err.code ?? "response_error"));
            res.on("end", () => ok({ status: res.statusCode, body: Buffer.concat(chunks), reused: req.reusedSocket, handshakeMs }));
        });
        if (tls) req.on("socket", socket => {
            if (req.reusedSocket || !socket.connecting) return;
            socket.once("connect", () => {
                const start = now();
                socket.once("secureConnect", () => { handshakeMs = now() - start; });
            });
        });
        req.on("error", err => reject(local.aborted ? "timeout" : err.code ?? "request_error"));
    });
}

function pct(samples, fraction) {
    return samples.length ? round(samples.sort((a, b) => a - b)[Math.ceil(samples.length * fraction) - 1]) : null;
}

function makeAgent(keepAlive, limit) {
    const Transport = tls ? TlsAgent : Agent;
    return new Transport({ keepAlive, maxSockets: limit, maxFreeSockets: warmSockets || 2, maxCachedSessions: 0 });
}

async function warmAgents(port, signal, reference, count) {
    const agents = [];
    try {
        for (let i = 0; i < count; i++) {
            const agent = makeAgent(true, 1);
            agents.push(agent);
            const path = routes[0], result = await request(port, path, agent, signal);
            assert(result.status === expectedStatus(path) && result.body.equals(reference.get(path)), "invalid warmup reply");
        }
        return agents;
    } catch (error) {
        agents.forEach(agent => agent.destroy());
        throw new Error(`could not warm ${count} connection(s): ${error}`, { cause: error });
    }
}

async function window(port, signal, reference, rate, ms, keepAlive, probe = false, warmed) {
    const limit = warmed?.length ?? (probe ? 2 : maxActive);
    const agent = warmed ? undefined : makeAgent(keepAlive, limit);
    const busy = new Set();
    const active = new Set(), latency = [], elapsed = [], handshakes = [], errors = {};
    const offered = Math.floor(rate * ms / 1000), start = now(), end = start + ms;
    let seen = 0, issued = 0, shed = 0, late = 0, bytes = 0, reused = 0, inWindow = 0, wrong = 0;
    let peak = 0;
    try {
        while (seen < offered) {
            signal.throwIfAborted();
            const time = now();
            while (seen < offered && start + seen * 1000 / rate <= time) {
                const index = seen++, at = start + index * 1000 / rate;
                if (time >= end) { late++; continue; }
                if (active.size >= limit) { shed++; continue; }
                const client = warmed ? warmed.find(socket => !busy.has(socket)) : agent;
                if (warmed) busy.add(client);
                const path = probe ? routes[0] : routes[index % routes.length], sent = now();
                issued++;
                const pending = request(port, path, client, signal).then(result => {
                    if (result.status !== expectedStatus(path)) {
                        const code = `HTTP_${result.status}`;
                        errors[code] = (errors[code] ?? 0) + 1;
                        return;
                    }
                    if (!result.body.equals(reference.get(path))) {
                        wrong++;
                        return;
                    }
                    const finished = now();
                    latency.push(finished - at);
                    elapsed.push(finished - sent);
                    if (result.handshakeMs !== undefined) handshakes.push(result.handshakeMs);
                    reused += Number(result.reused);
                    if (finished < end) { inWindow++; bytes += result.body.length; }
                }, code => { errors[code] = (errors[code] ?? 0) + 1; });
                active.add(pending);
                peak = Math.max(peak, active.size);
                void pending.then(() => {
                    active.delete(pending);
                    if (warmed) busy.delete(client);
                });
            }
            if (seen < offered) await delay(1, undefined, { signal });
        }
        await Promise.all(active);
        return { offered, issued, shed, late, ok: latency.length, wrong, errors, reused, peak,
            reqPerSecond: round(inWindow * 1000 / ms), mibPerSecond: round(bytes * 1000 / ms / 1048576),
            p50Ms: pct(latency, 0.5), p99Ms: pct(latency, 0.99), serviceP99Ms: pct(elapsed, 0.99),
            ...(tls ? { handshakes: handshakes.length, handshakeP50Ms: pct(handshakes, 0.50),
                handshakeP99Ms: pct(handshakes, 0.99) } : {}) };
    } finally { agent?.destroy(); }
}

function raw(port, pieces, { limit = 1000, pause = false, finish = false, gap = 0 } = {}) {
    return new Promise(resolve => {
        const socket = createConnection({ port, host });
        const start = now();
        let connected = false;
        let response = "", outcome = "peer closed";
        const timers = [];
        timers.push(setTimeout(() => { outcome = "client deadline"; socket.destroy(); }, limit));
        socket.on("connect", () => {
            connected = true;
            if (pause) socket.pause();
            for (const [i, piece] of pieces.entries()) {
                const send = () => {
                    if (socket.destroyed) return;
                    if (finish && i + 1 === pieces.length) socket.end(piece);
                    else socket.write(piece);
                };
                if (i && gap) timers.push(setTimeout(send, i * gap));
                else send();
            }
        });
        socket.on("data", chunk => {
            if (response.length < 4096) response += chunk.subarray(0, 4096 - response.length).toString("latin1");
        });
        socket.on("error", error => { outcome = error.code ?? "socket error"; });
        socket.on("close", () => {
            timers.forEach(clearTimeout);
            const status = /^HTTP\/1\.[01] ([1-5]\d\d)/.exec(response);
            resolve({ connected, status: status ? Number(status[1]) : null, outcome, elapsedMs: round(now() - start) });
        });
    });
}

async function faults(port, signal, reference, readGauges) {
    const origin = `http://${host}:${port}`, header = `Host: ${host}:${port}\r\n`;
    const peers = new Set();
    const faultMs = 6500;
    let writer, reader, edit, editLatencyMs;
    try {
        if (docs) {
            writer = await connect(origin, 0, peers);
            reader = await connect(origin, 0, peers);
            assert.deepEqual(await writer.next(), Buffer.of(4), "writer starts at empty journal");
            assert.deepEqual(await reader.next(), Buffer.of(4), "reader starts at empty journal");
        }
        const [healthy, paused, stalled, clientCases, gauges] = await Promise.all([
            window(port, signal, reference, probeRate, faultMs, true, true),
            delay(50, undefined, { signal }).then(() => raw(port,
                [`GET ${pausedRoute} HTTP/1.1\r\n${header}Connection: close\r\n\r\n`],
                { limit: faultMs - 50, pause: true })),
            delay(150, undefined, { signal }).then(() => raw(port,
                ["GET / HTTP/1.1\r\n", header], { limit: faultMs - 150, gap: 200 })),
            (async () => {
                await delay(250, undefined, { signal });
                const slow = await raw(port, ["GET / HTTP/1.1\r\n", header, "Connection: close\r\n\r\n"],
                    { limit: 1500, gap: 140 });
                const truncated = await raw(port, ["GET / HTTP/1.1\r\n"], { finish: true });
                const badVersion = await raw(port, [`GET / HTTP/0.0\r\n${header}\r\n`]);
                const badHeader = await raw(port, [`GET / HTTP/1.1\r\n${header}Broken Header\r\n\r\n`]);
                return { slow, truncated, malformed: { badVersion, badHeader } };
            })(),
            delay(450, undefined, { signal }).then(readGauges),
            ...(writer ? [(async () => {
                await delay(400, undefined, { signal });
                const change = splice(1, 1, "network load check");
                edit = Buffer.concat([Buffer.of(3, 0, 0, 0, 1), change]);
                const start = now();
                writer.submit(change);
                const [ack, delivered] = await Promise.all([writer.next(), reader.next()]);
                assert.deepEqual(ack, edit, "incorrect edit acknowledgement under load");
                assert.deepEqual(delivered, edit, "incorrect peer edit under load");
                editLatencyMs = round(now() - start);
            })()] : []),
        ]);
        if (writer) {
            await Promise.all([writer.close(), reader.close()]);
            const replay = await connect(origin, 0, peers);
            assert.deepEqual(await replay.next(), edit, "edit did not replay after client faults");
            assert.deepEqual(await replay.next(), Buffer.of(4));
            await replay.close();
        }
        return { healthy, paused, stalled, ...clientCases, gauges,
            edit: docs ? { latencyMs: editLatencyMs, replay: true } : undefined };
    } finally { for (const ws of peers) ws.close(); }
}

async function trial(disk, keepAlive) {
    const port = await localPort(), signal = AbortSignal.timeout(105000);
    const origin = `${tls ? "https" : "http"}://${host}:${port}`;
    const diskArgs = disk ? ["-drive", `if=none,id=gfdata,format=raw,readonly=on,file=${disk}`,
        "-device", "virtio-blk-pci,drive=gfdata,disable-legacy=on,num-queues=2"] : [];
    const guest = spawn(process.env.QEMU ?? "qemu-system-x86_64", [
        "-machine", "q35,accel=tcg", "-cpu", process.env.KERNEL_LOAD_QEMU_CPU ?? "qemu64,+rdrand",
        "-m", docs ? "64M" : ram ? "7G" : "2G", "-smp", "1",
        "-nodefaults", "-monitor", "none", "-display", "none", "-serial", "stdio", "-no-reboot",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=4", "-kernel", resolve(image),
        "-netdev", `user,id=gf,restrict=on,hostfwd=tcp:${host}:${port}-10.0.2.15:${port}`,
        "-device", "virtio-net-pci,netdev=gf,disable-legacy=on,mq=on,vectors=6",
        ...diskArgs,
    ], { signal, stdio: ["pipe", "pipe", "inherit"] });
    let output = "", fault;
    guest.on("error", err => { fault = err; });
    guest.stdin.on("error", err => { fault ??= err; });
    guest.stdout.setEncoding("utf8").on("data", chunk => { output += chunk; });
    const closed = once(guest, "close");
    closed.catch(() => {});
    async function until(text) {
        while (!output.includes(text)) {
            if (fault || guest.exitCode !== null) throw fault ?? new Error("guest exited early");
            await delay(10, undefined, { signal });
        }
    }
    const label = keepAlive ? "keepalive" : "close";
    const report = { profile, mode: label, ram, ramp: [] };
    const print = (stage, result) => console.log(JSON.stringify({ profile, mode: label, stage, ...result }));
    try {
        await until("greenfield> ");
        guest.stdin.write(`${docs ? "docs" : "gnd"} ${port}${tls ? " --tls" : disk ? `${ram ? " --ram" : ""} --no-cache` : ""} &\n`);
        await until(origin);
        const getOk = async path => {
            const result = await request(port, path, false, signal);
            assert.equal(result.status, expectedStatus(path), path);
            return result.body;
        };
        const health = async () => {
            const metrics = JSON.parse((await getOk(docs ? "/net-health" : "/health")).toString());
            const connectionSlots = docs ? metrics.connection_slots : metrics.tcpConnectionSlots;
            const buffersUsed = docs ? metrics.buffers_used : metrics.tcpBuffersUsed;
            assert(Number.isInteger(connectionSlots) && Number.isInteger(buffersUsed), "missing TCP gauges");
            return { connectionSlots, buffersUsed, ...metrics };
        };
        const readGauges = async () => {
            try { return await health(); }
            catch (error) {
                if (typeof error !== "string") throw error;
                return { error };
            }
        };
        const idle = await health();
        const reference = new Map();
        for (const path of new Set(routes)) reference.set(path, await getOk(path));
        if (!docs) {
            assert.equal(JSON.parse(reference.get(routes[0])).id, "118564595");
            assert(JSON.parse(reference.get(routes[1])).results.length, "GND prefix fixture did not match");
        }
        const low = await window(port, signal, reference, lowRate, 500, keepAlive);
        const correct = r => r.wrong === 0;
        const meets = r => r.ok === r.offered && r.p99Ms !== null && r.p99Ms <= p99BudgetMs;
        report.baseline = { ...low, gauges: idle, meetsBudget: meets(low) };
        print("baseline", report.baseline);
        if (!meets(low)) failed.push(`${profile}/${label} low-rate baseline missed the budget`);
        const recover = async stage => {
            const begin = now();
            let sample, gauges;
            do {
                sample = await window(port, signal, reference, lowRate, 500, keepAlive);
                if (!correct(sample)) failed.push(`${profile}/${label} corrupted recovery reply at ${stage}`);
                gauges = await readGauges();
                if (meets(sample) && gauges.connectionSlots <= idle.connectionSlots + 2 &&
                    gauges.buffersUsed <= idle.buffersUsed + 2)
                    return { sample, gauges, recovered: true, elapsedMs: round(now() - begin) };
            } while (now() - begin < 7500);
            failed.push(`${profile}/${label} did not recover after ${stage}`);
            return { sample, gauges, recovered: false, elapsedMs: round(now() - begin) };
        };
        for (const rate of rates) {
            const warmedProbe = warmSockets ? await warmAgents(port, signal, reference, 1) : undefined;
            let warmedLoad, load, healthy;
            try {
                if (warmSockets && keepAlive) warmedLoad = await warmAgents(port, signal, reference, warmSockets);
                [load, healthy] = await Promise.all([
                    window(port, signal, reference, rate, stageMs, keepAlive, false, warmedLoad),
                    window(port, signal, reference, probeRate, stageMs, true, true, warmedProbe),
                ]);
            } finally {
                warmedLoad?.forEach(agent => agent.destroy());
                warmedProbe?.forEach(agent => agent.destroy());
            }
            if (!correct(load) || !correct(healthy)) failed.push(`${profile}/${label} incorrect response at ${rate}`);
            const recovery = await recover(rate);
            const result = { rate, load, healthy, meetsBudget: meets(load) && meets(healthy), recovery };
            report.ramp.push(result);
            print("ramp", result);
        }
        if (!rampOnly) {
            report.faults = await faults(port, signal, reference, readGauges);
            const f = report.faults;
            const failFault = reason => failed.push(`${profile}/${label} fault mix: ${reason}`);
            if (!meets(f.healthy)) failFault("healthy HTTP probe missed the budget");
            if (f.slow.status !== 200) failFault("complete slow request did not succeed");
            if (!f.paused.connected) failFault("paused reader could not connect");
            for (const [name, x] of Object.entries({ stalled: f.stalled, truncated: f.truncated, ...f.malformed })) {
                if (!x.connected) failFault(`${name} client did not connect; request handling not tested`);
                else if (x.outcome === "client deadline" || (x.status !== null && (x.status < 400 || x.status >= 500)))
                    failFault(`${name} request did not close or receive a client error`);
            }
            report.faultRecovery = await recover("client faults");
            print("faults", { ...f, recovery: report.faultRecovery });
        }
        if (docs) {
            report.admission = JSON.parse((await getOk("/net-load")).toString());
            print("admission", report.admission);
        }
        if (tls) {
            const stats = JSON.parse((await getOk("/health")).toString());
            assert(stats.tls_flights > 0 && stats.tls_flight_ns > 0, "missing TLS handshake timings");
            report.tls = { flights: stats.tls_flights, rejected: stats.tls_rejected, established: stats.tls_established,
                meanServerFlightMs: round(stats.tls_flight_ns / stats.tls_flights / 1e6),
                meanSigningMs: round(stats.tls_sign_ns / stats.tls_flights / 1e6) };
            print("tls", report.tls);
        }
        guest.stdin.write("shutdown\n");
        assert.equal((await closed)[0], 33);
        assert(output.includes("all allocated pages reclaimed"), "guest did not reclaim memory on shutdown");
        return report;
    } catch (error) {
        report.error = String(error);
        failed.push(`${profile}/${label}: ${report.error}`);
        console.error(`${profile}/${label}: ${report.error}\n${output.slice(-8000)}`);
        return report;
    } finally {
        if (guest.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
        await closed.catch(() => {});
    }
}

const directory = !docs && await mkdtemp(join(tmpdir(), "greenfield-load-"));
try {
    const disk = tls ? resolve(snapshot) : directory && join(directory, "snapshot.raw");
    if (directory) execFileSync(process.execPath, [fileURLToPath(new URL("./gnd-disk.mjs", import.meta.url)), snapshot, disk],
        { timeout: 90000, stdio: "inherit" });
    const reports = [];
    for (const m of mode === "both" ? ["keepalive", "close"] : [mode]) reports.push(await trial(disk, m === "keepalive"));
    const result = process.env.KERNEL_LOAD_RESULTS;
    if (result) await writeFile(result, `${JSON.stringify({
        rates, stageMs, p99BudgetMs, lowRate, probeRate, warmSockets, emptyResponse, reports, failed,
    }, null, 2)}\n`,
        { flag: "wx" });
    assert.deepEqual(failed, [], "load integrity or recovery failure");
} finally {
    if (directory) {
        await rm(join(directory, "snapshot.raw"), { force: true });
        await rmdir(directory);
    }
}

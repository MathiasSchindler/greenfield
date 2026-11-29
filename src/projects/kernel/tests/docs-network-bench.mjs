import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import { createHash } from "node:crypto";
import { once } from "node:events";
import { Agent, get } from "node:http";
import { createConnection, createServer } from "node:net";
import { resolve } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { splice } from "../../docs/tests/sync_test_client.mjs";

const [baseline, candidate, roundsArg = "3"] = process.argv.slice(2);
const rounds = Number(roundsArg);
assert(candidate && Number.isInteger(rounds) && rounds >= 1 && rounds <= 10,
    "usage: node docs-network-bench.mjs BASELINE.bin CANDIDATE.bin [rounds]");
const scale = Number(process.env.KERNEL_NETWORK_BENCH_SCALE ?? 1);
assert(Number.isInteger(scale) && scale >= 1 && scale <= 16,
    "KERNEL_NETWORK_BENCH_SCALE must be in 1..16");
const assets = ["/app.js", "/markdown.mjs", "/visual.mjs", "/edit.wasm"];
const noEventIndex = process.env.KERNEL_NET_EVENT_IDX === "0";
const adverse = process.env.KERNEL_NETWORK_ADVERSE === "1";
const turnover = process.env.KERNEL_NETWORK_TURNOVER === "1";
const trace = process.env.KERNEL_NETWORK_TRACE;
assert(!trace || rounds === 1, "a packet capture requires one trial per image");
const linkBuffer = adverse ? ["-object", "filter-buffer,id=impair,netdev=gf,queue=all,interval=4000"] : [];
let expectedAssets;

async function portNumber() {
    const server = createServer().listen(0, "127.0.0.1");
    await once(server, "listening");
    const { port } = server.address();
    await new Promise((ok, fail) => server.close(err => err ? fail(err) : ok()));
    return port;
}

function percentile(samples, p) {
    return [...samples].sort((a, b) => a - b)[Math.ceil(samples.length * p) - 1];
}

function cpuMs(pid) {
    const time = execFileSync("ps", ["-o", "time=", "-p", String(pid)],
        { encoding: "utf8", timeout: 2000 }).trim().split(":").map(Number);
    assert(time.length >= 2 && time.every(Number.isFinite));
    return time.reduce((value, part) => 60 * value + part, 0) * 1000;
}

async function trial(image, label) {
    const deadline = AbortSignal.timeout(35_000);
    const port = await portNumber(), origin = `http://127.0.0.1:${port}`;
    const guest = spawn(process.env.QEMU || "qemu-system-x86_64", [
        "-machine", "q35,accel=tcg", "-cpu", "qemu64,+rdrand", "-m", "64M", "-smp", "1",
        "-nodefaults", "-monitor", "none", "-display", "none", "-serial", "stdio", "-no-reboot",
        "-kernel", resolve(image), "-netdev", `user,id=gf,restrict=on,hostfwd=tcp:127.0.0.1:${port}-10.0.2.15:${port}`,
        "-device", `virtio-net-pci,netdev=gf,disable-legacy=on,mq=on,vectors=6,event_idx=${noEventIndex ? "off" : "on"}`,
        ...linkBuffer,
        ...(trace ? ["-object", `filter-dump,id=trace,netdev=gf,file=${trace}-${label}.pcap,maxlen=96`] : []),
    ], { stdio: ["pipe", "pipe", "inherit"], signal: deadline });
    const exit = once(guest, "close");
    exit.catch(() => {});
    guest.stdin.on("error", () => {});
    let output = "", booted = false, fault, stalled;
    const peers = new Set();
    const assetAgent = adverse ? new Agent({ keepAlive: true, maxSockets: 4 }) : undefined;
    guest.on("error", error => { fault = error; });
    guest.stdout.setEncoding("utf8").on("data", chunk => {
        output += chunk;
        if (!booted && output.includes("greenfield> ")) {
            booted = true;
            guest.stdin.write(`docs ${port}\n`);
        }
    });

    async function peer() {
        const ws = new WebSocket(`${origin.replace("http", "ws")}/sync`, { headers: { Origin: origin } });
        peers.add(ws);
        const messages = [];
        ws.binaryType = "arraybuffer";
        ws.addEventListener("message", event => messages.push(Buffer.from(event.data)));
        await once(ws, "open", { signal: deadline });
        ws.send(Buffer.of(1, 1, 0, 0, 0, 0));
        return {
            ws,
            async next() {
                while (!messages.length) {
                    if (ws.readyState !== WebSocket.OPEN) throw new Error("Docs peer closed early");
                    await delay(1, undefined, { signal: deadline });
                }
                return messages.shift();
            },
            async close() {
                const closed = once(ws, "close", { signal: deadline });
                ws.close();
                await closed;
                peers.delete(ws);
            },
        };
    }

    async function fetchAsset(path) {
        try {
            if (assetAgent) return await new Promise((ok, reject) => {
                let stage = "connect", localPort;
                const request = get(origin + path, { agent: assetAgent, signal: deadline }, async response => {
                    stage = "body";
                    try {
                        assert.equal(response.statusCode, 200);
                        const chunks = [];
                        for await (const chunk of response) chunks.push(chunk);
                        ok(Buffer.concat(chunks));
                    } catch (error) {
                        reject(error);
                    }
                });
                request.on("socket", socket => {
                    localPort = socket.localPort;
                    if (!socket.connecting) stage = "headers";
                    else socket.once("connect", () => { stage = "headers"; localPort = socket.localPort; });
                });
                request.on("error", error => {
                    if (trace) console.log(JSON.stringify({ reset: error.code, path, stage, localPort,
                        reused: request.reusedSocket, guestPort: port, label }));
                    reject(error);
                });
            });
            const response = await fetch(origin + path, { signal: deadline });
            assert.equal(response.status, 200);
            return Buffer.from(await response.arrayBuffer());
        } catch (cause) {
            throw new Error(`fetching ${path}: ${output}`, { cause });
        }
    }

    async function diagnostics(path = "/net-health") {
        const response = await fetch(origin + path, {
            headers: { Connection: "close" }, signal: deadline,
        });
        if (response.status === 404) { await response.arrayBuffer(); return null; }
        assert.equal(response.status, 200);
        return response.json();
    }

    try {
        while (!output.includes(`${origin}\r\n`)) {
            if (fault || guest.exitCode !== null) throw fault ?? new Error(output);
            await delay(20, undefined, { signal: deadline });
        }
        if (turnover) {
            // Resolve the QEMU user network's ARP entry before timing concurrent connects.
            const ready = await fetch(`${origin}/health`, { headers: { Connection: "close" }, signal: deadline });
            assert.equal(ready.status, 200);
            await ready.arrayBuffer();
            return await checkTurnover(origin, deadline);
        }
        const writer = await peer(), reader = await peer();
        assert.deepEqual(await writer.next(), Buffer.of(4));
        assert.deepEqual(await reader.next(), Buffer.of(4));
        const probeCosts = await diagnostics();
        await delay(150, undefined, { signal: deadline });
        const beforeIdle = await diagnostics();
        await delay(150, undefined, { signal: deadline });
        const startIdleCpu = cpuMs(guest.pid);
        await delay(1250, undefined, { signal: deadline });
        const idleCpuMs = cpuMs(guest.pid) - startIdleCpu;
        const afterIdle = await diagnostics();
        const idleTimerArms = afterIdle ? afterIdle.timer_arms - beforeIdle.timer_arms : -1;
        const probeTimerArms = beforeIdle ? beforeIdle.timer_arms - probeCosts.timer_arms : -1;
        if (afterIdle) {
            // Both intervals end with a new connection. Only the longer one includes the quiet window.
            assert(idleTimerArms - probeTimerArms <= 8,
                `quiet subscribed sockets armed ${idleTimerArms} timers vs ${probeTimerArms} in the probe control`);
            assert(afterIdle.irq_waits > beforeIdle.irq_waits, "guest did not enter IRQ-only wait");
        }
        const contents = [];
        for (const asset of assets) contents.push(await fetchAsset(asset));
        const key = createHash("sha256").update(Buffer.concat(contents)).digest("hex");
        if (expectedAssets) assert.equal(key, expectedAssets);
        else expectedAssets = key;

        stalled = createConnection({ port, host: "127.0.0.1" });
        stalled.on("error", error => { if (!["ECONNRESET", "EPIPE"].includes(error.code)) fault ??= error; });
        await once(stalled, "connect", { signal: deadline });
        stalled.pause();
        stalled.write(`GET /visual.mjs HTTP/1.1\r\nHost: 127.0.0.1:${port}\r\n\r\n`.repeat(50));

        let bytes = 0;
        const latency = [], assetLatency = [], edits = [];
        const assetErrors = {};
        const startLoadCpu = cpuMs(guest.pid);
        const start = performance.now();
        await Promise.all([
            ...Array.from({ length: adverse ? 4 : 1 }, async (_, lane) => {
                for (let i = lane; i < 32 * scale; i += adverse ? 4 : 1) {
                    const began = performance.now();
                    const k = i % assets.length;
                    let got;
                    try {
                        got = await fetchAsset(assets[k]);
                    } catch (error) {
                        const code = error.cause?.cause?.code ?? error.cause?.code;
                        if (!adverse || !["ECONNRESET", "EPIPE"].includes(code)) throw error;
                        assetErrors[code] = (assetErrors[code] ?? 0) + 1;
                        continue;
                    }
                    assert.deepEqual(got, contents[k]);
                    assetLatency.push(performance.now() - began);
                    bytes += got.length;
                }
            }),
            (async () => {
                for (let i = 1; i <= 96 * scale; i++) {
                    const message = splice(i, 1, "x".repeat(i === 1 ? 6000 : 1));
                    const record = Buffer.alloc(5 + message.length);
                    record[0] = 3;
                    record.writeUInt32BE(i, 1);
                    message.copy(record, 5);
                    edits.push(record);
                    const sent = performance.now();
                    writer.ws.send(Buffer.concat([Buffer.of(2), message]));
                    const [received, mine] = await Promise.all([reader.next(), writer.next()]);
                    latency.push(performance.now() - sent);
                    assert.deepEqual(received, record);
                    assert.deepEqual(mine, record);
                }
            })(),
        ]);
        const elapsed = performance.now() - start;
        const loadCpuMs = cpuMs(guest.pid) - startLoadCpu;
        const assetFailures = Object.values(assetErrors).reduce((a, b) => a + b, 0);
        assert.equal(assetLatency.length + assetFailures, 32 * scale);
        assert(assetLatency.length, "all requests failed");
        if (assetFailures) console.warn(JSON.stringify({ assetErrors }));
        stalled.destroy();
        await reader.close();
        await writer.close();
        const beginReplay = performance.now();
        const replay = await peer();
        for (const record of edits) assert.deepEqual(await replay.next(), record);
        assert.deepEqual(await replay.next(), Buffer.of(4));
        const replayMs = performance.now() - beginReplay;
        await replay.close();
        const health = await fetch(`${origin}/health`, { signal: deadline });
        assert.equal(health.status, 200);
        const counters = await health.json();
        const network = await diagnostics();
        if (network) assert.equal(network.tx_resets, 0);
        if (network?.event_idx !== undefined) {
            assert.equal(network.event_idx, noEventIndex ? 0 : 1);
            assert(network.queue_frames > network.queue_publishes);
            assert(network.rx_kicks + network.tx_kicks < network.queue_publishes);
        }
        const load = await diagnostics("/net-load");
        return { mixedMs: elapsed, assetMiBs: bytes / 1048576 / (elapsed / 1000),
            editP99Ms: percentile(latency, 0.99), assetP99Ms: percentile(assetLatency, 0.99),
            assetFailures,
            replayMs, loadCpuMs, idleCpuMs, idleTimerArms, probeTimerArms,
            dmaBytes: counters.dma_payload_bytes ?? 0, interrupts: counters.net_interrupts ?? 0,
            poolKiB: network ? network.pool_bytes / 1024 : -1, poolPeak: network?.pool_peak ?? -1,
            txPeak: network?.tx_peak ?? -1, txFull: network?.tx_full ?? -1,
            eventIdx: network?.event_idx ?? -1, queueFrames: network?.queue_frames ?? -1,
            queuePublishes: network?.queue_publishes ?? -1,
            rxKicks: network?.rx_kicks ?? -1, txKicks: network?.tx_kicks ?? -1,
            txDeferrals: load?.tx_deferrals ?? -1, backlogFull: load?.backlog_full ?? -1,
            payloadFull: load?.payload_full ?? -1 };
    } finally {
        assetAgent?.destroy();
        for (const ws of peers) ws.close();
        stalled?.destroy();
        if (guest.exitCode === null && guest.signalCode === null) guest.kill(trace ? "SIGTERM" : "SIGKILL");
        await exit.catch(() => {});
        if (fault) throw fault;
    }
}

async function checkTurnover(origin, deadline) {
    const agent = new Agent({ keepAlive: true, maxSockets: 4 }), sockets = new WeakMap();
    const paths = ["/", "/edit.wasm"];
    let issued = 0, passed = 0, closes = 0, resets = 0;
    const begin = performance.now();
    try {
        await Promise.all(Array.from({ length: 4 }, async () => {
            while (issued < 6000 * scale) {
                const index = issued++;
                await new Promise((ok, fail) => {
                    let stage = "connect", info;
                    const signal = AbortSignal.any([deadline, AbortSignal.timeout(2500)]);
                    const req = get(origin + paths[index % paths.length], { agent, signal }, res => {
                        stage = "body";
                        res.on("error", fail);
                        res.on("end", () => {
                            if (res.statusCode !== 200 || !res.complete)
                                return fail(new Error("incomplete turnover response"));
                            if (res.headers.connection === "close") closes++;
                            passed++;
                            ok();
                        });
                        res.resume();
                    });
                    req.on("socket", socket => {
                        info = sockets.get(socket);
                        if (!info) {
                            info = { requests: 0, port: socket.localPort };
                            sockets.set(socket, info);
                        }
                        info.requests++;
                        if (!socket.connecting) stage = "headers";
                        else socket.once("connect", () => { stage = "headers"; info.port = socket.localPort; });
                    });
                    req.on("error", err => {
                        if (err.code !== "ECONNRESET") return fail(err);
                        resets++;
                        console.log(JSON.stringify({ reset: index, elapsedMs: performance.now() - begin, stage,
                            localPort: info?.port, onSocket: info?.requests, reused: req.reusedSocket }));
                        ok();
                    });
                });
            }
        }));
        return { issued, passed, closes, resets, reqPerS: passed * 1000 / (performance.now() - begin) };
    } finally { agent.destroy(); }
}

const results = [[], []];
for (let round = 0; round < rounds; round++) {
    for (const index of round % 2 ? [1, 0] : [0, 1]) {
        const sample = await trial([baseline, candidate][index], index ? "candidate" : "baseline");
        results[index].push(sample);
        console.log(index ? "candidate" : "baseline", round + 1, JSON.stringify(sample));
    }
}
for (const [i, samples] of results.entries()) {
    const median = Object.fromEntries(Object.keys(samples[0]).map(
        key => [key, +percentile(samples.map(sample => sample[key]), 0.5).toFixed(2)]));
    console.log("median", i ? "candidate" : "baseline", JSON.stringify(median));
}

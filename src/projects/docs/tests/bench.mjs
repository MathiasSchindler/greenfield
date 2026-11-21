import assert from "node:assert/strict";
import { mkdtemp, rmdir, unlink, writeFile } from "node:fs/promises";
import { Agent as HttpAgent, get as httpGet } from "node:http";
import { Agent as HttpsAgent, get as httpsGet } from "node:https";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { atom, launch, op, splice } from "./sync_test_client.mjs";
import { mixedMarkdown } from "./document_fixture.mjs";

const [binary, ...options] = process.argv.slice(2);
const reuse = options[0] === "--reuse";
const args = reuse ? options.slice(1) : options;
const trials = 3;
const ready = Buffer.of(4);
const now = () => performance.now();
const folder = await mkdtemp(join(tmpdir(), "greenfield-docs-bench-"));
const log = join(folder, "log");
await writeFile(log, "");

async function withServer(fn) {
    await writeFile(log, "");
    const running = await launch(binary, log, args);
    try { return await fn(running); }
    finally { await running.stop(); }
}

function quantile(values, p) {
    const sorted = values.slice().sort((a, b) => a - b);
    return sorted[Math.ceil(sorted.length * p) - 1];
}

const ms = n => n.toFixed(2);
const latency = samples => samples.length
    ? [0.5, 0.95, 0.99].map(p => ms(quantile(samples, p))).join(" / ") : "-";

async function counters(origin) {
    const response = await fetch(origin + "/health", { signal: AbortSignal.timeout(3000) });
    assert.equal(response.status, 200);
    const result = await response.json();
    assert.ok(result.writable && result.edits && result.batches && result.sends);
    return result;
}

function request(origin, path, limit = 1500, agent = false) {
    return new Promise((resolve, reject) => {
        const start = now();
        const get = origin.startsWith("https:") ? httpsGet : httpGet;
        const req = get(`${origin}${path}`, { agent, signal: AbortSignal.timeout(limit) }, res => {
            res.on("error", reject);
            res.on("end", () => {
                if (res.statusCode !== 200 || !res.complete)
                    reject(new Error(`${path}: invalid HTTP response (${res.statusCode})`));
                else resolve({ elapsed: now() - start, reused: req.reusedSocket });
            });
            res.resume();
        });
        req.on("error", reject);
    });
}

async function httpBatch(origin, concurrency, count) {
    const start = now(), times = [];
    const Agent = origin.startsWith("https:") ? HttpsAgent : HttpAgent;
    const agent = reuse && new Agent({ keepAlive: true, maxSockets: concurrency });
    let claimed = 0, timeouts = 0, reused = 0;
    try {
        await Promise.all(Array.from({ length: concurrency }, async () => {
            while (claimed < count) {
                const path = claimed++ % 2 ? "/" : "/edit.wasm";
                try {
                    const sample = await request(origin, path, 1500, agent);
                    times.push(sample.elapsed);
                    if (sample.reused) reused++;
                } catch (error) {
                    if (error.code !== "ABORT_ERR") throw error;
                    timeouts++;
                }
            }
        }));
        return { times, timeouts, reused, rate: 1000 * times.length / (now() - start) };
    } finally { if (agent) agent.destroy(); }
}

async function subscribers(server, count) {
    const peers = [];
    for (let slot = 0; slot < count; slot++) {
        const peer = await server.connect();
        assert.deepEqual(await peer.next(), ready);
        peers.push(peer);
    }
    return peers;
}

async function seed(peers, sections) {
    const markdown = mixedMarkdown(sections);
    const bytes = op(1, 1, markdown);
    peers[0].submit(bytes);
    await Promise.all(peers.map(async peer => {
        const frame = await peer.next();
        assert.equal(frame[0], 3);
        assert.equal(frame.readUInt32BE(1), 1);
        assert.deepEqual(frame.subarray(5), bytes);
    }));
    return Array.from(markdown).length;
}

const mix = [
    { text: " **reviewed**", remove: 0 },
    { text: "ready \u2705", remove: 7 },
    { text: "", remove: 6 },
    { text: "\n\n> Reviewed: caf\u00e9 \u6f22\u5b57", remove: 0 }
];

async function edits(peers, before, count, seedSize) {
    assert.equal(count % peers.length, 0);
    const quota = count / peers.length, timers = [], ack = [], distant = [];
    let last = 0;
    const start = now();
    await Promise.all(peers.map(async (peer, id) => {
        let sent = 0;
        function submit() {
            sent++;
            const tick = before + timers.length + 1;
            const index = tick - 2;
            const { text, remove } = mix[index % mix.length];
            const part = index * 37 % (seedSize - 8) + 1;
            const bytes = splice(tick, id + 1, text, {
                anchor: text ? atom(1, 1, part) : undefined,
                deleted: Array.from({ length: remove }, (_, i) => atom(1, 1, part + i + 1))
            });
            timers.push({ at: now(), id });
            peer.submit(bytes);
        }
        submit();
        for (let offset = 1; offset <= count; offset++) {
            const frame = await peer.next();
            const time = now();
            assert.equal(frame[0], 3);
            assert.equal(frame.readUInt32BE(1), before + offset);
            const tx = timers[frame.readUInt32BE(5) - before - 1];
            assert.equal(frame.readUInt32BE(13), tx.id + 1);
            if (tx.id === id) {
                ack.push(time - tx.at);
                last = Math.max(last, time);
                if (sent < quota) submit();
            } else if ((tx.id + 1) % peers.length === id) {
                distant.push(time - tx.at);
            }
        }
    }));
    assert.equal(ack.length, count);
    assert.equal(distant.length, peers.length > 1 ? count : 0);
    return { ack, distant, rate: 1000 * count / (last - start) };
}

async function replay(server, cursor) {
    const start = now();
    const peer = await server.connect(cursor);
    let count = 0;
    for (;;) {
        const frame = await peer.next();
        if (frame[0] === 4) break;
        assert.equal(frame[0], 3);
        assert.equal(frame.readUInt32BE(1), cursor + ++count);
    }
    const elapsed = now() - start;
    await peer.close();
    return { count, elapsed };
}

try {
    const mode = args.includes("--adaptive") ? "adaptive group commit" :
                 args.includes("--batch") ? "bounded group commit" : "one sync per edit";
    const secure = args.includes("--tls");
    const transport = secure ? "HTTPS/WSS" : "HTTP/WS";
    console.log(`Docs loopback benchmark (${process.platform}/${process.arch}, Node ${process.version}; ${transport}; ${mode}; latency in ms)`);
    console.log(`${secure ? "HTTPS" : "HTTP"}: 600 requests/trial, alternating HTML and Wasm, ` +
                `${reuse ? "reusing connections where possible" : "new TCP connection per request"}.`);
    const http = await withServer(async server => {
        const rows = [];
        for (const clients of [1, 4, 8]) {
            await httpBatch(server.origin, clients, 32);
            const data = [];
            for (let i = 0; i < trials; i++) data.push(await httpBatch(server.origin, clients, 600));
            rows.push({ clients, "req/s": Math.round(quantile(data.map(d => d.rate), 0.5)),
                "HTTP p50/95/99": latency(data.flatMap(d => d.times)),
                reused: data.reduce((sum, d) => sum + d.reused, 0),
                timeouts: data.reduce((sum, d) => sum + d.timeouts, 0) });
        }
        return rows;
    });
    console.table(http);

    console.log("Editing: 256 mixed edits/trial after 32 warm-up edits on a 30-section Markdown document.");
    console.log("Mix: formatted inserts, replacements, deletions and multiline Unicode inserts; one outstanding edit per writer.");
    const editRows = [], phaseRows = [];
    for (const editors of [1, 2, 4, 8]) {
        const data = [];
        for (let i = 0; i < trials; i++) data.push(await withServer(async server => {
            const peers = await subscribers(server, editors);
            const seedSize = await seed(peers, 30);
            await edits(peers, 1, 32, seedSize);
            const result = await edits(peers, 33, 256, seedSize);
            for (const peer of peers) await peer.close();
            return { ...result, counters: await counters(server.origin) };
        }));
        editRows.push({ editors, "edits/s": Math.round(quantile(data.map(d => d.rate), 0.5)),
            "ack p50/95/99": latency(data.flatMap(d => d.ack)),
            "peer p50/95/99": latency(data.flatMap(d => d.distant)) });
        const sum = name => data.reduce((total, d) => total + d.counters[name], 0);
        const average = (time, count) => (sum(time) / sum(count) / 1000000).toFixed(3);
        phaseRows.push({ editors, "edits/sync": (sum("edits") / sum("batches")).toFixed(2),
            "validate/edit": average("validation_ns", "edits"), "queue/edit": average("queue_ns", "edits"),
            "write/batch": average("write_ns", "batches"), "sync/batch": average("sync_ns", "batches"),
            "durable-to-send": average("broadcast_ns", "sends") });
    }
    console.table(editRows);
    console.log("Server phase averages in ms (including warm-up edits).");
    console.table(phaseRows);

    console.log("Reconnect: WebSocket handshake through end of replay.");
    const replayRows = await withServer(async server => {
        const [writer] = await subscribers(server, 1);
        const seedSize = await seed([writer], 3);
        const height = 1024;
        await edits([writer], 1, height, seedSize);
        const rows = [];
        for (const backlog of [0, 64, 512, height]) {
            const samples = [];
            for (let i = 0; i < 15; i++) {
                const result = await replay(server, 1 + height - backlog);
                assert.equal(result.count, backlog);
                samples.push(result.elapsed);
            }
            rows.push({ workload: "idle", backlog, samples: samples.length, "p50/95/99": latency(samples) });
        }
        const live = [];
        for (let i = 0; i < trials; i++) {
            const before = 1 + height + i * 64;
            const [, ...replays] = await Promise.all([
                edits([writer], before, 64, seedSize),
                ...Array.from({ length: 4 }, () => replay(server, before - 512))
            ]);
            live.push(...replays);
        }
        assert.ok(live.every(r => r.count >= 512 && r.count <= 576));
        const depths = live.map(r => r.count);
        rows.push({ workload: "4 reconnects + writer", backlog: `${Math.min(...depths)}-${Math.max(...depths)}`,
            samples: live.length, "p50/95/99": latency(live.map(r => r.elapsed)) });
        return rows;
    });
    console.table(replayRows);

    await withServer(async server => {
        const peers = await subscribers(server, 8);
        const seedSize = await seed(peers, 30);
        const ninth = request(server.origin, "/", 200).then(({ elapsed }) => `HTTP 200 in ${ms(elapsed)} ms`, error => {
            if (error.code !== "ABORT_ERR") throw error;
            return "timed out at the 200 ms deadline";
        });
        const baseline = await edits(peers, 1, 32, seedSize);
        console.log(`At 8 active editors: ninth connection ${await ninth}; existing editor ack p50/95/99: ${latency(baseline.ack)} ms.`);
        const start = now();
        const [{ elapsed: waited }, release] = await Promise.all([
            request(server.origin, "/"),
            delay(100).then(async () => { await peers[0].close(); return now() - start; })
        ]);
        console.log(`With a slot freed after ${ms(release)} ms, waiting HTTP request succeeded in ${ms(waited)} ms.`);
    });
} finally {
    await unlink(log);
    await rmdir(folder);
}

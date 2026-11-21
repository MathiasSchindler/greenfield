import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { mkdtemp, readFile, rmdir, stat, unlink, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { atom, launch, splice } from "./sync_test_client.mjs";

const [server, wasm, ...args] = process.argv.slice(2);
const ready = Buffer.of(4);
const rounds = 24;
const wasmBytes = await readFile(wasm);
const module = await WebAssembly.compile(wasmBytes);
const digest = body => createHash("sha256").update(body).digest("hex");
const clientFile = name => readFile(new URL(`../client/${name}`, import.meta.url));
const parts = await Promise.all(["app.js", "markdown.mjs", "visual.mjs"].map(clientFile));
const bundle = digest([...parts, wasmBytes].map(digest).join("\n") + "\n");
const assets = await Promise.all([
    ["/", "text/html", "index.html"],
    ["/app.js", "text/javascript", "app.js"],
    ["/markdown.mjs", "text/javascript", "markdown.mjs"],
    ["/edit.wasm", "application/wasm"]
].map(async ([path, mime, file]) => ({
    path, mime, body: path === "/" ? Buffer.from((await clientFile(file)).toString()
        .replace('src="/app.js"', `src="/assets/${bundle}/app.js"`)) : file ? await clientFile(file) : wasmBytes
})));

async function fetchAsset(origin, { path, mime, body }) {
    const response = await fetch(origin + path, {
        headers: { Connection: "close" }, signal: AbortSignal.timeout(3000)
    });
    assert.equal(response.status, 200, path);
    assert.equal(response.headers.get("content-type").split(";")[0], mime, path);
    assert.deepEqual(Buffer.from(await response.arrayBuffer()), body, path);
}

async function replica() {
    const core = (await WebAssembly.instantiate(module)).exports;
    return {
        apply(bytes, expected = 0) {
            new Uint8Array(core.memory.buffer, core.edit_input(), bytes.length).set(bytes);
            assert.equal(core.edit_apply(bytes.length), expected);
        },
        text() {
            return new TextDecoder("utf-8", { fatal: true }).decode(
                new Uint8Array(core.memory.buffer, core.edit_text(), core.edit_render()));
        }
    };
}

const key = bytes => bytes.subarray(0, 12).toString("hex");

async function receive(peer, after, operations) {
    const remaining = new Map(operations.map(bytes => [key(bytes), bytes]));
    const frames = [];
    for (let i = 1; i <= operations.length; i++) {
        const frame = await peer.next();
        assert.equal(frame[0], 3, "expected a committed record");
        assert.equal(frame.readUInt32BE(1), after + i, "expected the next cursor");
        const bytes = frame.subarray(5);
        assert.deepEqual(bytes, remaining.get(key(bytes)), "unexpected, duplicate, or changed operation");
        remaining.delete(key(bytes));
        peer.model.apply(bytes, peer.optimistic === key(bytes) ? 1 : 0);
        frames.push(frame);
    }
    return frames;
}

const dir = await mkdtemp(join(tmpdir(), "greenfield-docs-concurrent-"));
const log = join(dir, "log");
await writeFile(log, "");
let running;

try {
    const started = performance.now();
    running = await launch(server, log, args);
    const peers = [];
    for (let i = 0; i < 4; i++) {
        const peer = await running.connect();
        assert.deepEqual(await peer.next(), ready);
        peers.push({ ...peer, model: await replica() });
    }
    const journal = [];
    let expected = "", retry;
    for (let round = 0; round < rounds; round++) {
        const tick = round * 2 + 1;
        const label = String(round).padStart(2, "0");
        const base = splice(tick, 1, `abcd${label}\n`);
        peers[0].submit(base);
        const seed = await Promise.all(peers.map(peer => receive(peer, journal.length, [base])));
        journal.push(...seed[0]);

        const [a, b, c, d] = [1, 2, 3, 4].map(part => atom(tick, 1, part));
        const edits = [
            splice(tick + 1, 1, "L", { anchor: a, deleted: [b, c] }),
            splice(tick + 1, 2, "R", { anchor: b, deleted: [c, d] }),
            splice(tick + 1, 3, "", { deleted: [b, c, d] }),
            splice(tick + 1, 4, "\u{1f642}", { anchor: c })
        ];
        retry = edits[0];
        const requests = assets.map(asset => fetchAsset(running.origin, asset));
        for (const [i, peer] of peers.entries()) {
            peer.optimistic = key(edits[i]);
            peer.model.apply(edits[i]);
            peer.submit(edits[i]);
        }
        const [broadcasts] = await Promise.all([
            Promise.all(peers.map(peer => receive(peer, journal.length, edits))),
            Promise.all(requests)
        ]);
        expected = `aLR\u{1f642}${label}\n` + expected;
        for (const [i, peer] of peers.entries()) {
            peer.optimistic = undefined;
            assert.deepEqual(broadcasts[i], broadcasts[0], `round ${round}: peers saw different log order`);
            assert.equal(peer.model.text(), expected, `round ${round}, replica ${i}: edits did not converge`);
        }
        journal.push(...broadcasts[0]);
    }

    const { size } = await stat(log);
    const health = await fetch(running.origin + "/health", { signal: AbortSignal.timeout(3000) });
    assert.equal(health.status, 200);
    const metrics = await health.json();
    assert.equal(metrics.edits, journal.length);
    assert.equal(metrics.writable, true);
    if (args.includes("--batch") || args.includes("--adaptive"))
        assert.ok(metrics.batches < metrics.edits, "no edits shared a sync");
    else assert.equal(metrics.batches, metrics.edits);
    if (args.includes("--adaptive")) assert(metrics.timed_batches > 0, "active writers did not enter batching mode");
    const collision = Buffer.from(retry);
    collision[collision.length - 1] = "Z".charCodeAt(0);
    peers[0].submit(retry);
    peers[1].submit(collision);
    const [ack, rejection] = await Promise.all([peers[0].next(), peers[1].next()]);
    assert.deepEqual(ack, Buffer.concat([Buffer.of(5), retry.subarray(0, 12)]));
    assert.deepEqual(rejection, Buffer.of(6, 2), "reusing an operation ID with different content must fail");
    assert.equal((await stat(log)).size, size, "retry or rejection changed the journal");

    await running.stop();
    running = await launch(server, log);
    const fresh = { ...await running.connect(), model: await replica() };
    const replay = await receive(fresh, 0, journal.map(frame => frame.subarray(5)));
    assert.deepEqual(replay, journal, "restart changed the committed journal");
    assert.deepEqual(await fresh.next(), ready);
    assert.equal(fresh.model.text(), expected);
    console.log(`docs check: ${rounds * assets.length} HTTP responses, ${journal.length} durable edits in ${metrics.batches} batches, ` +
        `4 convergent replicas, conflicting ID rejection and exact restart replay (${Math.round(performance.now() - started)} ms)`);
} finally {
    await running?.stop();
    await unlink(log);
    await rmdir(dir);
}

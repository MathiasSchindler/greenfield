import assert from "node:assert/strict";
import { appendFile, mkdtemp, readFile, rmdir, stat, unlink, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { atom, launch, op, splice } from "./sync_test_client.mjs";
import { nearCapacity } from "./document_fixture.mjs";

const [server, wasm, checkWasm, ...serverArgs] = process.argv.slice(2);
for (const file of [wasm, checkWasm]) {
    const module = await WebAssembly.compile(await readFile(file));
    assert.deepEqual(WebAssembly.Module.imports(module), [], `${file} must not import a runtime`);
    if (file === checkWasm) assert.equal((await WebAssembly.instantiate(module)).exports.check_core(), 0);
}

const folder = await mkdtemp(join(tmpdir(), "greenfield-docs-check-"));
const log = join(folder, "log");
await writeFile(log, "");
let running;

async function record(peer, cursor, bytes) {
    const frame = await peer.next();
    assert.equal(frame[0], 3);
    assert.equal(frame.readUInt32BE(1), cursor);
    assert.deepEqual(frame.subarray(5), bytes);
}

try {
    running = await launch(server, log, serverArgs);
    async function get(path, headers = {}) {
        return fetch(running.origin + path, { headers, signal: AbortSignal.timeout(3000) });
    }
    const page = await get("/");
    assert.equal(page.status, 200);
    assert.equal(page.headers.get("cache-control"), "no-cache");
    const etag = page.headers.get("etag");
    assert.match(etag, /^"[a-f0-9]{64}"$/);
    const html = await page.text();
    const prefix = html.match(/src="(\/assets\/[a-f0-9]{64}\/)app\.js"/)?.[1];
    assert(prefix);
    const validated = await get("/", { "If-None-Match": `"different", W/${etag}` });
    assert.equal(validated.status, 304);
    assert.equal(validated.headers.get("etag"), etag);
    assert.equal(await validated.text(), "");
    const changed = await get("/", { "If-None-Match": '"different"' });
    assert.equal(changed.status, 200);
    assert.equal(await changed.text(), html);
    for (const file of ["app.js", "visual.mjs", "markdown.mjs", "edit.wasm"]) {
        const [versioned, legacy] = await Promise.all([get(prefix + file), get("/" + file)]);
        assert.equal(versioned.status, 200);
        assert.equal(versioned.headers.get("cache-control"), "public, max-age=31536000, immutable");
        assert.equal(legacy.headers.get("cache-control"), "no-store");
        assert.deepEqual(await versioned.arrayBuffer(), await legacy.arrayBuffer());
    }
    const unknown = await get(prefix.replace(/[a-f0-9](?=\/$)/, c => c === "0" ? "1" : "0") + "app.js");
    assert.equal(unknown.status, 404);
    assert.equal(unknown.headers.get("cache-control"), "no-store");
    await unknown.arrayBuffer();
    const response = await fetch(`${running.origin}/edit.wasm`, { signal: AbortSignal.timeout(3000) });
    assert.equal(response.headers.get("content-type"), "application/wasm");
    assert.deepEqual(Buffer.from(await response.arrayBuffer()), await readFile(wasm));
    const preview = await fetch(`${running.origin}/markdown.mjs`, { signal: AbortSignal.timeout(3000) });
    assert.equal(preview.headers.get("content-type"), "text/javascript; charset=utf-8");
    assert.equal(await preview.text(), await readFile(new URL("../client/markdown.mjs", import.meta.url), "utf8"));
    const a = await running.connect(), b = await running.connect();
    assert.deepEqual(await a.next(), Buffer.from([4]));
    assert.deepEqual(await b.next(), Buffer.from([4]));
    const base = op(1, 1, "🙂漢");
    a.submit(base);
    await record(a, 1, base);
    await record(b, 1, base);
    const left = op(2, 1, "a", 1), right = op(2, 2, "b", 1);
    a.submit(left);
    b.submit(right);
    const two = await a.next(), three = await a.next();
    assert.equal(two.readUInt32BE(1), 2);
    assert.equal(three.readUInt32BE(1), 3);
    const leftFirst = two.subarray(5).equals(left);
    assert.deepEqual(two.subarray(5), leftFirst ? left : right);
    assert.deepEqual(three.subarray(5), leftFirst ? right : left);
    assert.deepEqual(await b.next(), two);
    assert.deepEqual(await b.next(), three);

    const lost = op(3, 1, "!", 2);
    a.submit(lost);
    a.ws.close(); // The sender does not process its durable reply.
    await record(b, 4, lost);
    await running.stop();
    const length = (await stat(log)).size;
    const partial = Buffer.alloc(13);
    partial.write("DCR1");
    partial.writeUInt32BE(33, 4); // Full header, truncated operation body.
    await appendFile(log, partial);
    running = await launch(server, log, serverArgs);
    assert.equal((await stat(log)).size, length);
    const fresh = await running.connect();
    await record(fresh, 1, base);
    await record(fresh, 2, leftFirst ? left : right);
    await record(fresh, 3, leftFirst ? right : left);
    await record(fresh, 4, lost);
    assert.deepEqual(await fresh.next(), Buffer.from([4]));
    const retry = await running.connect(3);
    await record(retry, 4, lost);
    assert.deepEqual(await retry.next(), Buffer.from([4]));
    retry.submit(lost);
    assert.deepEqual(await retry.next(), Buffer.concat([Buffer.from([5]), lost.subarray(0, 12)]));
    assert.equal((await stat(log)).size, length);
    console.log("docs check: shared RGA fixtures, Wasm imports, broadcast, restart, tail recovery and retry OK");

    await running.stop();
    await writeFile(log, "");
    running = await launch(server, log, serverArgs);
    const large = await running.connect();
    assert.deepEqual(await large.next(), Buffer.of(4));
    const markdown = nearCapacity(16384);
    const seed = op(1, 1, markdown);
    large.submit(seed);
    await record(large, 1, seed);
    const lastPart = Array.from(markdown).length;
    const parts = Array.from({ length: 5000 }, (_, i) => atom(1, 1, lastPart - i));
    const largeDelete = splice(2, 1, "", { deleted: parts });
    assert.ok(largeDelete.length > 65535, "deleting a large range needs a 64-bit WebSocket length");
    large.submit(largeDelete);
    await record(large, 2, largeDelete);
    const fullSize = (await stat(log)).size;
    large.submit(op(3, 1, "overflow"));
    assert.deepEqual(await large.next(), Buffer.of(6, 4), "tombstones still count toward the history limit");
    assert.equal((await stat(log)).size, fullSize, "a rejected edit did not change the journal");
    await running.stop();
    running = await launch(server, log, serverArgs);
    const replay = await running.connect();
    await record(replay, 1, seed);
    await record(replay, 2, largeDelete);
    assert.deepEqual(await replay.next(), Buffer.of(4));
    const { instance: { exports: core } } = await WebAssembly.instantiate(await readFile(wasm));
    for (const edit of [seed, largeDelete]) {
        new Uint8Array(core.memory.buffer, core.edit_input(), edit.length).set(edit);
        assert.equal(core.edit_apply(edit.length), 0);
    }
    const value = new TextDecoder().decode(new Uint8Array(core.memory.buffer, core.edit_text(), core.edit_render()));
    assert.ok(value === Array.from(markdown).slice(0, -5000).join(""),
        "large deletion and restart preserve the exact remaining Markdown");
    console.log("docs check: full 16,384-character history, large frames, capacity rejection and restart replay OK");
} finally {
    await running?.stop();
    await unlink(log);
    await rmdir(folder);
}

import assert from "node:assert/strict";
import { once } from "node:events";
import { copyFile, mkdtemp, rmdir, stat, unlink, writeFile } from "node:fs/promises";
import { request } from "node:http";
import { connect } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { launch, splice } from "./sync_test_client.mjs";

const [binary, profile] = process.argv.slice(2);
const dir = await mkdtemp(join(tmpdir(), "greenfield-docs-recovery-"));
const log = join(dir, "log"), backup = join(dir, "backup");
await writeFile(log, "");
await writeFile(backup, "");
const ready = Buffer.of(4), rejected = Buffer.of(6, 5);
const base = splice(1, 1, "Saved");
const next = splice(2, 1, "Pending");
let running;

async function open(cursor = 0) {
    return running.connect(cursor);
}

async function record(peer, cursor, bytes) {
    const frame = await peer.next();
    assert.equal(frame[0], 3);
    assert.equal(frame.readUInt32BE(1), cursor);
    assert.deepEqual(frame.subarray(5), bytes);
}

async function health() {
    const response = await fetch(running.origin + "/health", { signal: AbortSignal.timeout(3000) });
    assert.equal(response.status, 200);
    return response.json();
}

function closed(socket, event, ms = 3000) {
    return once(socket, event, { signal: AbortSignal.timeout(ms) });
}

function maskedFrame(opcode, payload) {
    const mask = Buffer.of(1, 2, 3, 4);
    return Buffer.concat([Buffer.of(0x80 | opcode, 0x80 | payload.length), mask,
                          payload.map((byte, i) => byte ^ mask[i % mask.length])]);
}

async function checkPartialFrame() {
    const req = request(`${running.origin}/sync`, { headers: {
        Connection: "Upgrade", Upgrade: "websocket", Origin: running.origin,
        "Sec-WebSocket-Version": "13", "Sec-WebSocket-Key": "dGhlIHNhbXBsZSBub25jZQ=="
    } });
    const upgraded = closed(req, "upgrade");
    req.end();
    let socket;
    try {
        const [response, connection, head] = await upgraded;
        socket = connection;
        assert.equal(response.statusCode, 101);
        socket.setNoDelay(true);
        let received = head;
        socket.on("data", chunk => { received = Buffer.concat([received, chunk]); });
        async function expectBytes(bytes) {
            const signal = AbortSignal.timeout(3000);
            while (received.length < bytes.length) await once(socket, "data", { signal });
            assert.deepEqual(received.subarray(0, bytes.length), bytes);
            received = received.subarray(bytes.length);
        }
        socket.write(maskedFrame(2, Buffer.of(1, 1, 0, 0, 0, 1)));
        await expectBytes(Buffer.of(0x82, 1, 4));
        const ping = maskedFrame(9, Buffer.of(0x6f, 0x6b));
        socket.write(ping.subarray(0, 1));
        await delay(50);
        assert.equal(received.length, 0, "server replied before receiving a complete frame");
        socket.write(ping.subarray(1));
        await expectBytes(Buffer.of(0x8a, 2, 0x6f, 0x6b));

        const expired = closed(socket, "close", 7000);
        socket.write(ping.subarray(0, -1));
        await expired;
        assert.equal(received.length, 0, "server replied to an incomplete frame");
    } finally { socket?.destroy(); req.destroy(); }
}

try {
    running = await launch(binary, log, ["--adaptive"]);
    const peer = await open();
    assert.deepEqual(await peer.next(), ready);
    peer.submit(base); // A lone edit must flush without another socket event.
    await record(peer, 1, base);
    assert.equal((await health()).timed_batches, 0, "a lone writer did not wait for a batch");

    const { port } = new URL(running.origin);
    const idle = connect({ host: "127.0.0.1", port: Number(port) });
    try {
        await once(idle, "connect", { signal: AbortSignal.timeout(3000) });
        const expired = closed(idle, "close", 7000);
        idle.write("GET / HTTP/1.1\r\n");
        await expired;
    } finally { idle.destroy(); }
    assert.equal((await health()).timeouts, 1);
    await checkPartialFrame();
    assert.equal(peer.ws.readyState, WebSocket.OPEN, "the intact peer was disconnected");
    assert.equal((await health()).timeouts, 2);
    await running.stop();
    const { size } = await stat(log);
    await copyFile(log, backup);
    running = await launch(binary, backup);
    const restored = await open();
    await record(restored, 1, base);
    assert.deepEqual(await restored.next(), ready);
    await running.stop();

    if (profile === "debug") {
        for (const [fault, saved] of [["--test-disk-full", false], ["--test-sync-failure", true]]) {
            await copyFile(backup, log);
            running = await launch(binary, log, ["--batch", fault]);
            const writer = await open(1), observer = await open(1);
            assert.deepEqual(await writer.next(), ready);
            assert.deepEqual(await observer.next(), ready);
            writer.submit(next);
            assert.deepEqual(await writer.next(), rejected, "writer was not told the edit failed");
            assert.deepEqual(await observer.next(), rejected, "unconfirmed edit reached another client");
            assert.equal((await health()).writable, false);
            assert.equal((await health()).edits, 0);
            assert.equal((await stat(log)).size, size + (saved ? 12 + next.length : 0));
            await running.stop();
            if (saved) {
                running = await launch(binary, log, ["--batch"]);
                const recovered = await open(1);
                await record(recovered, 2, next);
                assert.deepEqual(await recovered.next(), ready);
                recovered.submit(next);
                assert.deepEqual(await recovered.next(), Buffer.concat([Buffer.of(5), next.subarray(0, 12)]));
                await running.stop();
            }
        }

        await copyFile(backup, log);
        running = await launch(binary, log, ["--batch", "--test-crash-write"]);
        const writer = await open(1);
        assert.deepEqual(await writer.next(), ready);
        const messages = [];
        writer.ws.addEventListener("message", event => messages.push(event.data));
        const disconnected = closed(writer.ws, "close");
        writer.submit(next);
        await disconnected;
        assert.deepEqual(messages, [], "partial write was acknowledged");
        await running.stop();
        assert.equal((await stat(log)).size, size + 13, "fault did not leave a partial record");
        running = await launch(binary, log, ["--batch"]);
        const recovered = await open();
        await record(recovered, 1, base);
        assert.deepEqual(await recovered.next(), ready);
        assert.equal((await stat(log)).size, size);
    }

    console.log("docs check: lone edit flush, incomplete HTTP and WebSocket input deadlines, and backup restore OK" +
        (profile === "debug" ? "; simulated disk-full, sync failure and partial-write crash OK" : ""));
} finally {
    await running?.stop();
    await unlink(backup);
    await unlink(log);
    await rmdir(dir);
}

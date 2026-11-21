import assert from "node:assert/strict";
import { once } from "node:events";
import { mkdtemp, rmdir, unlink, writeFile } from "node:fs/promises";
import { Agent, get } from "node:https";
import { connect as tcpConnect } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { connect as tlsConnect } from "node:tls";
import { setTimeout as delay } from "node:timers/promises";
import { launch } from "./sync_test_client.mjs";

const [binary, chain, key] = process.argv.slice(2);
const dir = await mkdtemp(join(tmpdir(), "greenfield-docs-tls-"));
const log = join(dir, "log");
await writeFile(log, "");
let running;

function asset(origin, path, agent) {
    return new Promise((resolve, reject) => {
        const req = get(origin + path, { agent, signal: AbortSignal.timeout(3000) }, response => {
            response.on("error", reject);
            response.resume().on("end", () => {
                try {
                    assert.equal(response.statusCode, 200);
                    resolve({ socket: req.socket, reused: req.reusedSocket, connection: response.headers.connection });
                } catch (error) { reject(error); }
            });
        });
        req.on("error", reject);
    });
}

try {
    running = await launch(binary, log, ["--tls", chain, key]);
    const port = Number(new URL(running.origin).port);
    const options = { host: "127.0.0.1", port, ALPNProtocols: ["h2", "http/1.1"] };
    const socket = tlsConnect(options);
    try {
        await once(socket, "secureConnect", { signal: AbortSignal.timeout(3000) });
        assert.equal(socket.authorized, true);
        assert.equal(socket.getProtocol(), "TLSv1.3");
        assert.equal(socket.getCipher().standardName, "TLS_AES_128_GCM_SHA256");
        assert.equal(socket.alpnProtocol, "http/1.1");
    } finally { socket.destroy(); }

    const old = tlsConnect({ ...options, maxVersion: "TLSv1.2" });
    try {
        await assert.rejects(once(old, "secureConnect", { signal: AbortSignal.timeout(3000) }),
            error => error.code !== "ABORT_ERR");
    } finally { old.destroy(); }

    const bad = tcpConnect({ host: "127.0.0.1", port });
    try {
        await once(bad, "connect", { signal: AbortSignal.timeout(3000) });
        const closed = once(bad, "close", { signal: AbortSignal.timeout(3000) });
        bad.write(Buffer.of(22, 3));
        await delay(20);
        bad.write(Buffer.of(3, 0, 1, 0)); // An incomplete ClientHello sits behind a complete record.
        bad.end();
        await closed;
    } finally { bad.destroy(); }

    const agent = new Agent({ keepAlive: true, maxSockets: 1 });
    let stalled;
    try {
        const first = await asset(running.origin, "/", agent);
        assert.equal(first.connection, "keep-alive");
        for (let i = 2; i <= 128; i++) {
            const result = await asset(running.origin, "/edit.wasm", agent);
            assert.equal(result.socket, first.socket);
            assert.equal(result.reused, true);
            assert.equal(result.connection, i === 128 ? "close" : "keep-alive");
        }
        const next = await asset(running.origin, "/app.js", agent);
        assert.notEqual(next.socket, first.socket);
        assert.equal(next.reused, false);

        stalled = tcpConnect({ host: "127.0.0.1", port });
        await once(stalled, "connect", { signal: AbortSignal.timeout(3000) });
        const deadlines = [stalled, next.socket].map(s => once(s, "close", { signal: AbortSignal.timeout(7000) }));
        stalled.write(Buffer.of(22, 3));
        await Promise.all(deadlines);
    } finally { stalled?.destroy(); agent.destroy(); }

    const pipeline = tlsConnect(options);
    try {
        await once(pipeline, "secureConnect", { signal: AbortSignal.timeout(3000) });
        const chunks = [];
        pipeline.on("data", chunk => chunks.push(chunk));
        const end = once(pipeline, "end", { signal: AbortSignal.timeout(3000) });
        const host = new URL(running.origin).host;
        pipeline.write(`GET /missing HTTP/1.1\r\nHost: ${host}\r\n\r\n` +
                       `GET /health HTTP/1.1\r\nHost: ${host}\r\nConnection: close\r\n\r\n`);
        await end;
        const [first, second, body] = Buffer.concat(chunks).toString().split("\r\n\r\n");
        assert.match(first, /^HTTP\/1\.1 404 /);
        assert.match(first, /(?:^|\r\n)Connection: keep-alive\r\n/);
        assert.match(first, /(?:^|\r\n)Content-Length: 0$/);
        assert.match(second, /^HTTP\/1\.1 200 /);
        assert.match(second, /(?:^|\r\n)Connection: close\r\n/);
        assert.equal(JSON.parse(body).writable, true);
    } finally { pipeline.destroy(); }

    const response = await fetch(running.origin + "/health", { signal: AbortSignal.timeout(3000) });
    assert.equal(response.status, 200);
    const health = await response.json();
    assert.equal(health.writable, true);
    assert.ok(health.tls_rejected >= 1);
    assert.equal(health.timeouts, 2);
    console.log("docs TLS: certificate verified, TLS 1.3 and HTTP/1.1 negotiated; older TLS rejected and stalled handshake expired");
    console.log("docs TLS: HTTPS socket reused through request 128, idle socket expired, and pipelined responses stayed in order");
} finally {
    await running?.stop();
    await unlink(log);
    await rmdir(dir);
}

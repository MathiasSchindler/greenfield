import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { closeSync, openSync, readSync } from "node:fs";
import { Agent, get } from "node:http";

const [, , target = "http://127.0.0.1:18084", countArg = "2000", clientsArg = "8", snapshot, selector] = process.argv;
const origin = new URL(target);
const count = Number(countArg), clients = Number(clientsArg);
assert(origin.protocol === "http:" && origin.hostname === "127.0.0.1" &&
    !origin.username && !origin.password && !origin.search && origin.pathname === "/",
"benchmark requires a loopback HTTP address");
assert(Number.isInteger(count) && count >= 5 && count <= 10000 &&
    Number.isInteger(clients) && clients >= 1 && clients <= 32);
assert(!selector || (snapshot && selector === "--prefix-tail"));
const prefixTail = selector === "--prefix-tail";
const paths = [
    "/api/record/1-2",
    "/api/search?q=Goethe",
    "/api/search?q=Berlin",
    "/api/search?q=Munchen",
    "/api/search?q=Biblioth&prefix=1",
];
const deadline = AbortSignal.timeout(30000);
const agents = Array.from({ length: clients }, () => new Agent({ keepAlive: true, maxSockets: 1 }));

function recordPaths(file, records) {
    const fd = openSync(file, "r");
    try {
        const header = Buffer.alloc(128), id = Buffer.alloc(8);
        assert.equal(readSync(fd, header, 0, header.length, 0), header.length);
        assert.equal(header.readBigUInt64LE(16), BigInt(records));
        const directory = Number(header.readBigUInt64LE(32) + header.readBigUInt64LE(64));
        return Array.from({ length: count }, (_, i) => {
            const row = Math.floor(i * records / count);
            assert.equal(readSync(fd, id, 0, id.length, directory + row * 24), id.length);
            let packed = id.readBigUInt64LE(), text = "";
            while (packed) {
                const digit = Number(packed & 15n);
                assert(digit >= 1 && digit <= 12, "invalid packed authority ID");
                text += "0123456789-X"[digit - 1];
                packed >>= 4n;
            }
            assert(text);
            return `/api/record/${text}`;
        });
    } finally { closeSync(fd); }
}

function request(path, agent = agents[0]) {
    return new Promise((ok, reject) => {
        const req = get(new URL(path, origin), { agent, signal: deadline }, async res => {
            try {
                assert.equal(res.statusCode, 200, path);
                const bytes = [];
                for await (const chunk of res) bytes.push(chunk);
                ok(JSON.parse(Buffer.concat(bytes)));
            } catch (error) {
                reject(error);
            }
        });
        req.on("error", error => reject(new Error(`${path} (reused socket: ${req.reusedSocket})`, { cause: error })));
    });
}

const health = await request("/health");
assert.equal(health.partial, 0, "use the full GND snapshot");
const routes = snapshot ? recordPaths(snapshot, health.records) : paths;
if (prefixTail) {
    const prefixes = ["universit", "histor", "biblioth", "german"];
    for (let i = 0; i < routes.length; i += 2)
        routes[i] = `/api/search?q=${prefixes[i / 2 % prefixes.length]}&prefix=1&limit=50&after=${1 + i * 7013 % health.records}`;
}
const expected = [];
for (const path of snapshot ? [] : paths) {
    const body = await request(path);
    assert(body.id === "1-2" || body.results?.length, `no matches: ${path}`);
    expected.push(JSON.stringify(body));
}
for (const agent of agents.slice(1)) await request("/health", agent);
const timings = [];
const replies = [];
const recordTimings = [];
const start = performance.now();
const lanes = Array.from({ length: clients }, () => []);
// Rotate lanes on each round so alternating cheap and expensive routes share each socket.
for (let i = 0; i < count; i++) lanes[(i + Math.floor(i / clients)) % clients].push(i);
await Promise.all(agents.map(async (agent, lane) => {
    for (const i of lanes[lane]) {
        const index = i % routes.length;
        const sent = performance.now();
        const body = await request(routes[index], agent);
        const ms = performance.now() - sent;
        timings.push(ms);
        if (snapshot) {
            if (prefixTail && i % 2 === 0) assert(Array.isArray(body.results) && body.results.length <= 50);
            else {
                assert.equal(body.id, routes[index].slice("/api/record/".length));
                recordTimings.push(ms);
            }
            replies[i] = body;
        } else assert.equal(JSON.stringify(body), expected[index]);
    }
}));
const elapsed = performance.now() - start;
timings.sort((a, b) => a - b);
recordTimings.sort((a, b) => a - b);
const p = (list, rank) => +list[Math.ceil(rank * list.length) - 1].toFixed(2);
const digest = createHash("sha256");
for (const body of snapshot ? replies : expected) digest.update((snapshot ? JSON.stringify(body) : body) + "\n");
const final = await request("/health");
for (const agent of agents) agent.destroy();
console.log(JSON.stringify({ workload: prefixTail ? "prefix-tail" : snapshot ? "spread-records" : "mixed",
    responseSha256: digest.digest("hex"),
    records: health.records, workers: health.workers, clients, requests: timings.length,
    requestsPerSecond: Math.round(timings.length * 1000 / elapsed), p50Ms: p(timings, 0.5), p99Ms: p(timings, 0.99),
    ...(prefixTail && { recordP99Ms: p(recordTimings, 0.99) }),
    ...(final.cacheHits !== undefined && { cacheHits: final.cacheHits - health.cacheHits,
        earlyFlushes: final.earlyFlushes === undefined ? undefined : final.earlyFlushes - health.earlyFlushes,
        timingSamples: final.timingSamples, searchMeanNs: final.searchMeanNs, recordMeanNs: final.recordMeanNs,
        buildOtherMeanNs: final.buildOtherMeanNs, readyToSendMeanNs: final.readyToSendMeanNs }) }));

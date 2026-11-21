import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import { once } from "node:events";
import { createConnection } from "node:net";
import { mkdtemp, readFile, rm, rmdir, writeFile } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createInterface } from "node:readline";
import { constants, gzipSync } from "node:zlib";

const [, , importer, binary, mode, batchBinary] = process.argv;
assert(mode === undefined || (mode === "--conformance" && batchBinary));
const dir = await mkdtemp(join(tmpdir(), "greenfield-gnd-"));
const source = join(dir, "test.rdf.gz"), index = join(dir, "test.gnd");
const rdf = `<r:RDF xmlns:r="http://www.w3.org/1999/02/22-rdf-syntax-ns#"
    xmlns:g="https://d-nb.info/standards/elementset/gnd#" xmlns:x="https://example.test/"
    xmlns:o="http://www.w3.org/2002/07/owl#">
    <r:Description r:about="https://d-nb.info/gnd/100-1">
        <r:type r:resource="https://d-nb.info/standards/elementset/gnd#PlaceOrGeographicName"/>
        <g:preferredNameForThePlaceOrGeographicName>München &amp; Umgebung</g:preferredNameForThePlaceOrGeographicName>
        <g:variantNameForThePlaceOrGeographicName>Munich</g:variantNameForThePlaceOrGeographicName>
        <g:variantNameForThePlaceOrGeographicName>뮌헨</g:variantNameForThePlaceOrGeographicName>
        <g:variantNameForThePlaceOrGeographicName>Münchener Raum</g:variantNameForThePlaceOrGeographicName>
        <g:biographicalOrHistoricalInformation>Fixture &amp; history&#10;A &quot;quote&quot; \\ a slash</g:biographicalOrHistoricalInformation>
        <g:professionOrOccupation><r:Description><r:_1 r:resource="https://d-nb.info/gnd/300-3"/>
        </r:Description></g:professionOrOccupation>
        <g:placeOfBirth r:resource="http://d-nb.info/gnd/300-3"/>
        <g:page r:resource="https://d-nb.info/"/>
        <o:sameAs r:resource="javascript:alert(1)"/>
        <x:preferredNameForX>Do not index this namespace</x:preferredNameForX>
        <x:metadata><g:variantNameForX>Do not index nested metadata</g:variantNameForX></x:metadata>
    </r:Description>
    <r:Description r:about="https://d-nb.info/gnd/200-2">
        <g:variantNameForTheSubjectHeading>Second record</g:variantNameForTheSubjectHeading>
    </r:Description>
    <r:Description r:about="https://d-nb.info/gnd/200-2">
        <g:preferredNameForTheSubjectHeading>München &lt;script&gt;</g:preferredNameForTheSubjectHeading>
    </r:Description>
    <r:Description r:about="https://d-nb.info/gnd/300-3">
        <g:preferredNameForTheSubjectHeading>Münchner Geschichte</g:preferredNameForTheSubjectHeading>
    </r:Description>
    <r:Description r:about="https://d-nb.info/gnd/100-1">
        <g:variantNameForThePlaceOrGeographicName>Monaco di Baviera</g:variantNameForThePlaceOrGeographicName>
    </r:Description>
    <r:Description r:about="https://d-nb.info/gnd/100-1/about"/>
</r:RDF>`;
async function startServer(workers, signal, options = [], executable = binary) {
    const child = spawn(executable, [index, "0", ...options],
        { stdio: ["ignore", "pipe", "inherit"], signal, env: { ...process.env, WORKERS: String(workers) } });
    const closed = once(child, "close");
    closed.catch(() => {});
    const lines = createInterface({ input: child.stdout });
    try {
        const [origin] = await Promise.race([
            once(lines, "line", { signal }),
            closed.then(([code]) => { throw new Error(`server exited during startup: ${code}`); }),
        ]);
        assert.match(origin, /^http:\/\/127\.0\.0\.1:\d+\/$/);
        return { child, closed, origin };
    } catch (error) {
        await stopServer({ child, closed });
        throw error;
    } finally { lines.close(); }
}

async function stopServer(server) {
    if (!server) return;
    if (server.child.exitCode === null && server.child.signalCode === null) server.child.kill("SIGTERM");
    await server.closed.catch(() => {});
}

async function checkSchedules() {
    const paths = ["/api/search?q=Munchen&limit=1", "/api/search?q=münch&prefix=1",
        "/api/record/100-1", "/record/200-2", "/api/record/999-9", "/api/search?q=abc&limit=51"];
    let serial;
    for (const workers of [1, 2, 4]) {
        const signal = AbortSignal.timeout(10000);
        const server = await startServer(workers, signal, ["--no-cache"], batchBinary);
        try {
            const request = path => fetch(new URL(path, server.origin), { headers: { Connection: "close" }, signal });
            const actual = await Promise.all(paths.map(async path => {
                const response = await request(path);
                return [response.status, await response.text()];
            }));
            assert.deepEqual(actual.map(([status]) => status), [200, 200, 200, 200, 404, 400]);
            if (workers === 1) serial = actual;
            else assert.deepEqual(actual, serial, `response drift at WORKERS=${workers}`);
            const health = await (await request("/health")).json();
            assert.equal(health.workers, workers);
        } finally { await stopServer(server); }
    }
    console.log("PASS: GND batch ownership, helper participation, and identical HTTP responses at WORKERS=1,2,4");
}

let server;
try {
    const compressed = gzipSync(rdf);
    for (const options of [{ level: 0 }, { strategy: constants.Z_FIXED }, {}]) {
        await writeFile(source, gzipSync(rdf, options));
        execFileSync(importer, [source, index], { timeout: 8000, stdio: "inherit" });
    }
    const before = await readFile(index);
    assert.equal(before.readBigUInt64LE(8), 2n);
    await writeFile(source, compressed.subarray(0, -7));
    assert.throws(() => execFileSync(importer, [source, index], { timeout: 8000 }), { status: 1 });
    assert.deepEqual(await readFile(index), before, "failed import must not replace the published snapshot");
    const badCRC = Buffer.from(compressed);
    badCRC[badCRC.length - 8] ^= 1;
    await writeFile(source, badCRC);
    assert.throws(() => execFileSync(importer, [source, index], { timeout: 8000 }), { status: 1 });
    await writeFile(source, gzipSync(`<!DOCTYPE a [<!ENTITY x SYSTEM "file:///etc/hosts">]>${rdf}`));
    assert.throws(() => execFileSync(importer, [source, index], { timeout: 8000 }), { status: 1 });
    const signal = AbortSignal.timeout(10000);
    server = await startServer(2, signal);
    const { origin } = server;
    const request = (path, opts) => fetch(new URL(path, origin), {
        ...opts, headers: { Connection: "close", ...opts?.headers }, signal,
    });
    async function json(path, status = 200) {
        const answer = await request(path);
        assert.equal(answer.status, status);
        return answer.json();
    }
    const first = await json("/api/search?q=Munchen&limit=1");
    assert.deepEqual(first.results.map(row => row.id), ["100-1"]);
    assert.equal(first.results[0].label, "München & Umgebung");
    assert(Number.isSafeInteger(first.next));
    const second = await json(`/api/search?q=München&limit=1&after=${first.next}`);
    assert.deepEqual(second.results.map(row => row.id), ["200-2"]);
    assert.equal(second.results[0].label, "München <script>");
    assert.equal(second.next, null);
    for (const [q, ids] of [
        ["q=Munich", ["100-1"]],
        ["q=뮌헨", ["100-1"]],
        ["q=Monaco", ["100-1"]],
        ["q=Munchen+Umgebung", ["100-1"]],
        ["q=münch&prefix=1", ["100-1", "200-2", "300-3"]],
        ["q=100-1", ["100-1"]],
        ["q=metadata", []],
        ["q=namespace", []],
    ]) assert.deepEqual((await json("/api/search?" + q)).results.map(row => row.id), ids);
    let seek = 0;
    for (const id of ["100-1", "200-2", "300-3"]) {
        const page = await json(`/api/search?q=münch&prefix=1&limit=1&after=${seek}`);
        assert.deepEqual(page.results.map(row => row.id), [id]);
        seek = page.next;
    }
    assert.equal(seek, null, "overlapping prefix lists must not create duplicates or a phantom next page");
    const detail = await json("/api/record/100-1");
    assert.deepEqual(detail.variantNames, ["Munich", "뮌헨", "Münchener Raum", "Monaco di Baviera"]);
    assert.deepEqual(detail.types, ["PlaceOrGeographicName"]);
    assert.equal(detail.source, "https://d-nb.info/gnd/100-1");
    assert.deepEqual(detail.properties.find(item => item.key === "professionOrOccupation"), {
        key: "professionOrOccupation", value: "https://d-nb.info/gnd/300-3", resource: true,
        target: "300-3", label: "Münchner Geschichte",
    });
    assert.equal(detail.properties.find(item => item.key === "placeOfBirth")?.value, "http://d-nb.info/gnd/300-3");
    assert.equal(detail.properties.find(item => item.key === "page")?.value, "https://d-nb.info/");
    assert.equal(detail.properties.find(item => item.key === "biographicalOrHistoricalInformation")?.value,
        'Fixture & history\nA "quote" \\ a slash');
    await json("/api/record/999-9", 404);
    for (const q of ["q=a&prefix=1", "q=abc&limit=51", "q=abc&after=-1", "q=a&q=b", "q=***"])
        await json("/api/search?" + q, 400);
    assert.equal((await request("/api/search?q=Munich", { method: "POST" })).status, 405);
    const page = await request("/?q=München");
    assert.equal(page.status, 200);
    const html = await page.text();
    assert.match(html, /München &lt;script&gt;/);
    assert(!html.includes("<script>"));
    const authority = await request("/record/100-1");
    const detailHtml = await authority.text();
    assert.match(detailHtml, /Fixture &amp; history/);
    assert.match(detailHtml, /&quot;quote&quot; \\ a slash/);
    assert.match(detailHtml, /href="\/record\/300-3">Münchner Geschichte/);
    assert(!detailHtml.includes('href="javascript:'));
    assert.match((await request("/style.css")).headers.get("content-type"), /^text\/css/);
    const parallel = await Promise.all(Array.from({ length: 16 }, (_, i) =>
        json(i % 2 ? "/api/record/100-1" : "/api/search?q=Munchen&limit=1")));
    for (let i = 0; i < parallel.length; i++) assert.deepEqual(parallel[i], i % 2 ? detail : first);

    const hot = "/api/search?q=M%C3%BCnchen+Umgebung&limit=2";
    const beforeHot = await json("/health");
    const uncached = await json(hot);
    assert.equal((await json("/health")).cacheAdmitted, beforeHot.cacheAdmitted);
    assert.deepEqual(await json(hot), uncached);
    const admitted = await json("/health");
    assert.equal(admitted.cacheAdmitted, beforeHot.cacheAdmitted + 1);
    assert.equal(admitted.cacheHits, beforeHot.cacheHits);
    for (let i = 0; i < 10; i++) await json(`/api/search?q=oneoff${i}`);
    for (let i = 0; i < 3; i++) await json(`/api/search?q=Munchen&limit=1&a%66ter=${first.next}`);
    assert.equal((await request(hot, { method: "POST" })).status, 405);
    assert.deepEqual(await json(hot), uncached);
    const afterHot = await json("/health");
    assert.equal(afterHot.cacheAdmitted, admitted.cacheAdmitted);
    assert.equal(afterHot.cacheHits, admitted.cacheHits + 1, "cache must only serve valid matching GETs");

    const socket = createConnection({ port: Number(new URL(origin).port), host: "127.0.0.1", signal });
    try {
        await once(socket, "connect", { signal });
        const parts = [];
        socket.on("data", chunk => parts.push(chunk));
        socket.write("GET /api/record/100-1 HTTP/1.1\r\nHost: localhost\r\n");
        socket.write("\r\nGET /api/record/300-3 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        await once(socket, "end", { signal });
        let wire = Buffer.concat(parts);
        for (const id of ["100-1", "300-3"]) {
            const end = wire.indexOf("\r\n\r\n");
            assert(end > 0);
            const headers = wire.subarray(0, end).toString();
            assert.match(headers, /^HTTP\/1\.1 200 OK\r\n/);
            const length = Number(/^Content-Length: (\d+)\r?$/mi.exec(headers)?.[1]);
            assert(length > 0);
            const body = wire.subarray(end + 4, end + 4 + length);
            assert.equal(JSON.parse(body).id, id);
            wire = wire.subarray(end + 4 + length);
        }
        assert.equal(wire.length, 0);
    } finally { socket.destroy(); }
    const stalled = createConnection({ port: Number(new URL(origin).port), host: "127.0.0.1", signal });
    try {
        await once(stalled, "connect", { signal });
        const closed = once(stalled, "close", { signal });
        stalled.write("GET /api/record/100-1 HTTP/1.1\r\n");
        await closed;
    } finally { stalled.destroy(); }
    const health = await json("/health");
    assert.equal(health.records, 3);
    assert.equal(health.partial, 0);
    assert.equal(health.workers, 2);
    assert.equal(health.timedOut, 1);
    assert.deepEqual(await readFile(index), before, "read-only server must not modify the index");
    console.log("PASS: atomic import, Unicode and variant search, prefix and cursor, pipelining, and socket timeout cleanup");
    if (mode === "--conformance") {
        await stopServer(server);
        server = undefined;
        await checkSchedules();
    }
} finally {
    await stopServer(server);
    await rm(source, { force: true });
    await rm(index, { force: true });
    await rmdir(dir);
}

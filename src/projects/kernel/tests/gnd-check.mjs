import assert from "node:assert/strict";
import { execFile, execFileSync, spawn } from "node:child_process";
import { createHash } from "node:crypto";
import { once } from "node:events";
import { mkdtemp, readFile, rm, stat, writeFile } from "node:fs/promises";
import { Agent, get } from "node:http";
import { createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";
import { promisify } from "node:util";
import { gzipSync } from "node:zlib";

const [seconds, importer, snapshot, qemu, ...boot] = process.argv.slice(2);
const duration = Number(seconds);
assert(Number.isInteger(duration) && duration > 0 && duration <= 600);
const dir = await mkdtemp(join(tmpdir(), "greenfield-gnd-guest-"));
const disk = join(dir, "snapshot.raw");
const agent = new Agent({ keepAlive: true, maxSockets: 1 });
const ap = process.env.KERNEL_GND_AP === "1";
const ram = process.env.KERNEL_GND_RAM_MODE === "1";
const benchmark = Boolean(snapshot) && process.env.KERNEL_GND_BENCH === "1";
const scaleSearch = process.env.KERNEL_GND_SEARCH_SCALE === "1";
const spread = benchmark && process.env.KERNEL_GND_SPREAD === "1";
const advanced = benchmark && process.env.KERNEL_GND_ADVANCED === "1";
const noCache = process.env.KERNEL_GND_CACHE === "0";
let guest, closed, output = "", fault;

function startGuest(args, signal) {
    fault = undefined;
    output = "";
    guest = spawn(qemu, args, { signal, stdio: ["pipe", "pipe", "inherit"] });
    closed = once(guest, "close"); closed.catch(() => {});
    guest.on("error", error => { fault = error; });
    guest.stdout.setEncoding("utf8").on("data", chunk => { output += chunk.replaceAll("\r", ""); });
}

async function until(predicate, signal, label) {
    while (!predicate()) {
        if (fault || guest.exitCode !== null) throw fault ?? new Error(output);
        await delay(15, undefined, { signal }).catch(error => {
            throw new Error(`waiting for ${label}: ${output}`, { cause: error });
        });
    }
}

async function request(port, route, signal, connection = agent) {
    return new Promise((resolve, reject) => {
        const sent = performance.now();
        const req = get(`http://127.0.0.1:${port}${route}`, { agent: connection, signal }, async res => {
            try {
                assert.equal(res.statusCode, 200, route);
                const bytes = [];
                for await (const chunk of res) bytes.push(chunk);
                resolve({ body: Buffer.concat(bytes).toString(), ms: performance.now() - sent });
            } catch (error) { reject(error); }
        });
        req.on("error", reject);
    });
}

async function check() {
    let input = snapshot;
    if (!input) {
        const rdf = join(dir, "sample.rdf.gz");
        input = join(dir, "sample.gnd");
        await writeFile(rdf, gzipSync(`<r:RDF xmlns:r="http://www.w3.org/1999/02/22-rdf-syntax-ns#"
          xmlns:g="https://d-nb.info/standards/elementset/gnd#">
          <r:Description r:about="https://d-nb.info/gnd/100-1">
            <g:preferredNameForThePerson>München &amp; Umgebung</g:preferredNameForThePerson>
            <g:variantNameForThePerson>Munich</g:variantNameForThePerson>
            <g:placeOfBirth r:resource="https://d-nb.info/gnd/300-3"/>
          </r:Description>
          <r:Description r:about="https://d-nb.info/gnd/300-3">
            <g:preferredNameForThePlaceOrGeographicName>Old Town</g:preferredNameForThePlaceOrGeographicName>
          </r:Description></r:RDF>`));
        execFileSync(importer, [rdf, input], { timeout: 8000, stdio: "inherit" });
        boot[boot.indexOf("-m") + 1] = "64M";
    }
    const sourceBefore = await stat(input, { bigint: true });
    const sampleBefore = snapshot ? null : await readFile(input);
    execFileSync(process.execPath, ["tests/gnd-disk.mjs", input, disk], { timeout: 120000, stdio: "inherit" });
    const before = await stat(disk, { bigint: true });
    assert.equal(before.size, (sourceBefore.size + 511n) / 512n * 512n);
    if (sampleBefore) {
        const padded = Buffer.alloc(Number(before.size));
        sampleBefore.copy(padded);
        assert.deepEqual(await readFile(disk), padded, "only zero padding may be added when staging");
        assert.deepEqual(await readFile(input), sampleBefore, "staging must not modify the source");
    }
    const socket = createServer().listen(0, "127.0.0.1");
    await once(socket, "listening", { signal: AbortSignal.timeout(2000) });
    const { port } = socket.address();
    await new Promise((resolve, reject) => socket.close(error => error ? reject(error) : resolve()));

    const network = ["-netdev",
        `user,id=gf,restrict=on,hostfwd=tcp:127.0.0.1:${port}-10.0.2.15:${port}`,
        "-device", "virtio-net-pci,netdev=gf,disable-legacy=on,mq=on,vectors=6"];
    const drive = readOnly => ["-drive", `if=none,id=gnddisk,format=raw,readonly=${readOnly},file=${disk}`,
        "-device", "virtio-blk-pci,drive=gnddisk,disable-legacy=on,num-queues=2"];
    if (scaleSearch) {
        assert(snapshot, "set GND_SNAPSHOT to the full snapshot for the search scaling check");
        const samples = [];
        for (const cpus of [1, 2, 4]) {
            const args = [...boot];
            args[args.indexOf("-smp") + 1] = `${cpus},sockets=1,cores=${cpus},threads=1`;
            const deadline = AbortSignal.timeout(duration * 1000);
            startGuest([...args, ...drive("on")], deadline);
            await until(() => output.includes("greenfield> "), deadline, "guest shell");
            guest.stdin.write(`gnd 18084 --bench-search${cpus > 1 ? " --ap" : ""}\n`);
            await until(() => /cpu_mask=\d+\ngreenfield> /.test(output), deadline, "GND search benchmark");
            const match = /gnd-search-bench: ns=(\d+) checksum=(\d+) cpu_mask=(\d+)/.exec(output);
            assert(match && Number(match[1]) > 0);
            assert.equal(Number(match[3]), (1 << cpus) - 1);
            guest.stdin.write("shutdown\n");
            assert.equal((await closed)[0], 33, output);
            assert.match(output, /all allocated pages reclaimed/);
            samples.push({ cpus, ns: Number(match[1]), checksum: match[2] });
        }
        for (const sample of samples) assert.equal(sample.checksum, samples[0].checksum);
        const speedups = samples.map(({ ns }) => +(samples[0].ns / ns).toFixed(2));
        console.log(JSON.stringify({ workload: "8192 full-snapshot searches", samples, speedup: speedups[2], speedups }));
        assert(samples[2].ns < samples[0].ns, "shared-memory GND search did not improve on four vCPUs");
        return;
    }
    if (!snapshot) {
        const negativeDeadline = AbortSignal.timeout(duration * 1000);
        startGuest([...boot, ...drive("off")], negativeDeadline);
        await until(() => output.includes("greenfield> "), negativeDeadline, "guest shell with writable media");
        guest.stdin.write(`gnd ${port}\n`);
        await until(() => output.includes("exit status 1"), negativeDeadline, "writable media rejection");
        assert.match(output, /virtio-blk refuses writable media/);
        assert.match(output, /read-only virtio snapshot device missing or unusable/);
        assert(!output.includes("http://"));
        guest.stdin.write("shutdown\n");
        assert.equal((await closed)[0], 33, output);
        console.log("PASS: GND refuses writable block media");
    }

    const deadline = AbortSignal.timeout(duration * 1000);
    startGuest([...boot, ...network, ...drive("on")], deadline);
    await until(() => output.includes("greenfield> "), deadline, "guest shell");
    const started = performance.now();
    guest.stdin.write(`gnd ${port}${ap ? " --ap" : ""}${ram ? " --ram" : ""}${noCache ? " --no-cache" : ""} &\n`);
    await until(() => output.includes(`http://127.0.0.1:${port}/`), deadline, "GND listener");
    assert.match(output, /kernel: virtio-blk modern PCI MMIO \+ MSI-X \(2 queues\)/);
    const startupMs = performance.now() - started;
    const health = async () => JSON.parse((await request(port, "/health", deadline)).body);
    const beforeQuery = await health();
    assert.equal(beforeQuery.workers, 1);
    if (ap) assert.equal(beforeQuery.apWorkers, 3, "use KERNEL_CPUS=4 for the AP check");
    else assert.equal(beforeQuery.apWorkers, 0);
    assert.equal(beforeQuery.blockReads, 0);
    assert.equal(beforeQuery.records, snapshot ? 10461152 : 2);
    assert(beforeQuery.tcpConnectionSlots > 0 && beforeQuery.tcpConnectionSlots <= beforeQuery.tcpConnectionPeak);
    assert(beforeQuery.tcpConnectionPeak <= beforeQuery.tcpConnectionCapacity);
    assert.equal(beforeQuery.tcpConnectionFull, 0);
    assert(beforeQuery.tcpBuffersUsed > 0 && beforeQuery.tcpBuffersUsed <= beforeQuery.tcpBufferPeak);
    assert(beforeQuery.tcpBufferPeak <= beforeQuery.tcpBufferCapacity);
    if (ram) {
        assert.equal(beforeQuery.snapshotVersion, 2);
        assert.equal(beforeQuery.residentSnapshotBytes, beforeQuery.snapshotBytes);
        assert(beforeQuery.residentSnapshotBytes < 8_000_000_000);
    } else assert.equal(beforeQuery.residentSnapshotBytes, beforeQuery.indexBytes);

    const id = snapshot ? "118564595" : "100-1";
    const route = `/api/record/${id}`;
    const first = await request(port, route, deadline);
    const record = JSON.parse(first.body);
    assert.equal(record.id, id);
    assert.equal(record.label, snapshot ? "Kohl, Helmut" : "München & Umgebung");
    const birthplace = record.properties.find(item => item.key === "placeOfBirth");
    assert.equal(birthplace.label, snapshot ? "Ludwigshafen am Rhein" : "Old Town");
    const afterFirst = await health();
    if (ram) assert.equal(afterFirst.blockReads, 0);
    else assert(afterFirst.blockReads > 0, "cold guest cache must fetch details from the disk");
    const latency = [];
    for (let i = 0; i < (snapshot ? 192 : 12); i++) {
        const result = await request(port, route, deadline);
        assert.equal(result.body, first.body);
        latency.push(result.ms);
    }
    const afterWarm = await health();
    assert.equal(afterWarm.blockReads, afterFirst.blockReads);
    if (!ram) assert(afterWarm.blockCacheHits > afterFirst.blockCacheHits);
    assert.equal(afterWarm.apSearches, 0, "record lookups stay on the boot CPU");
    const query = snapshot ? "Biblioth&prefix=1" : "Munich";
    const search = JSON.parse((await request(port, `/api/search?q=${query}`, deadline)).body);
    assert(search.results.length);
    if (!snapshot) assert.deepEqual(search.results.map(row => row.id), [id]);
    for (const q of [query, id, query, id]) {
        const answer = JSON.parse((await request(port, `/api/search?q=${q}`, deadline)).body);
        if (q === id) assert.deepEqual(answer.results.map(row => row.id), [id]);
        else assert.deepEqual(answer, search);
    }
    const digest = createHash("sha256");
    const searchCase = async q => {
        const { body } = await request(port, `/api/search?q=${q}`, deadline);
        digest.update(body + "\n");
        return JSON.parse(body);
    };
    assert.deepEqual(await searchCase("zqgvnotanindexedwordzqgv"), { results: [], next: null });
    assert.deepEqual((await searchCase(id)).results.map(row => row.id), [id]);
    const prefix = snapshot ? "Biblioth&prefix=1" : "Old%20Tow&prefix=1";
    const prefixed = await searchCase(`${prefix}&limit=1`);
    assert.equal(prefixed.results.length, 1);
    if (snapshot) {
        assert(Number.isInteger(prefixed.next) && prefixed.next > 0);
        const next = await searchCase(`${prefix}&limit=1&after=${prefixed.next}`);
        assert.equal(next.results.length, 1);
        assert.notEqual(next.results[0].id, prefixed.results[0].id);
    } else assert.equal(prefixed.results[0].id, "300-3");
    const intersection = await searchCase(snapshot ? "Helmut%20Kohl" : "Old%20Town");
    assert(intersection.results.length);
    console.log(JSON.stringify({ searchSha256: digest.digest("hex") }));
    const page = await request(port, `/record/${id}`, deadline);
    assert(page.body.includes(snapshot ? "Biography &amp; history" : ">Old Town</a>"));
    assert.match((await request(port, "/style.css", deadline)).body, /color-scheme/);
    if (ap && !benchmark) {
        const lanes = Array.from({ length: 4 }, () => new Agent({ keepAlive: true, maxSockets: 1 }));
        try {
            for (let round = 0; round < 12; round++)
                await Promise.all(lanes.map((lane, i) => request(port,
                    `/api/search?q=${query}&limit=${i + 1}&after=${round % 3}`, deadline, lane)));
        } finally { for (const lane of lanes) lane.destroy(); }
    }
    if (benchmark) {
        agent.destroy();
        try {
            const run = async (count, ...selectors) => {
                const { stdout } = await promisify(execFile)(process.execPath, ["../gnd/bench.mjs",
                    `http://127.0.0.1:${port}/`, count, "4", ...selectors],
                    { timeout: 31000, signal: deadline });
                process.stdout.write(stdout);
            };
            await run(advanced ? "960" : "2000");
            if (spread || advanced) await run("512", input);
            if (advanced) await run("512", input, "--prefix-tail");
        } catch (error) {
            await health().then(report => console.error("Health after failed benchmark:", report),
                cause => console.error("Could not read health after failed benchmark:", cause));
            throw error;
        }
    }
    const finished = await health();
    assert.equal(finished.apFailures, 0);
    if (noCache) assert.equal(finished.cacheHits, 0);
    else if (finished.cacheHits !== undefined) assert(finished.cacheHits > 0);
    if (advanced && finished.earlyFlushes !== undefined) {
        assert(finished.earlyFlushes > 0, "guest did not flush pending sends during batch work");
        assert(finished.timingSamples > 0, "no uncached requests were sampled");
    }
    if (ram) assert.equal(finished.blockReads, 0, "RAM mode must never read disk after startup");
    if (ap) {
        assert(finished.apSearches >= 5);
        assert(finished.apCpuMask & 14, "no search ran on a secondary CPU");
        if (benchmark) assert(finished.apParallelBatches > 0, "no batch dispatched more than one search");
        console.log(JSON.stringify({ apWorkers: finished.apWorkers, apSearches: finished.apSearches,
            apCpuMask: finished.apCpuMask, apFallbacks: finished.apFallbacks,
            apParallelBatches: finished.apParallelBatches }));
    } else assert.equal(finished.apSearches, 0);
    guest.stdin.write("shutdown\n");
    const [exit] = await closed;
    assert.equal(exit, 33, output);
    assert.match(output, /all allocated pages reclaimed/);
    const after = await stat(disk, { bigint: true });
    assert.equal(after.mtimeNs, before.mtimeNs, "the guest changed the read-only disk");
    assert.equal(after.size, before.size);
    const sourceAfter = await stat(input, { bigint: true });
    assert.equal(sourceAfter.mtimeNs, sourceBefore.mtimeNs);
    assert.equal(sourceAfter.size, sourceBefore.size);
    latency.sort((a, b) => a - b);
    console.log(JSON.stringify({ records: beforeQuery.records, indexBytes: beforeQuery.indexBytes,
        snapshotBytes: beforeQuery.snapshotBytes, residentSnapshotBytes: beforeQuery.residentSnapshotBytes,
        startupMs: +startupMs.toFixed(2), indexReadMs: beforeQuery.indexLoadUs / 1000,
        firstRecordMs: +first.ms.toFixed(2), firstRecordBlockReads: afterFirst.blockReads,
        warmRequests: latency.length, warmP50Ms: +latency[Math.ceil(latency.length * .5) - 1].toFixed(2),
        warmP99Ms: +latency[Math.ceil(latency.length * .99) - 1].toFixed(2), warmBlockReads: 0,
        totalRequestBlockReads: finished.blockReads }));
    console.log("PASS: Greenfield GND search, linked record, HTML, read-only snapshot, and clean shutdown");
}

try {
    await check();
} finally {
    agent.destroy();
    if (guest?.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
    await closed?.catch(() => {});
    process.stdout.write(output);
    await rm(dir, { recursive: true, force: true });
}

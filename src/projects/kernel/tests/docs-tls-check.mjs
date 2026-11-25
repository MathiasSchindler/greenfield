import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { createServer } from "node:net";
import { connect as tlsConnect } from "node:tls";
import { setTimeout as delay } from "node:timers/promises";
import { connect, splice } from "../../docs/tests/sync_test_client.mjs";

const [disk, seconds, qemu, ...boot] = process.argv.slice(2);
const duration = Number(seconds);
assert(qemu && Number.isInteger(duration) && duration > 0 && duration <= 600);
const deadline = AbortSignal.timeout(duration * 1000);
const host = "127.0.0.1", reservation = createServer().listen(0, host);
await once(reservation, "listening", { signal: deadline });
const { port } = reservation.address();
await new Promise((ok, reject) => reservation.close(error => error ? reject(error) : ok()));
const origin = `https://${host}:${port}`;
const network = ["-netdev", `user,id=gf,restrict=on,hostfwd=tcp:${host}:${port}-10.0.2.15:${port}`,
    "-device", "virtio-net-pci,netdev=gf,disable-modern=on"];
const drive = readOnly => ["-drive", `if=none,id=docscreds,format=raw,readonly=${readOnly},file=${disk}`,
    "-device", "virtio-blk-pci,drive=docscreds,disable-modern=on"];

async function run(args, extra, test, background = false) {
    const guest = spawn(qemu, [...args, ...network, ...extra], { stdio: ["pipe", "pipe", "inherit"], signal: deadline });
    const exited = once(guest, "close");
    exited.catch(() => {});
    let output = "", failure;
    guest.on("error", err => { failure = err; });
    guest.stdin.on("error", err => { failure ??= err; });
    guest.stdout.setEncoding("utf8").on("data", chunk => { output += chunk.replaceAll("\r", ""); });
    const until = async text => {
        while (!output.includes(text)) {
            if (failure || guest.exitCode !== null) throw failure ?? new Error("guest exited early");
            await delay(15, undefined, { signal: deadline });
        }
    };
    try {
        await until("greenfield> ");
        guest.stdin.write(`docs ${port} --tls${background ? " &" : ""}\n`);
        await test(until, () => output, guest.stdin);
        guest.stdin.write("shutdown\n");
        assert.equal((await exited)[0], 33);
        assert.match(output, /all allocated pages reclaimed/);
    } catch (error) {
        throw new Error(`guest Docs TLS: ${error.message}\n${output}`, { cause: error });
    } finally {
        if (guest.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
        await exited.catch(() => {});
    }
}

const refuses = message => async (until, output) => {
    await until(message);
    await until("exit status 1\ngreenfield> ");
    assert(!output().includes(origin));
    assert(!output().includes(`\nhttp://${host}:${port}`));
};

const noRandom = [...boot];
const cpu = noRandom.indexOf("-cpu");
assert(cpu >= 0);
noRandom[cpu + 1] = noRandom[cpu + 1].replace(",+rdrand", ",-rdrand");
assert.notEqual(noRandom[cpu + 1], boot[cpu + 1]);
await run(noRandom, drive("on"), refuses("docs: TLS requires a working RDRAND source"));
await run(boot, [], refuses("open TLS credential"));
await run(boot, drive("off"), refuses("virtio-blk refuses writable media"));
console.log("PASS: Docs TLS did not start without entropy, a credential disk, or read-only media");

await run(boot, drive("on"), async (until, transcript, input) => {
    await until(`${origin}\n`);
    const options = { host, port, ALPNProtocols: ["h2", "http/1.1"] };
    const socket = tlsConnect(options);
    try {
        await once(socket, "secureConnect", { signal: deadline });
        assert(socket.authorized);
        assert.equal(socket.getProtocol(), "TLSv1.3");
        assert.equal(socket.getCipher().standardName, "TLS_AES_128_GCM_SHA256");
        assert.equal(socket.alpnProtocol, "http/1.1");
    } finally { socket.destroy(); }
    const old = tlsConnect({ ...options, maxVersion: "TLSv1.2" });
    try {
        await assert.rejects(once(old, "secureConnect", { signal: deadline }),
            err => err.code !== "ABORT_ERR");
    } finally { old.destroy(); }
    await assert.rejects(fetch(`http://${host}:${port}/health`, { signal: AbortSignal.timeout(3000) }),
        error => error.name === "TypeError" && !!error.cause,
        "TLS listener accepted plaintext HTTP");
    const response = await fetch(`${origin}/health`, { signal: deadline });
    assert.equal(response.status, 200);
    assert.equal((await response.json()).writable, true);
    const loanedBytes = async () => {
        const metrics = await fetch(`${origin}/net-health`, { signal: deadline });
        assert.equal(metrics.status, 200);
        return (await metrics.json()).tx_loan_bytes;
    };
    const before = await loanedBytes();
    const large = await fetch(`${origin}/visual.mjs`, { signal: deadline });
    assert.equal(large.status, 200);
    const bytes = (await large.arrayBuffer()).byteLength;
    assert(bytes >= 4096);
    const borrowed = await loanedBytes() - before;
    if (process.env.KERNEL_DOCS_TLS_TX_LOAN === "1") {
        assert(borrowed >= 4096 && borrowed <= bytes + 22 * Math.ceil(bytes / 4096));
        console.log("PASS: HTTPS asset used a borrowed TLS record");
    } else assert.equal(borrowed, 0);
    const asset = await fetch(`${origin}/edit.wasm`, { signal: deadline });
    assert.equal(asset.status, 200);
    assert.deepEqual(Buffer.from(await asset.arrayBuffer()).subarray(0, 4), Buffer.of(0, 97, 115, 109));
    const peers = new Set();
    try {
        const writer = await connect(origin, 0, peers), reader = await connect(origin, 0, peers);
        assert.deepEqual(await writer.next(), Buffer.of(4));
        assert.deepEqual(await reader.next(), Buffer.of(4));
        const change = splice(1, 1, "TLS in Greenfield");
        const record = Buffer.concat([Buffer.of(3, 0, 0, 0, 1), change]);
        writer.submit(change);
        const [ack, delivered] = await Promise.all([writer.next(), reader.next()]);
        assert.deepEqual(ack, record);
        assert.deepEqual(delivered, record);
        await Promise.all([writer.close(), reader.close()]);
        const replay = await connect(origin, 0, peers);
        assert.deepEqual(await replay.next(), record);
        assert.deepEqual(await replay.next(), Buffer.of(4));
        await replay.close();
    } finally { for (const ws of peers) ws.close(); }
    console.log("PASS: guest terminated verified TLS 1.3, rejected TLS 1.2, served HTTPS assets and replayed WSS edits");
    if (boot[cpu + 1].split(",").includes("+aes")) {
        input.write("cpuburn 300 &\n");
        await until("background job 2 started\ngreenfield> ");
        const pass = "\nprobe: PASS fresh and preserved XMM state\ngreenfield> ";
        for (let i = 0; i < 2; i++) {
            const at = transcript().length;
            input.write("probe simd\n");
            while (!transcript().slice(at).includes(pass)) await delay(15, undefined, { signal: deadline });
        }
        console.log("PASS: accelerated guest starts with clean XMM state and preserves it while scheduling another job");
    }
}, true);

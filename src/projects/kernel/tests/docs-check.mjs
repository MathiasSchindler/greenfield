import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, rm, readFile } from "node:fs/promises";
import { createConnection, createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createInterface } from "node:readline";
import { setTimeout as delay } from "node:timers/promises";

const [seconds, qemu, ...args] = process.argv.slice(2);
const duration = Number(seconds);
if (!Number.isInteger(duration) || duration < 1 || duration > 600)
    throw new Error("expected KERNEL_TIMEOUT in 1..600 seconds");
const deadline = AbortSignal.timeout(duration * 1000);
const ready = createServer().listen(0, "127.0.0.1");
await once(ready, "listening", { signal: deadline });
const { port } = ready.address();
await new Promise((resolve, reject) => ready.close(err => err ? reject(err) : resolve()));
const origin = `http://127.0.0.1:${port}`;
const noEventIndex = process.env.KERNEL_NET_EVENT_IDX === "0";
const withLinkTest = process.env.KERNEL_NET_LINK_CHECK === "1";
const profile = await mkdtemp(join(tmpdir(), "greenfield-guest-browser-"));
const qmpPath = join(profile, "qmp");
const guest = spawn(qemu, [...args,
    ...(withLinkTest ? ["-qmp", `unix:${qmpPath},server=on,wait=off`] : []),
    "-netdev", `user,id=gf,restrict=on,hostfwd=tcp:127.0.0.1:${port}-10.0.2.15:${port}`,
    "-device", `virtio-net-pci,id=gfnic,netdev=gf,disable-legacy=on,mq=on,vectors=6,event_idx=${noEventIndex ? "off" : "on"}`,
], { stdio: ["pipe", "pipe", "inherit"], signal: deadline });
const withLoad = process.env.KERNEL_DOCS_LOAD === "1";
const withShared = process.env.KERNEL_DOCS_SHARED === "1";
let chrome, cdp, transcript = "", started = false, sentLoad = false, guestFailure, loadStart;
let configured = false;
guest.on("error", err => { guestFailure = err; });
guest.stdin.on("error", err => { guestFailure ??= err; });
guest.stdout.setEncoding("utf8").on("data", chunk => {
    transcript += chunk;
    if (withShared && !configured && transcript.includes("greenfield> ")) {
        configured = true;
        guest.stdin.write("dhcp static 10.0.2.15 255.255.255.0 10.0.2.2 10.0.2.3\n");
    }
    if (withLoad && !withShared && !sentLoad && transcript.includes("greenfield> ")) {
        sentLoad = true;
        guest.stdin.write("cpuburn 5000 &\n");
    }
    if (!started && (withShared ? transcript.includes("dns 10.0.2.3\r\ngreenfield> ") :
        withLoad ? /background job \d+ started\r\ngreenfield> /.test(transcript) :
                   transcript.includes("greenfield> "))) {
        if (withLoad && !withShared) loadStart = performance.now();
        started = true;
        guest.stdin.write(`docs ${port}${withShared ? " &" : ""}\n`);
    }
});

async function until(get, test, label) {
    while (!deadline.aborted) {
        if (guestFailure) throw guestFailure;
        if (guest.exitCode !== null) throw new Error("Docs guest exited");
        const value = await get();
        if (test(value)) return value;
        await delay(25);
    }
    throw new Error(`timed out waiting for ${label}`);
}

function controller(socket) {
    let id = 0;
    const calls = new Map();
    socket.addEventListener("message", event => {
        const reply = JSON.parse(event.data);
        calls.get(reply.id)?.(reply);
    });
    return (method, params = {}, sessionId) => new Promise((resolve, reject) => {
        const seq = ++id;
        const timer = setTimeout(() => {
            calls.delete(seq);
            reject(new Error(`${method}: Chromium did not reply`));
        }, 4000);
        calls.set(seq, reply => {
            clearTimeout(timer);
            calls.delete(seq);
            if (reply.error) reject(new Error(reply.error.message));
            else resolve(reply.result);
        });
        socket.send(JSON.stringify({ id: seq, method, params, sessionId }));
    });
}

async function openTab(command, browserContextId) {
    const { targetId } = await command("Target.createTarget", { url: "about:blank", browserContextId });
    const { sessionId } = await command("Target.attachToTarget", { targetId, flatten: true });
    const send = (method, params) => command(method, params, sessionId);
    const navigation = await send("Page.navigate", { url: origin });
    assert.equal(navigation.errorText, undefined);
    return {
        send,
        async text(expression) {
            const { result, exceptionDetails } = await send("Runtime.evaluate", { expression, returnByValue: true });
            if (exceptionDetails) throw new Error(exceptionDetails.exception?.description || exceptionDetails.text);
            return result.value;
        }
    };
}

async function stop(process) {
    if (process && process.exitCode === null && process.signalCode === null && process.pid) {
        const ended = once(process, "close", { signal: AbortSignal.timeout(3000) });
        process.kill("SIGKILL");
        await ended;
    }
}

async function checkFault() {
    const interrupted = AbortSignal.any([deadline, AbortSignal.timeout(2000)]);
    await assert.rejects(async () => {
        const resp = await fetch(`${origin}/visual.mjs`, { signal: interrupted });
        await resp.arrayBuffer();
    });
    await until(() => transcript, value =>
        /virtio TX stalled or invalid[^\r]*\r?\n[\s\S]*greenfield> $/.test(value), "shell after TX watchdog");
    const previous = transcript.length;
    guest.stdin.write(`docs ${port}\n`);
    await until(() => transcript.slice(previous), value => value.includes(`${origin}\r\n`), "reopened NIC");
    const asset = await fetch(`${origin}/visual.mjs`, { signal: deadline });
    assert.equal(asset.status, 200);
    assert((await asset.arrayBuffer()).byteLength > 4096);
    const metric = await fetch(`${origin}/net-health`, { signal: deadline });
    assert.equal(metric.status, 200);
    assert.equal((await metric.json()).tx_resets, 1);
    console.log("PASS: stalled loan reset the NIC, returned to the shell, and a fresh Docs process sent the asset");
}

async function checkLink() {
    const socket = createConnection({ path: qmpPath, signal: deadline });
    const reader = createInterface({ input: socket });
    try {
        const messages = reader[Symbol.asyncIterator]();
        const greeting = await messages.next();
        assert(JSON.parse(greeting.value).QMP);
        async function command(execute, args = {}) {
            socket.write(JSON.stringify({ execute, arguments: args, id: execute }) + "\n");
            for (;;) {
                const next = await messages.next();
                assert(!next.done, "QMP closed before replying");
                const response = JSON.parse(next.value);
                if (response.id !== execute) continue;
                assert(!response.error, JSON.stringify(response));
                return;
            }
        }
        await command("qmp_capabilities");
        const before = transcript.length;
        const downAt = performance.now();
        await command("set_link", { name: "gfnic", up: false });
        await until(() => transcript.slice(before), value => /network: link changed[\s\S]*greenfield> $/.test(value),
            "network command to exit after link loss");
        const downMs = performance.now() - downAt;
        const down = transcript.length;
        guest.stdin.write("dhcp show\n");
        await until(() => transcript.slice(down), value => /network: link is down[\s\S]*greenfield> $/.test(value),
            "link-down diagnostic");
        await command("set_link", { name: "gfnic", up: true });
        const restored = transcript.length, upAt = performance.now();
        guest.stdin.write(`docs ${port}\n`);
        await until(() => transcript.slice(restored), value => value.includes(`${origin}\r\n`), "listener after link restored");
        const health = await fetch(`${origin}/health`, { signal: deadline });
        assert.equal(health.status, 200);
        await health.json();
        console.log(`PASS: link loss returned to shell in ${downMs.toFixed(2)} ms; restored Docs in ` +
                    `${(performance.now() - upAt).toFixed(2)} ms`);
    } finally {
        reader.close();
        socket.destroy();
    }
}

async function checkPool() {
    const peers = [];
    let phase = "opening eight clients";
    try {
        for (let i = 0; i < 8; i++) {
            const ws = new WebSocket(`${origin.replace("http", "ws")}/sync`, { headers: { Origin: origin } });
            peers.push(ws);
            await once(ws, "open", { signal: deadline });
        }
        phase = "closing a client";
        const closed = once(peers[0], "close", { signal: deadline });
        peers[0].close();
        await closed;
        phase = "reading diagnostics on the reused slot";
        const stats = await fetch(`${origin}/net-health`, {
            headers: { Connection: "close" }, signal: deadline,
        });
        assert.equal(stats.status, 200);
        const net = await stats.json();
        assert.equal(net.pool_peak, 8);
        assert.equal(net.event_idx, noEventIndex ? 0 : 1);
        assert(net.queue_frames > net.queue_publishes, "queue entries were not coalesced");
        assert(net.rx_kicks + net.tx_kicks < net.queue_publishes, "no device kicks were suppressed");
        assert(peers.slice(1).every(ws => ws.readyState === WebSocket.OPEN));
        console.log("PASS: eight live clients shared the TCP pool and a new connection reused a released slot");
    } catch (cause) {
        throw new Error(`TCP pool test failed while ${phase} (states: ${peers.map(ws => ws.readyState)})`, { cause });
    }
    await Promise.all(peers.slice(1).map(ws => {
        const closed = once(ws, "close", { signal: deadline });
        ws.close();
        return closed;
    }));
}

async function checkBrowser() {
    /* Start the capacity test before creating any health-check connections. */
    if (!withLoad) await checkPool();

    const health = await fetch(`${origin}/health`, {
        headers: { Connection: "close" }, signal: deadline,
    });
    assert.equal(health.status, 200);
    await health.text();
    console.log("PASS: native guest Docs answered /health");

    const executable = process.env.DOCS_CHROME || (process.platform === "darwin" ?
        "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" : "chromium");
    chrome = spawn(executable, ["--headless", "--no-first-run", "--disable-background-networking",
        `--user-data-dir=${profile}`, "--remote-debugging-address=127.0.0.1",
        "--remote-debugging-port=0", "about:blank"],
        { stdio: "ignore" });
    await once(chrome, "spawn", { signal: deadline });
    const target = await until(async () => {
        if (chrome.exitCode !== null) throw new Error("Chromium exited before DevTools was ready");
        try {
            const file = await readFile(join(profile, "DevToolsActivePort"), "utf8");
            return file.split("\n");
        } catch (error) {
            if (error.code !== "ENOENT") throw error;
            return [];
        }
    }, fields => fields.length >= 2 && fields[1], "Chrome DevTools");
    cdp = new WebSocket(`ws://127.0.0.1:${target[0]}${target[1]}`);
    await once(cdp, "open", { signal: deadline });
    const command = controller(cdp);
    const first = await openTab(command), second = await openTab(command);
    const status = "document.querySelector('#status')?.textContent";
    const text = "document.querySelector('#editor')?.value";
    const presence = "document.querySelector('#presence')?.textContent";
    for (const tab of [first, second]) {
        await until(() => tab.text(status), value => value?.startsWith("Connected"), "Docs connection");
        await until(() => tab.text(presence), value => value === "2 editors connected", "two-tab presence");
    }
    async function append(tab, value) {
        await tab.send("Page.bringToFront");
        await tab.text(`(() => {
            const editor = document.querySelector('#editor');
            if (document.querySelector('#mode').textContent === 'Switch to Source')
                document.querySelector('#mode').click();
            editor.focus();
            editor.setSelectionRange(editor.value.length, editor.value.length);
        })()`);
        await tab.send("Input.insertText", { text: value });
    }
    const firstEdit = performance.now();
    const beforePing = transcript.length;
    if (withShared) {
        if (withLoad) {
            loadStart = performance.now();
            guest.stdin.write("cpuburn 5000 &\ncpuburn 5000 &\n");
            await until(() => transcript.slice(beforePing), value => /background job 3 started/.test(value),
                "Docs and both CPU jobs to start");
        }
        guest.stdin.write("ping 192.0.2.80 2\n");
        await until(() => transcript.slice(beforePing), value => value.includes("ping 192.0.2.80 2\r\n"),
            "background Docs and foreground ping");
    }
    await append(first, "Hello from tab one.");
    await until(() => second.text(text), value => value === "Hello from tab one.", "first edit in tab two");
    await append(second, " Reply from tab two.");
    const shared = "Hello from tab one. Reply from tab two.";
    await until(() => first.text(text), value => value === shared, "reply in tab one");
    const editsDone = performance.now();
    if (withLoad) {
        assert(editsDone - loadStart < 4500, "edit exchange completed after the load window");
        console.log(`PASS: both edits propagated in ${Math.round(editsDone - firstEdit)} ms under CPU load`);
    }
    if (withShared) {
        assert(!transcript.slice(beforePing).includes("exit status 1"), "ping finished before the edits");
        await until(() => transcript.slice(beforePing), value => /ping: timed out[\s\S]*exit status 1/.test(value),
            "foreground ping timeouts");
        const gatewayPing = transcript.length;
        guest.stdin.write("ping 10.0.2.2\n");
        await until(() => transcript.slice(gatewayPing), value => /reply from 10\.0\.2\.2 seq=1/.test(value),
            "gateway Echo Reply");
        console.log("PASS: two browser edits propagated during a foreground ping; gateway ping also succeeded");
    }
    const { browserContextId } = await command("Target.createBrowserContext");
    const fresh = await openTab(command, browserContextId);
    await until(() => fresh.text(text), value => value === shared, "journal replay in a fresh browser context");
    console.log("PASS: two guest Docs tabs exchanged edits, and a fresh browser context replayed them");
    if (withShared && withLoad) {
        for (const id of [2, 3]) {
            const before = transcript.length;
            guest.stdin.write(`wait ${id}\n`);
            await until(() => transcript.slice(before), value => /exit status 1[0-3]\r\ngreenfield> /.test(value),
                `CPU job ${id} to exit normally`);
        }
        const health = await fetch(`${origin}/health`, { signal: deadline });
        assert.equal(health.status, 200);
        await health.json();
        console.log("PASS: both CPU jobs were collected without stopping Docs");
    }
}

try {
    await until(() => transcript, value => value.includes(`${origin}\r\n`), "guest listener");
    if (process.env.KERNEL_NET_TX_FAULT === "1") await checkFault();
    else if (withLinkTest) await checkLink();
    else await checkBrowser();
} finally {
    cdp?.close();
    try {
        await Promise.all([stop(chrome), stop(guest)]);
    } finally {
        process.stdout.write(transcript);
        await rm(profile, { recursive: true, force: true });
    }
}

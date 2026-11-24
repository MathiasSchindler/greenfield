import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { createInterface } from "node:readline";

async function waitEvent(target, event, context) {
    try {
        return await once(target, event, { signal: AbortSignal.timeout(3000) });
    } catch (cause) {
        throw new Error(context, { cause });
    }
}

export function atom(tick, replica, part) {
    const id = Buffer.alloc(16);
    id.writeUInt32BE(tick, 0);
    id.writeUInt32BE(replica, 8);
    id.writeUInt32BE(part, 12);
    return id;
}

export function splice(tick, replica, text, { anchor, deleted = [] } = {}) {
    const insert = Buffer.from(text);
    const p = Buffer.alloc(32 + deleted.length * 16 + insert.length);
    atom(tick, replica, 0).copy(p, 0, 0, 12);
    if (anchor) anchor.copy(p, 12);
    p.writeUInt16BE(deleted.length, 28);
    p.writeUInt16BE(insert.length, 30);
    deleted.forEach((id, i) => id.copy(p, 32 + i * 16));
    insert.copy(p, 32 + deleted.length * 16);
    return p;
}

export function op(tick, replica, text, anchor = 0) {
    return splice(tick, replica, text, { anchor: anchor ? atom(1, 1, anchor) : undefined });
}

export async function launch(binary, log, args = []) {
    const child = spawn(binary, [log, ...args], { stdio: ["ignore", "pipe", "inherit"] });
    const lines = createInterface({ input: child.stdout });
    const sockets = new Set();
    async function stop() {
        for (const ws of sockets) ws.close();
        if (child.pid && child.exitCode === null && child.signalCode === null) {
            const exit = waitEvent(child, "exit", "Docs server did not stop");
            child.kill();
            await exit;
        }
    }
    try {
        const [origin] = await Promise.race([
            waitEvent(lines, "line", "Docs server did not announce its URL"),
            once(child, "exit", { signal: AbortSignal.timeout(3000) }).then(([code, signal]) => {
                throw new Error(`Docs server exited before announcing its URL (${signal ?? code})`);
            })
        ]);
        assert.match(origin, /^https?:\/\/127\.0\.0\.1:\d+$/);
        return { origin, stop, connect: cursor => connect(origin, cursor, sockets) };
    } catch (error) {
        await stop();
        throw error;
    } finally {
        lines.close();
    }
}

export async function connect(origin, cursor = 0, sockets) {
    const ws = new WebSocket(`${origin.replace(/^http/, "ws")}/sync`, { headers: { Origin: origin } });
    ws.binaryType = "arraybuffer";
    sockets.add(ws);
    ws.addEventListener("close", () => sockets.delete(ws), { once: true });
    const inbox = [];
    let notify;
    ws.addEventListener("message", e => {
        inbox.push(Buffer.from(e.data));
        notify?.();
    });
    async function next() {
        if (!inbox.length) {
            await new Promise((resolve, reject) => {
                const timer = setTimeout(() => {
                    notify = null;
                    reject(new Error(`Missing frame after resume from cursor ${cursor}`));
                }, 3500);
                notify = () => { clearTimeout(timer); notify = null; resolve(); };
            });
        }
        return inbox.shift();
    }
    await Promise.race([
        waitEvent(ws, "open", `WebSocket did not open at ${origin}`),
        once(ws, "error", { signal: AbortSignal.timeout(4000) }).then(([event]) => {
            throw new Error(`WebSocket connection failed at ${origin}: ${event.message}`, { cause: event.error });
        })
    ]);
    const resume = Buffer.from([1, 1, 0, 0, 0, 0]);
    resume.writeUInt32BE(cursor, 2);
    ws.send(resume);
    return {
        ws, next,
        submit: bytes => ws.send(Buffer.concat([Buffer.from([2]), bytes])),
        async close() {
            if (ws.readyState === WebSocket.CLOSED) return;
            const closed = waitEvent(ws, "close", `WebSocket did not close at ${origin}`);
            ws.close();
            await closed;
        }
    };
}

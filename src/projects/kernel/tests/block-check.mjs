import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { copyFile, mkdtemp, open, readFile, rmdir, unlink, writeFile } from "node:fs/promises";
import { createConnection, createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { createInterface } from "node:readline";
import { setTimeout as delay } from "node:timers/promises";
import { connect, splice } from "../../docs/tests/sync_test_client.mjs";
import { bank, journalImage, page } from "./docs-nvme-image.mjs";

const [seconds, backend, qemu, ...boot] = process.argv.slice(2);
const duration = Number(seconds);
assert(qemu && ["1", "nvme"].includes(backend) && Number.isInteger(duration) && duration > 0 && duration <= 600);
const nvme = backend === "nvme";
const amdvi = process.env.KERNEL_BLOCK_AMDVI === "1";
const cpus = Number(boot[boot.indexOf("-smp") + 1].split(",")[0]);
const dir = await mkdtemp(join(tmpdir(), "greenfield-block-"));
const disk = join(dir, "test.raw");
const monitor = join(dir, "qmp");
const vars = join(dir, "efi-vars.fd");
const blank = Buffer.alloc(12 * 4096, 0x5a);

async function firmware() {
    const efi = process.env.KERNEL_BLOCK_EFI_DIR;
    if (!efi) return [];
    await copyFile(join(efi, "edk2-i386-vars.fd"), vars);
    return ["-drive", `if=pflash,unit=0,format=raw,readonly=on,file=${join(efi, "edk2-x86_64-code.fd")}`,
        "-drive", `if=pflash,unit=1,format=raw,file=${vars}`,
        "-drive", `if=none,id=esp,format=raw,readonly=on,file=fat:${process.env.KERNEL_BLOCK_ESP}`,
        "-device", "virtio-blk-pci,drive=esp,bootindex=1"];
}

async function flushes(signal) {
    const socket = createConnection({ path: monitor, signal });
    const lines = createInterface({ input: socket, crlfDelay: Infinity });
    const messages = lines[Symbol.asyncIterator]();
    const next = async () => {
        const { value, done } = await messages.next();
        assert(!done, "QEMU monitor closed before responding");
        return JSON.parse(value);
    };
    async function command(execute) {
        socket.write(JSON.stringify({ execute, id: execute }) + "\n");
        for (;;) {
            const result = await next();
            if (result.id !== execute) continue;
            assert(!result.error, JSON.stringify(result.error));
            return result.return;
        }
    }
    try {
        await once(socket, "connect", { signal });
        assert((await next()).QMP);
        await command("qmp_capabilities");
        const stats = await command("query-blockstats");
        const count = stats.find(device => device.device === "block")?.stats.flush_operations;
        assert(Number.isSafeInteger(count), "missing test drive flush statistics");
        return count;
    } finally {
        lines.close();
        socket.destroy();
    }
}

async function trial(readonly, stopAfterFlush, lba, ...modes) {
    const signal = AbortSignal.timeout(duration * 1000);
    const expectedFlushes = modes.some(mode => ["write", "write-nvme", "detach-flush"].includes(mode)) ? 1 : 0;
    const throttle = modes.includes("progress") ? ",bps_rd=524288" : "";
    const diagnostics = nvme ? ["-trace", "enable=pci_nvme_flush_ns"] : ["-qmp", `unix:${monitor},server=on,wait=off`];
    const child = spawn(qemu, [...boot, ...(await firmware()), ...diagnostics,
        ...(amdvi ? ["-device", "amd-iommu,dma-remap=on,intremap=off"] : []), "-drive",
        `if=none,id=block,file=${disk},format=raw,readonly=${readonly ? "on" : "off"},cache=writeback${throttle}`,
        "-device", nvme ? `nvme,drive=block,serial=greenfield-test,logical_block_size=${lba},physical_block_size=${lba}` :
            "virtio-blk-pci,drive=block,disable-legacy=on,num-queues=2"],
    { signal, stdio: ["pipe", "pipe", nvme ? "pipe" : "inherit"] });
    const closed = once(child, "close"); closed.catch(() => {});
    let output = "", trace = "", fault;
    child.stdout.setEncoding("utf8").on("data", chunk => output += chunk.replaceAll("\r", ""));
    child.stderr?.setEncoding("utf8").on("data", chunk => trace += chunk);
    child.stdin.on("error", err => { fault ??= err; });
    child.on("error", err => { fault ??= err; });
    async function until(start, text) {
        while (!output.includes(text, start)) {
            assert.ifError(fault);
            assert.equal(child.exitCode, null, output);
            await delay(10, undefined, { signal });
        }
    }
    try {
        await until(0, "greenfield> ");
        if (amdvi) assert.match(output, /AMD-Vi isolates xHCI; unclaimed DMA denied/);
        const before = nvme ? 0 : await flushes(signal);
        for (const mode of modes) {
            const start = output.length;
            child.stdin.write(`blockprobe ${mode}\n`);
            await until(start, "\ngreenfield> ");
            assert.match(output.slice(start), /blockprobe: passed\n/);
        }
        assert.match(output, nvme ? /NVMe PCIe MSI-X I\/O queues=0x(?:0[2-9a-f]|10) depth=0x20/ :
            /virtio-blk modern PCI MMIO \+ MSI-X \(2 queues\)/);
        if (!nvme) assert.equal(await flushes(signal) - before, expectedFlushes,
            "unexpected number of flushes completed by VirtIO");
        if (stopAfterFlush) {
            child.kill("SIGKILL");
            assert.equal((await closed)[1], "SIGKILL");
        } else {
            child.stdin.end("shutdown\n");
            assert.equal((await closed)[0], 33);
            assert.match(output, /shutdown complete; all allocated pages reclaimed/);
        }
        if (nvme) assert.equal([...trace.matchAll(/pci_nvme_flush_ns:?.*nsid 0x1\b/g)].length,
            expectedFlushes, "unexpected number of NVMe namespace flushes");
        if (amdvi) assert.doesNotMatch(output, /AMD-Vi event type=/);
        return output;
    } catch (cause) {
        throw new Error(output + trace, { cause });
    } finally {
        if (child.exitCode === null && child.signalCode === null) child.kill("SIGKILL");
        await closed.catch(() => {});
        await unlink(monitor).catch(error => { if (error.code !== "ENOENT") throw error; });
    }
}

async function docsTrial(work, { recovery, expectFailure, iommu } = {}) {
    const listener = createServer().listen(0, "127.0.0.1");
    const signal = AbortSignal.timeout(duration * 1000);
    await once(listener, "listening", { signal });
    const { port } = listener.address();
    await new Promise((ok, fail) => listener.close(err => err ? fail(err) : ok()));
    const origin = `http://127.0.0.1:${port}`;
    const child = spawn(qemu, [...boot, ...(await firmware()), "-drive", `if=none,id=block,file=${disk},format=raw,cache=writeback`,
        "-device", `nvme,drive=block,serial=docs-test,logical_block_size=${page},physical_block_size=${page}`,
        ...(iommu ? ["-device", "intel-iommu,intremap=off"] :
            amdvi ? ["-device", "amd-iommu,dma-remap=on,intremap=off"] : []),
        "-netdev", `user,id=gf,restrict=on,hostfwd=tcp:127.0.0.1:${port}-10.0.2.15:${port}`,
        "-device", "virtio-net-pci,netdev=gf,disable-legacy=on"],
    { signal, stdio: ["pipe", "pipe", "inherit"] });
    const closed = once(child, "close"); closed.catch(() => {});
    const peers = new Set();
    let output = "", fault;
    child.stdout.setEncoding("utf8").on("data", chunk => output += chunk.replaceAll("\r", ""));
    child.stdin.on("error", err => { fault ??= err; });
    child.on("error", err => { fault ??= err; });
    async function until(text, start = 0) {
        while (!output.includes(text, start)) {
            assert.ifError(fault);
            assert.equal(child.exitCode, null, output);
            await delay(10, undefined, { signal });
        }
    }
    try {
        await until("greenfield> ");
        child.stdin.write(`docs ${port} &\n`);
        if (expectFailure) {
            await until("open existing log");
            assert(!output.includes(origin), "Docs started on an invalid journal disk");
            if (iommu) assert.match(output, /NVMe has no IOMMU domain on this platform/);
            return;
        }
        await until(origin);
        const start = output.length;
        child.stdin.write("blockprobe leased\n");
        await until("blockprobe: passed\n", start);
        if (recovery) assert.match(output, /newer NVMe journal bank invalid; recovered previous commit/);
        await work(await connect(origin, 0, peers));
        if (amdvi) {
            const log = output.length;
            child.stdin.write("dmesg\n");
            await until("\ngreenfield> ", log);
            assert.doesNotMatch(output.slice(log), /AMD-Vi event type=/);
        }
        child.kill("SIGKILL");
        assert.equal((await closed)[1], "SIGKILL");
    } catch (cause) {
        throw new Error(output, { cause });
    } finally {
        for (const ws of peers) ws.close();
        if (child.exitCode === null && child.signalCode === null) child.kill("SIGKILL");
        await closed.catch(() => {});
    }
}

async function checkDocs() {
    const image = journalImage();
    const unformatted = Buffer.from(image);
    unformatted.fill(0, 0, 8);
    await writeFile(disk, unformatted);
    await docsTrial(null, { expectFailure: true });
    assert.deepEqual(await readFile(disk), unformatted, "unformatted disk was modified");
    await writeFile(disk, image);
    if (process.env.KERNEL_BLOCK_EFI_DIR && !amdvi) {
        await docsTrial(null, { expectFailure: true, iommu: true });
        assert.deepEqual(await readFile(disk), image, "unmapped NVMe namespace was modified");
        console.log("PASS: UEFI NVMe refuses identity DMA under an unconfigured IOMMU");
    }
    const edits = [splice(1, 1, "first edit ".repeat(600)), splice(2, 1, "second edit"),
        splice(3, 1, "third edit")];
    const records = edits.map((edit, i) => Buffer.concat([Buffer.of(3, 0, 0, 0, i + 1), edit]));
    await docsTrial(async peer => {
        assert.deepEqual(await peer.next(), Buffer.of(4));
        for (const [i, edit] of edits.entries()) {
            peer.submit(edit);
            assert.deepEqual(await peer.next(), records[i]);
        }
    });
    await docsTrial(async peer => {
        for (const record of records) assert.deepEqual(await peer.next(), record);
        assert.deepEqual(await peer.next(), Buffer.of(4));
    });
    const fd = await open(disk, "r+");
    try {
        // The third commit reused bank 1. Corrupt its second data page without changing its header.
        const bad = Buffer.alloc(1);
        const offset = bank + 3 * page;
        await fd.read(bad, 0, 1, offset);
        bad[0] ^= 0xff;
        await fd.write(bad, 0, 1, offset);
    } finally { await fd.close(); }
    await docsTrial(async peer => {
        assert.deepEqual(await peer.next(), records[0]);
        assert.deepEqual(await peer.next(), records[1]);
        assert.deepEqual(await peer.next(), Buffer.of(4));
    }, { recovery: true });
    console.log(`PASS: Docs rejects unformatted media, replays flushed edits, and recovers the previous journal bank${amdvi ?
        " with NVMe and VirtIO-net under AMD-Vi" : ""}`);
}

try {
    const expected = Buffer.from(blank);
    for (const [page, key] of [[1, 3], [7, 59]])
        for (let i = 0; i < 3 * 4096; i++) expected[page * 4096 + i] = (i * 13 + key) & 255;
    for (const lba of nvme ? [512, 4096] : [512]) {
        await writeFile(disk, blank);
        if (!nvme) {
            await trial(true, false, lba, "readonly");
            assert.deepEqual(await readFile(disk), blank);
        }
        await trial(false, true, lba, nvme ? "write-nvme" : "write");
        await trial(false, false, lba, "detach", "detach-flush", "verify");
        assert.deepEqual(await readFile(disk), expected);
        console.log(`PASS: ${nvme ? "NVMe" : "VirtIO"} ${lba}-byte blocks, async I/O, flush, restart and DMA cleanup`);
    }
    if (cpus > 1) {
        const output = await trial(false, false, 512, "progress");
        const wait = /blockprobe: sleeps=(\d+) polls=(\d+) total_ns=(\d+) max_ns=(\d+)/.exec(output);
        assert(wait, output);
        const [, sleeps, polls, total, max] = wait.map(Number);
        const polling = process.env.KERNEL_BLOCK_BUSY_POLL === "1";
        assert(polling ? !sleeps && polls > 0 : sleeps > 0 && !polls, "unexpected block wait path");
        console.log(JSON.stringify({ device: nvme ? "NVMe" : "VirtIO", wait: polling ? "poll" : "irq",
            sleeps, polls, totalNs: total, maxNs: max }));
        console.log("PASS: synchronous reads on a throttled block device did not stall other CPUs' syscalls");
    }
    if (nvme) await checkDocs();
} finally {
    await unlink(disk).catch(error => { if (error.code !== "ENOENT") throw error; });
    await unlink(vars).catch(error => { if (error.code !== "ENOENT") throw error; });
    await rmdir(dir);
}

import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import { generateKeyPairSync } from "node:crypto";
import { once } from "node:events";
import { mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { createConnection, createServer } from "node:net";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";

const [seconds, make, qemu] = process.argv.slice(2);
const duration = Number(seconds);
assert(Number.isInteger(duration) && duration > 0 && duration <= 600);
const scratch = await mkdtemp(join(tmpdir(), "greenfield-ssh-check-"));
let guest, closed, transcript = "", guestFailure;
process.umask(0o077);

function sshString(bytes) {
    const header = Buffer.alloc(4);
    header.writeUInt32BE(bytes.length);
    return Buffer.concat([header, bytes]);
}

function rsaBlob(key) {
    const { e, n } = key.export({ format: "jwk" });
    const modulus = Buffer.from(n, "base64url");
    return Buffer.concat([
        sshString(Buffer.from("ssh-rsa")), sshString(Buffer.from(e, "base64url")),
        sshString(Buffer.concat([Buffer.of(0), modulus])),
    ]);
}

async function portOnLoopback() {
    const server = createServer().listen(0, "127.0.0.1");
    await once(server, "listening");
    const { port } = server.address();
    await new Promise((resolve, reject) => server.close(err => err ? reject(err) : resolve()));
    return port;
}

try {
    const { privateKey, publicKey } = generateKeyPairSync("rsa", { modulusLength: 2048 });
    const host = rsaBlob(publicKey);
    await writeFile(join(scratch, "host.der"), privateKey.export({ type: "pkcs1", format: "der" }));
    await writeFile(join(scratch, "host.blob"), host);
    await writeFile(join(scratch, "known_hosts"), `greenfield-test ssh-rsa ${host.toString("base64")}\n`);
    const client = join(scratch, "client"), rejected = join(scratch, "rejected");
    for (const [file, bits] of [[client, "3072"], [rejected, "2048"]]) {
        execFileSync("ssh-keygen", ["-q", "-t", "rsa", "-b", bits, "-N", "", "-f", file], { timeout: 10000 });
    }
    const blob = (await readFile(`${client}.pub`, "utf8")).split(" ")[1];
    await writeFile(join(scratch, "authorized.blob"), Buffer.from(blob, "base64"));
    execFileSync(make, ["KERNEL_PROFILE=", "KERNEL_BOOT=multiboot", "KERNEL_GND=0", "KERNEL_DOCS_TLS=0", "KERNEL_DOCS_AES=0",
        "KERNEL_AP_READY=0", "KERNEL_FAST_BOOT=0", "BOOT_TIMING=0", "KERNEL_BOOT_TRACE=0",
        "KERNEL_TCP_CLOSE_RESERVE=0", "KERNEL_NET_TX_FAULT=0", `KERNEL_SSH_DIR=${scratch}`, "kernel"],
    { timeout: 120000, stdio: ["ignore", "ignore", "inherit"] });

    const port = await portOnLoopback(), deadline = AbortSignal.timeout(duration * 1000);
    guest = spawn(qemu, ["-machine", "q35,accel=tcg", "-cpu", "qemu64,+rdrand", "-m", "64M",
        "-kernel", join(scratch, "x86_64", "ssh", "kernel.bin"),
        "-nodefaults", "-monitor", "none", "-display", "none", "-serial", "stdio", "-no-reboot",
        "-device", "isa-debug-exit,iobase=0xf4,iosize=4",
        "-netdev", `user,id=gf,restrict=on,hostfwd=tcp:127.0.0.1:${port}-10.0.2.15:2222`,
        "-device", "virtio-net-pci,netdev=gf,disable-legacy=on,mq=on,vectors=6",
    ], { stdio: ["pipe", "pipe", "inherit"], signal: deadline });
    guest.on("error", err => { guestFailure = err; });
    guest.stdin.on("error", err => { guestFailure ??= err; });
    closed = new Promise(resolve => guest.once("close", resolve));
    guest.stdout.setEncoding("utf8").on("data", chunk => { transcript += chunk.replaceAll("\r", ""); });

    async function waitFor(text, start = 0) {
        while (!transcript.includes(text, start)) {
            if (guestFailure) throw guestFailure;
            assert.equal(guest.exitCode, null, "guest exited before the expected prompt");
            await delay(20, undefined, { signal: deadline });
        }
    }

    async function ssh(key, args = [], input = "") {
        const child = spawn("ssh", ["-F", "/dev/null", "-T", "-i", key, "-p", String(port),
            "-oBatchMode=yes", "-oIdentitiesOnly=yes", "-oStrictHostKeyChecking=yes", "-oConnectTimeout=5", "-oLogLevel=ERROR",
            "-oGlobalKnownHostsFile=/dev/null", `-oUserKnownHostsFile=${join(scratch, "known_hosts")}`,
            "-oHostKeyAlias=greenfield-test", ...args,
        ], { stdio: ["pipe", "pipe", "pipe"], signal: deadline });
        let out = "", err = "", inputFailure;
        child.stdout.setEncoding("utf8").on("data", chunk => { out += chunk; });
        child.stderr.setEncoding("utf8").on("data", chunk => { err += chunk; });
        child.stdin.on("error", e => { if (e.code !== "EPIPE") inputFailure = e; });
        child.stdin.end(input);
        const [status] = await once(child, "close");
        if (inputFailure) throw inputFailure;
        return { status, out, err };
    }

    await waitFor("greenfield> ");
    guest.stdin.write("dhcp static 10.0.2.15 255.255.255.0 10.0.2.2 10.0.2.3\n");
    await waitFor("dns 10.0.2.3\ngreenfield> ");
    guest.stdin.write("sshd\n");
    await waitFor("sshd: listening as greenfield on port 2222\n");
    const socket = createConnection({ port, host: "127.0.0.1" });
    try {
        let banner = "";
        while (!banner.includes("\n")) {
            const [bytes] = await once(socket, "data", { signal: deadline });
            banner += bytes.toString("ascii");
        }
        assert.equal(banner, "SSH-2.0-Greenfield\r\n");
    } finally { socket.destroy(); }

    assert.deepEqual(await ssh(client, ["greenfield@127.0.0.1", "echo 'encrypted test'"]),
        { status: 0, out: "encrypted test\n", err: "" });
    assert.deepEqual(await ssh(client, ["greenfield@127.0.0.1"], "echo remote prompt\necho 'another line'\nexit\n"),
        { status: 0, out: "Greenfield diagnostic shell. Type help or exit.\ngreenfield-ssh> remote prompt\n" +
            "greenfield-ssh> another line\n" +
            "greenfield-ssh> ", err: "" });
    const netinfo = await ssh(client, ["greenfield@127.0.0.1", "netinfo"]);
    assert.equal(netinfo.status, 0, netinfo.err);
    assert.match(netinfo.out, /^address: 10\.0\.2\.15$/m);
    for (const [key, user] of [[rejected, "greenfield"], [client, "root"]]) {
        const result = await ssh(key, [`${user}@127.0.0.1`, "echo should-not-run"]);
        assert.equal(result.status, 255);
        assert.match(result.err, /Permission denied \(publickey\)/);
        assert.equal(result.out, "");
    }
    assert.deepEqual(await ssh(client, ["greenfield@127.0.0.1", "reboot"]),
        { status: 127, out: "sshd: command unavailable; see help\n", err: "" });
    const forwarded = await ssh(client, ["-W", "10.0.2.2:80", "greenfield@127.0.0.1"]);
    assert.equal(forwarded.status, 255);
    assert.match(forwarded.err, /stdio forwarding failed|administratively prohibited/);
    let after = transcript.length;
    guest.stdin.write("\x03");
    await waitFor("^C\nexit status 130\ngreenfield> ", after);
    after = transcript.length;
    guest.stdin.write("sshd\n");
    await waitFor("sshd: listening as greenfield on port 2222\n", after);
    assert.deepEqual(await ssh(client, ["greenfield@127.0.0.1", "echo after restart"]),
        { status: 0, out: "after restart\n", err: "" });
    after = transcript.length;
    guest.stdin.write("\x03");
    await waitFor("^C\nexit status 130\ngreenfield> ", after);
    assert.doesNotMatch(transcript, /encrypted test|remote prompt/);
    guest.stdin.end("shutdown\n");
    assert.equal(await closed, 33);
    assert.match(transcript, /all allocated pages reclaimed/);
    console.log("PASS: OpenSSH key pinning, server-first banner, authenticated shell and exec, unauthorized access refused");
} catch (error) {
    console.error(transcript);
    throw error;
} finally {
    if (guest && guest.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
    await closed;
    await rm(scratch, { recursive: true, force: true });
}

import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { createServer } from "node:net";
import { setTimeout as delay } from "node:timers/promises";
import { checksum, ethernetFrame, tcpSegment } from "./network-wire.mjs";

const [seconds, qemu, ...boot] = process.argv.slice(2);
const duration = Number(seconds);
assert(qemu && Number.isInteger(duration) && duration > 0 && duration <= 600);
const deadline = AbortSignal.timeout(duration * 1000);
const hex = text => Buffer.from(text, "hex");
const routerMac = hex("020000000001"), guestMac = hex("525400123456");
const link = hex("fe800000000000000000000000000001"), allNodes = hex("ff020000000000000000000000000001");
const guestLink = hex("fe80000000000000505400fffe123456");
const peerAddress = hex("20010db8000000010000000000000002");
const guestAddress = hex("20010db800000001505400fffe123456");
const remoteAddress = hex("20010db8000000020000000000000002");
const solicited = hex("ff0200000000000000000001ff123456");
const multicastMac = hex("3333ff123456");
const guestPort = 18443, clientPort = 49152;
const SYN = 2, ACK = 16, FIN = 1;
const validSeconds = 6;
const empty = Buffer.alloc(0);
let peer, guest, failure, advertised = false, resolved = false, established = false, fin = false;
let dadObserved = false, firstAdvert, renewedAt;
let outbound, clientSyn = false, routerResolved = false;
let renewedReply = false, expiredProbe = false, linkReply = false;
let seq = 9000, ack = 0, response = "", transcript = "";

function pseudo(source, dest, kind, len) {
    const tail = Buffer.alloc(8);
    tail.writeUInt32BE(len);
    tail[7] = kind;
    return Buffer.concat([source, dest, tail]);
}

function ipv6(source, dest, to, kind, payload) {
    const ip = Buffer.alloc(40);
    ip[0] = 0x60;
    ip.writeUInt16BE(payload.length, 4);
    ip[6] = kind;
    ip[7] = kind === 58 ? 255 : 64;
    source.copy(ip, 8);
    dest.copy(ip, 24);
    const field = kind === 58 ? 2 : 16;
    payload.writeUInt16BE(0, field);
    payload.writeUInt16BE(checksum(pseudo(source, dest, kind, payload.length), payload), field);
    peer.write(ethernetFrame(to, routerMac, 0x86dd, Buffer.concat([ip, payload])));
}

function send(flags, data = empty) {
    const segment = tcpSegment(0, 0, clientPort, guestPort, seq, ack, flags, 8192, data, 1440);
    ipv6(peerAddress, guestAddress, guestMac, 6, segment);
    seq += data.length + Number(!!(flags & (SYN | FIN)));
}

function advertise() {
    const ra = Buffer.alloc(48);
    ra[0] = 134; ra[4] = 64;
    ra.writeUInt16BE(20, 6);
    ra[16] = 3; ra[17] = 4; ra[18] = 64; ra[19] = 0xc0;
    ra.writeUInt32BE(validSeconds, 20); ra.writeUInt32BE(2, 24);
    guestAddress.copy(ra, 32, 0, 8);
    ipv6(link, allNodes, hex("333300000001"), 58, ra);
}

function probe(target, source) {
    const ns = Buffer.alloc(32);
    ns[0] = 135; ns[24] = 1; ns[25] = 1;
    target.copy(ns, 8);
    routerMac.copy(ns, 26);
    ipv6(source, solicited, multicastMac, 58, ns);
}

function receive(frame) {
    if (frame.length < 54 || frame.readUInt16BE(12) !== 0x86dd) return;
    const ip = frame.subarray(14, 54), packet = frame.subarray(54, 54 + ip.readUInt16BE(4));
    const src = ip.subarray(8, 24), dst = ip.subarray(24);
    assert.equal(checksum(pseudo(src, dst, ip[6], packet.length), packet), 0);
    if (outbound && ip[6] === 58 && packet[0] === 135 && packet.subarray(8, 24).equals(link)) {
        const reply = Buffer.alloc(32);
        reply[0] = 136; reply[4] = 0x60; reply[24] = 2; reply[25] = 1;
        link.copy(reply, 8);
        routerMac.copy(reply, 26);
        ipv6(link, src, guestMac, 58, reply);
        routerResolved = true;
    } else if (outbound && ip[6] === 6 && packet[13] === SYN) {
        assert.deepEqual(dst, outbound);
        assert.deepEqual(src, outbound === link ? guestLink : guestAddress);
        assert.deepEqual(frame.subarray(0, 6), routerMac);
        const port = packet.readUInt16BE(0);
        assert.equal(packet.readUInt16BE(2), guestPort);
        clientSyn = true;
        const reply = tcpSegment(0, 0, guestPort, port, 5000,
            (packet.readUInt32BE(4) + 1) >>> 0, SYN | ACK, 8192, empty, 1440);
        ipv6(outbound, src, guestMac, 6, reply);
    } else if (ip[6] === 58 && packet[0] === 133) {
        if (outbound) advertise();
        else if (!advertised) {
            advertised = true;
            firstAdvert = performance.now();
            advertise();
        } else if (!renewedAt) {
            assert(fin, "renewal started before the first HTTP transfer completed");
            renewedAt = performance.now();
            advertise();
        }
    } else if (ip[6] === 58 && packet[0] === 135 && advertised && !dadObserved &&
               packet.subarray(8, 24).equals(guestAddress)) {
        assert.deepEqual(src, Buffer.alloc(16));
        dadObserved = true;
        delay(1100, undefined, { signal: deadline }).then(() => {
            probe(guestAddress, peerAddress);
        }).catch(error => { failure ??= error; });
    } else if (!outbound && ip[6] === 58 && packet[0] === 136) {
        if (src.equals(guestLink)) {
            assert.deepEqual(dst, link);
            linkReply = true;
        } else {
            assert.deepEqual(src, guestAddress);
            assert.deepEqual(dst, peerAddress);
            assert.deepEqual(packet.subarray(8, 24), guestAddress);
            assert(!expiredProbe, "expired SLAAC address still answered neighbor discovery");
            if (resolved) renewedReply = true;
            else {
                resolved = true;
                send(SYN);
            }
        }
    } else if (!outbound && ip[6] === 6 && packet.readUInt16BE(2) === clientPort) {
        assert.deepEqual(src, guestAddress);
        assert.deepEqual(dst, peerAddress);
        const flags = packet[13], data = packet.subarray((packet[12] >> 4) * 4);
        const from = packet.readUInt32BE(4);
        if ((flags & (SYN | ACK)) === (SYN | ACK) && !established) {
            assert.equal(packet.readUInt32BE(8), seq);
            established = true;
            ack = (from + 1) >>> 0;
            send(ACK, Buffer.from(`GET /health HTTP/1.1\r\nHost: 127.0.0.1:${guestPort}\r\nConnection: close\r\n\r\n`));
        } else if (from === ack && (data.length || flags & FIN)) {
            response += data.toString();
            ack = (ack + data.length + Number(!!(flags & FIN))) >>> 0;
            send(flags & FIN ? FIN | ACK : ACK);
            if (flags & FIN) fin = true;
        }
    }
}

const fixture = createServer(socket => {
    peer = socket;
    let input = empty;
    peer.on("data", bytes => {
        try {
            input = Buffer.concat([input, bytes]);
            while (input.length >= 4) {
                const len = input.readUInt32BE(0);
                assert(len >= 14 && len <= 1514);
                if (input.length < len + 4) break;
                receive(input.subarray(4, len + 4));
                input = input.subarray(len + 4);
            }
        } catch (error) { failure = error; }
    });
    peer.on("error", err => { failure ??= err; });
}).listen(0, "127.0.0.1");
try {
    await once(fixture, "listening", { signal: deadline });
    guest = spawn(qemu, [...boot, "-netdev",
        `stream,id=gf,addr.type=inet,addr.host=127.0.0.1,addr.port=${fixture.address().port}`,
        "-device", "virtio-net-pci,netdev=gf,mac=52:54:00:12:34:56,disable-legacy=on",
    ], { signal: deadline, stdio: ["pipe", "pipe", "inherit"] });
    const closed = once(guest, "close"); closed.catch(() => {});
    guest.stdout.setEncoding("utf8").on("data", chunk => { transcript += chunk.replaceAll("\r", ""); });
    guest.stdin.on("error", err => { failure ??= err; });
    const until = async predicate => {
        while (!predicate()) {
            assert.ifError(failure);
            assert.equal(guest.exitCode, null, transcript);
            await delay(15, undefined, { signal: deadline });
        }
    };
    await until(() => transcript.includes("greenfield> "));
    guest.stdin.write(`docs ${guestPort}\n`);
    await until(() => fin);
    assert(advertised && dadObserved && resolved && established);
    assert.match(response, /^HTTP\/1\.1 200 OK\r\n/);
    assert.equal(JSON.parse(response.split("\r\n\r\n")[1]).writable, true);
    await until(() => renewedAt);
    await until(() => performance.now() > firstAdvert + validSeconds * 1000 + 300);
    probe(guestAddress, peerAddress);
    await until(() => renewedReply);
    await until(() => performance.now() > renewedAt + validSeconds * 1000 + 500);
    expiredProbe = true;
    probe(guestAddress, peerAddress);
    probe(guestLink, link);
    await until(() => linkReply);
    await delay(250, undefined, { signal: deadline });
    assert.ifError(failure);

    guest.stdin.write("\x03");
    await until(() => transcript.includes("exit status 130\ngreenfield> "));
    outbound = link;
    guest.stdin.write(`tcpcheck fe80::1 ${guestPort}\n`);
    await until(() => transcript.includes(`connected to [fe80::1]:${guestPort}`));
    assert(clientSyn && routerResolved);
    outbound = remoteAddress;
    clientSyn = routerResolved = false;
    guest.stdin.write(`tcpcheck 2001:db8:0:2::2 ${guestPort}\n`);
    await until(() => transcript.includes(`connected to [2001:db8:0:2::2]:${guestPort}`));
    assert(clientSyn && routerResolved);
    guest.stdin.end("shutdown\n");
    assert.equal((await closed)[0], 33);
    assert.match(transcript, /all allocated pages reclaimed/);
    console.log("PASS: IPv6-only HTTP, SLAAC/DAD renewal and expiry, and link-local and routed TCP with NDP");
} catch (error) {
    throw new Error(transcript, { cause: error });
} finally {
    peer?.destroy();
    fixture.close();
    if (guest?.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
}

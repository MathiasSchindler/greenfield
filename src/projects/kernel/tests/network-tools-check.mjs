import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, rm, rmdir } from "node:fs/promises";
import { createConnection, createServer } from "node:net";
import { join } from "node:path";
import { checksum, ethernetFrame, ipv4Packet, tcpSegment } from "./network-wire.mjs";

const [seconds, qemu, ...args] = process.argv.slice(2);
const duration = Number(seconds);
assert(Number.isInteger(duration) && duration > 0 && duration <= 600);
const deadline = AbortSignal.timeout(duration * 1000);
const address = 0x0a07002c, mask = 0xffffff00, router = 0x0a070001, dns = 0x0a070035;
const target = 0xc0000250, mac = Buffer.from([2, 0, 0, 0, 0, 1]);
const fastText = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
const allowTimeout = process.env.KERNEL_NETWORK_ALLOW_TIMEOUT === "1";
const compareAdverse = process.env.KERNEL_NETWORK_COMPARE_ADVERSE === "1";
const pollOnly = process.env.KERNEL_NETWORK_POLL_FIXTURE === "1";
const commands = [
    "nettraffic", "netinfo", "dhcp show", "dhcp static 10.7.0.45 255.255.255.0 10.7.0.1 10.7.0.53",
    "dhcp static 10.7.0.44 255.255.255.0 10.7.0.1 10.7.0.53",
    "dhcp show", "netinfo", "lspci",
    "nettraffic 1 &", "ping 192.0.2.80", "wait", "nettraffic 1", "netbench 192.0.2.80 3 1472",
    "curl https://192.0.2.80/", "curl http://192.0.2.80:9010/test > fetched", "cat fetched",
    "curl -I http://192.0.2.80:9011/", "curl http://192.0.2.80:9012", "curl http://192.0.2.80:9013",
    "curl http://192.0.2.80:9014", "curl http://192.0.2.80:9015", "tcpcheck 192.0.2.80 9016",
    "dhcp", "dhcp renew", "dhcp show", "dig fixture.test.", "ping fixture.test",
    "traceroute fixture.test 3", "netcat fixture.test 9000 'hello world!'",
    `netcat 192.0.2.80 9001 ${fastText}`, "dhcp renew", "docs 9002 &", "dig fixture.test.",
    "ping fixture.test", "netprobe hold", "nettraffic", "shutdown",
];
let discovered = 0, requested = 0, renewed = 0, sourcePort = 0, peerNext = 0, received = "";
let syns = 0, probes = 0, mssSegments = 0, overlapInFlight = false;
let dnsQueries = 0, traces = 0, socket, output = "", cursor = 0, command = 0, failure;
let fastPort, fastNext, fastGapAt, fastRecoveryMs, fastDuplicateAcks = 0, fastReceived = "";
let replyStarted, replyCompleted, backupResponse;
let dnsPort, dnsNext, dnsWire = Buffer.alloc(0), dnsReplyAt;
let dnsTcpMs, probeCount = 0;
let renewedAt, rebindTimer;
let guestMac, docsStarted, echoCount = 0, echoAt, echoMs;
let heldDns, holdStarted, overlappedHold = false;
let monitorStarted = false;
const flows = [49100, 49101].map((port, index) => ({
    port, explicit: !index, seq: 7000 + index * 1000, data: Buffer.alloc(0),
}));
const getAsset = Buffer.from("GET /visual.mjs HTTP/1.1\r\nHost: 127.0.0.1:9002\r\nConnection: close\r\n\r\n");
const fastAhead = new Map();

function ethernet(to, type, data) {
    socket.write(ethernetFrame(to, mac, type, data));
}

function ipv4(to, source, dest, proto, data) {
    ethernet(to, 0x0800, ipv4Packet(source, dest, proto, data));
}

function udp(to, source, dest, sport, dport, data) {
    const message = Buffer.alloc(8 + data.length);
    message.writeUInt16BE(sport, 0);
    message.writeUInt16BE(dport, 2);
    message.writeUInt16BE(message.length, 4);
    data.copy(message, 8);
    ipv4(to, source, dest, 17, message);
}

function u32(n) {
    const bytes = Buffer.alloc(4);
    bytes.writeUInt32BE(n);
    return bytes;
}

function dhcp(to, request, source, dest) {
    assert.equal(request.readUInt32BE(236), 0x63825363);
    assert.equal(request[240], 53);
    assert.equal(request[241], 1);
    const kind = request[242];
    const ciaddr = request.readUInt32BE(12);
    if (ciaddr) {
        assert.equal(kind, 3);
        assert.equal(ciaddr, address);
        assert.equal(source, address);
        assert.equal(dest, renewed ? 0xffffffff : router);
        assert(!request.includes(Buffer.concat([Buffer.from([50, 4]), u32(address)]), 243));
        if (++renewed === 1) renewedAt = performance.now();
    } else if (kind === 1) discovered++;
    else {
        assert.equal(kind, 3);
        assert(request.includes(Buffer.concat([Buffer.from([50, 4]), u32(address)]), 243));
        assert(request.includes(Buffer.concat([Buffer.from([54, 4]), u32(router)]), 243));
        requested++;
    }
    const data = Buffer.alloc(240);
    request.copy(data, 0, 0, 8);
    data[0] = 2;
    data.writeUInt32BE(address, 16);
    request.copy(data, 28, 28, 34);
    data.writeUInt32BE(0x63825363, 236);
    const option = (n, v) => Buffer.concat([Buffer.from([n, 4]), u32(v)]);
    const options = Buffer.concat([Buffer.from([53, 1, kind === 1 ? 2 : 5]), option(54, router),
        option(1, mask), option(3, router), option(6, dns), option(51, ciaddr ? 6 : 3600),
        ...(ciaddr && renewed === 1 ? [option(59, 1)] : []), Buffer.from([255])]);
    udp(to, router, ciaddr || 0xffffffff, 67, 68, Buffer.concat([data, options]));
}

function arp(frame) {
    if (frame.readUInt16BE(20) !== 1) return;
    const targetIp = frame.readUInt32BE(38);
    if (!frame.readUInt32BE(28)) {
        assert([address, address + 1].includes(targetIp));
        probeCount++;
        if (targetIp === address + 1) {
            const p = Buffer.from(frame.subarray(14, 42));
            p.writeUInt16BE(2, 6);
            mac.copy(p, 8);
            p.writeUInt32BE(targetIp, 14);
            ethernet(frame.subarray(6, 12), 0x0806, p);
        }
        return;
    }
    assert([dns, router].includes(targetIp), "use the learned gateway for the off-subnet target");
    const p = Buffer.from(frame.subarray(14, 42));
    p.writeUInt16BE(2, 6);
    frame.copy(p, 18, 22, 32);
    mac.copy(p, 8);
    p.writeUInt32BE(targetIp, 14);
    ethernet(frame.subarray(6, 12), 0x0806, p);
}

function tcp(to, data) {
    const seq = data.readUInt32BE(4), flags = data[13], from = data.readUInt16BE(0);
    assert.equal(data.readUInt16BE(2), 9000);
    const payload = data.subarray((data[12] >> 4) * 4);
    let sendFlags = 0x10, replyData = Buffer.alloc(0), replySeq = 3051, window = 8192;
    if (flags === 2) {
        if (++syns === 1) {
            sourcePort = from;
            peerNext = (seq + 1) >>> 0;
            return; // Drop the first SYN.
        }
        assert.equal(from, sourcePort);
        assert.equal((seq + 1) >>> 0, peerNext);
        sourcePort = from;
        peerNext = (seq + 1) >>> 0;
        sendFlags = 0x12;
        replySeq = 3050;
        window = 0;
    } else {
        assert.equal(from, sourcePort);
        if (!payload.length && !(flags & 1)) return;
        const ahead = (seq - peerNext) >>> 0;
        if (ahead && ahead < 0x80000000 && payload.length) {
            overlapInFlight = true;
            reply(to, sendFlags, replySeq, window, replyData);
            return;
        }
        const skip = payload.length ? (peerNext - seq) >>> 0 : 0;
        assert(skip <= payload.length);
        if (!payload.length) assert.equal(seq, peerNext);
        if (payload.length) {
            assert(payload.length <= 3, "guest honored advertised MSS");
            if (!received) {
                assert.equal(payload.toString(), "h");
                if (++probes === 1) return; // Lost initial window update; retry the persist probe.
                // Open the window without consuming the probe.
                if (probes === 2) {
                    reply(to, sendFlags, replySeq, window, replyData);
                    return;
                }
            }
            if (payload.length - skip > 1 && !mssSegments) {
                received += payload.subarray(0, 1).toString();
                peerNext = (peerNext + 1) >>> 0;
                mssSegments++;
            } else {
                received += payload.subarray(skip).toString();
                peerNext = (peerNext + payload.length - skip) >>> 0;
            }
        }
        if (flags & 1) {
            assert.equal(received, "hello world!");
            peerNext = (peerNext + 1) >>> 0;
            const first = Buffer.from("echo: "), last = Buffer.from("hello\n");
            reply(to, 0x19, replySeq + first.length, window, last);
            if (allowTimeout) {
                reply(to, 0x18, replySeq, window, first);
                reply(to, 0x19, replySeq + first.length, window, last);
                return;
            }
            replyStarted = performance.now();
            const earlierAck = (peerNext - 1) >>> 0; // Formed before the peer saw our FIN.
            reply(to, 0x18, replySeq, window, Buffer.from("wrong!"), 9000, sourcePort, peerNext, true);
            reply(to, 0x18, replySeq, window, first, 9000, sourcePort, earlierAck);
            reply(to, 0x18, replySeq, window, first, 9000, sourcePort, earlierAck);
            if (compareAdverse) backupResponse = setTimeout(() => {
                if (!replyCompleted) reply(to, 0x18, replySeq, window, first);
            }, 200);
            return;
        }
    }
    reply(to, sendFlags, replySeq, window, replyData);
}

function fastTcp(to, data) {
    const seq = data.readUInt32BE(4), flags = data[13];
    const payload = data.subarray((data[12] >> 4) * 4);
    const send = (flags, number, bytes = Buffer.alloc(0)) =>
        reply(to, flags, number, 8192, bytes, 9001, fastPort, fastNext);
    if (flags === 2) {
        fastPort = data.readUInt16BE(0);
        fastNext = (seq + 1) >>> 0;
        send(0x12, 4050);
        return;
    }
    if (payload.length) {
        if (seq === fastNext && fastReceived.length === 12 && !fastGapAt) {
            fastGapAt = performance.now();
            return;
        }
        if (seq === fastNext) {
            if (fastGapAt && fastRecoveryMs === undefined) fastRecoveryMs = performance.now() - fastGapAt;
            fastAhead.set(seq, payload);
            while (fastAhead.has(fastNext)) {
                const part = fastAhead.get(fastNext);
                fastAhead.delete(fastNext);
                fastReceived += part.toString();
                fastNext = (fastNext + part.length) >>> 0;
            }
        } else if (((seq - fastNext) >>> 0) < 0x80000000) {
            if (!fastAhead.has(seq)) fastDuplicateAcks++;
            fastAhead.set(seq, payload);
        }
        send(0x10, 4051);
    } else if (flags & 1) {
        assert.equal(fastReceived, fastText);
        fastNext = (fastNext + 1) >>> 0;
        send(0x19, 4051, Buffer.from("fast recovery complete\n"));
    }
}

function dnsTcp(to, data) {
    const seq = data.readUInt32BE(4), flags = data[13];
    const send = (flags, number, bytes = Buffer.alloc(0)) =>
        reply(to, flags, number, 8192, bytes, 53, dnsPort, dnsNext, false, dns, 1460);
    if (flags === 2) {
        dnsPort = data.readUInt16BE(0);
        dnsNext = (seq + 1) >>> 0;
        send(0x12, 5050);
        return;
    }
    const payload = data.subarray((data[12] >> 4) * 4);
    if (payload.length && seq === dnsNext) {
        dnsNext = (dnsNext + payload.length) >>> 0;
        dnsWire = Buffer.concat([dnsWire, payload]);
        if (dnsWire.length < 2 || dnsWire.length !== dnsWire.readUInt16BE(0) + 2) {
            send(0x10, 5051);
            return;
        }
        const answer = dnsResponse(dnsWire.subarray(2), false);
        const length = Buffer.alloc(2);
        length.writeUInt16BE(answer.length);
        const wire = Buffer.concat([length, answer]);
        send(0x10, 5051, wire.subarray(0, 1));
        send(0x19, 5052, wire.subarray(1));
    } else if (flags & 1) {
        dnsTcpMs ??= performance.now() - dnsReplyAt;
        dnsNext = (dnsNext + 1) >>> 0;
        send(0x10, 5052 + 2 + dnsResponse(dnsWire.subarray(2), false).length);
    }
}

function dnsResponse(payload, truncated) {
    const response = Buffer.from(payload);
    response.writeUInt16BE(truncated ? 0x8380 : 0x8180, 2);
    if (truncated) return response;
    response.writeUInt16BE(1, 6);
    return Buffer.concat([response, Buffer.from("c00c000100010000003c0004", "hex"), u32(target)]);
}

function docsReply(flow, flags, bytes = Buffer.alloc(0)) {
    reply(guestMac, flags, flow.seq, 8192, bytes, flow.port, 9002, flow.ack, false, target, 1460);
    flow.seq += bytes.length + Boolean(flags & 1);
}

function docsTcp(to, ip, tcp) {
    const flow = flows.find(f => f.port === tcp.readUInt16BE(2));
    assert(flow);
    const seq = tcp.readUInt32BE(4), flags = tcp[13];
    if ((flags & 0x12) === 0x12) {
        assert.equal(tcp.readUInt32BE(8), flow.seq + 1);
        flow.seq++;
        flow.ack = (seq + 1) >>> 0;
        docsReply(flow, 0x18, getAsset);
        return;
    }
    const max = flow.explicit ? 900 : 1280;
    const body = tcp.subarray((tcp[12] >> 4) * 4);
    if (!body.length && !(flags & 1)) return;
    if (ip.length > max) {
        if (!flow.firstOversize) {
            flow.firstOversize = performance.now();
            if (flow.explicit) {
                const icmp = Buffer.concat([Buffer.from([3, 4, 0, 0, 0, 0, max >> 8, max & 255]), ip.subarray(0, 28)]);
                icmp.writeUInt16BE(checksum(icmp), 2);
                ipv4(to, router, address, 1, icmp);
            }
        }
        return;
    }
    if (seq !== flow.ack) {
        assert(!flow.explicit || flow.data.length !== max - 40,
            "path-MTU recovery must send the second resized segment without a data ACK");
        docsReply(flow, 0x10);
        return;
    }
    if (flow.firstOversize && !flow.shrunkAt) flow.shrunkAt = performance.now();
    flow.ack = (flow.ack + body.length + Boolean(flags & 1)) >>> 0;
    flow.data = Buffer.concat([flow.data, body]);
    assert(flow.data.length < 196608);
    if (flags & 1) {
        const head = flow.data.indexOf("\r\n\r\n");
        assert(head > 0);
        const fields = flow.data.subarray(0, head).toString();
        assert.match(fields, /^HTTP\/1\.1 200/);
        const contentLength = Number(/content-length: (\d+)/i.exec(fields)?.[1]);
        assert(contentLength > 4096);
        assert.equal(flow.data.length - head - 4, contentLength);
        docsReply(flow, 0x11);
        flow.completed = true;
        const next = flows[1];
        if (flow.explicit) {
            overlappedHold = !output.includes("netprobe: UDP queue isolated");
            udp(guestMac, target, address, 7000, 9002, Buffer.of(12));
            docsReply(next, 2);
        }
    } else if (!flow.explicit || flow.data.length !== max - 40) docsReply(flow, 0x10);
}

function reply(to, flags, seq, window, payload, port = 9000, dest = sourcePort,
               next = peerNext, damaged = false, server = target, mss = 3) {
    ipv4(to, server, address, 6, tcpSegment(server, address, port, dest, seq, next, flags, window, payload, mss, damaged));
}

const webReplies = [
    ["HTTP/1.1 200 OK\r\ncOnTeNt-LeNgTh: 8\r\n\r", "\nfetched\n"],
    ["HTTP/1.0 200 OK\r\nContent-Length: 8\r\n\r\n"],
    ["HTTP/1.0 404 Missing\r\n\r\nhidden\n"],
    ["HTTP/1.0 200 OK\r\nContent-Length: 99\r\n\r\nshort\n"],
    ["HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"],
    ["HTTP/1.0 200 OK\r\n\r\nclose framed\n"],
];
let httpRequests = 0, tcpChecks = 0;

function webTcp(to, data, port) {
    const from = data.readUInt16BE(0), seq = data.readUInt32BE(4), flags = data[13];
    const payload = data.subarray((data[12] >> 4) * 4);
    const start = 7001;
    if (flags === 2) {
        if (port === 9016) tcpChecks++;
        reply(to, 0x12, start - 1, 8192, Buffer.alloc(0), port, from, seq + 1, false, target, 1460);
    } else if (payload.length) {
        const method = port === 9011 ? "HEAD" : "GET";
        assert.equal(payload.toString(), `${method} ${port === 9010 ? "/test" : "/"} HTTP/1.0\r\n` +
            `Host: 192.0.2.80:${port}\r\nConnection: close\r\n\r\n`);
        httpRequests++;
        let next = start;
        const chunks = webReplies[port - 9010];
        for (const [i, text] of chunks.entries()) {
            const bytes = Buffer.from(text);
            reply(to, i === chunks.length - 1 ? 0x19 : 0x18, next, 8192, bytes, port, from, seq + payload.length);
            next += bytes.length;
        }
    }
}

function processFrame(frame) {
    if (frame.length < 42) return;
    const type = frame.readUInt16BE(12);
    guestMac = Buffer.from(frame.subarray(6, 12));
    if (type === 0x0806) { arp(frame); return; }
    if (type !== 0x0800) return;
    const ip = frame.subarray(14, 14 + frame.readUInt16BE(16));
    const to = frame.subarray(6, 12), source = ip.readUInt32BE(12), dest = ip.readUInt32BE(16);
    assert.equal(checksum(ip.subarray(0, 20)), 0);
    const data = ip.subarray(20);
    if (ip[9] === 17) {
        const sport = data.readUInt16BE(0), dport = data.readUInt16BE(2);
        const payload = data.subarray(8);
        if (dport === 67) { dhcp(to, payload, source, dest); return; }
        assert.equal(source, address);
        assert.equal(dest, dns);
        assert.equal(dport, 53);
        assert.equal(payload.subarray(12, 26).toString("hex"), "0766697874757265047465737400");
        dnsQueries++;
        if (dnsQueries === 4) dnsReplyAt = performance.now();
        if (dnsQueries === 5) {
            heldDns = () => udp(to, dns, address, 53, sport, dnsResponse(payload, false));
            echoAt = performance.now();
            for (const id of [1, 2]) {
                const echo = Buffer.concat([Buffer.from([8, 0, 0, 0, 2, 0, 0, id]), Buffer.from("ping-docs")]);
                echo.writeUInt16BE(checksum(echo), 2);
                ipv4(guestMac, target, address, 1, echo);
            }
        } else udp(to, dns, address, 53, sport, dnsResponse(payload, dnsQueries === 4));
    } else if (ip[9] === 1) {
        assert.equal(source, address);
        assert.equal(dest, target);
        assert.equal(checksum(data), 0);
        if (!data[0] && docsStarted) {
            assert.equal(data.readUInt16BE(4), 512);
            assert.equal(data.readUInt16BE(6), 1);
            assert.equal(data.subarray(8).toString(), "ping-docs");
            echoCount++;
            echoMs = performance.now() - echoAt;
            assert(heldDns, "Docs must answer while DNS reply is pending");
            heldDns();
            heldDns = undefined;
            return;
        }
        if (ip[8] === 1) {
            traces++;
            const reply = Buffer.concat([Buffer.from([11, 0, 0, 0, 0, 0, 0, 0]), ip.subarray(0, 28)]);
            reply.writeUInt16BE(checksum(reply), 2);
            ipv4(to, router, address, 1, reply);
        } else {
            if (data.length === 1480) {
                assert.equal(frame.length, 1514);
                if (data.readUInt16BE(6) === 2) return;
            }
            const reply = Buffer.from(data);
            reply[0] = 0;
            reply.writeUInt16BE(0, 2);
            reply.writeUInt16BE(checksum(reply), 2);
            ipv4(to, target, address, 1, reply);
        }
    } else if (ip[9] === 6) {
        assert.equal(source, address);
        if (data.readUInt16BE(0) === 9002) {
            assert.equal(dest, target);
            docsTcp(to, ip, data);
            return;
        }
        if (data.readUInt16BE(2) === 53) {
            assert.equal(dest, dns);
            dnsTcp(to, data);
            return;
        }
        assert.equal(dest, target);
        const dport = data.readUInt16BE(2);
        if (dport >= 9010 && dport <= 9016) webTcp(to, data, dport);
        else if (dport === 9001) fastTcp(to, data);
        else tcp(to, data);
    }
}

const fixture = createServer(peer => {
    socket = peer;
    let input = Buffer.alloc(0);
    peer.on("data", chunk => {
        try {
            input = Buffer.concat([input, chunk]);
            while (input.length >= 4) {
                const len = input.readUInt32BE(0);
                assert(len >= 14 && len <= 1514);
                if (input.length < len + 4) break;
                processFrame(input.subarray(4, len + 4));
                input = input.subarray(len + 4);
            }
        } catch (error) {
            failure = error;
            guest.kill("SIGKILL");
        }
    });
    peer.on("error", err => { failure ??= err; });
}).listen(0, "127.0.0.1");
await once(fixture, "listening", { signal: deadline });
const qtestDir = pollOnly ? await mkdtemp("/tmp/greenfield-net-poll-") : undefined;
const qtestPath = qtestDir && join(qtestDir, "qtest");
const guest = spawn(qemu, [...args, "-netdev",
    `stream,id=gf,addr.type=inet,addr.host=127.0.0.1,addr.port=${fixture.address().port}`,
    "-device", `virtio-net-pci,netdev=gf,${pollOnly ? "disable-modern=on,addr=0x5" :
        "disable-legacy=on,mq=on,vectors=6"}`,
    ...(pollOnly ? ["-qtest", `unix:${qtestPath},server=on,wait=off`, "-qtest-log", "/dev/null"] : []),
], { stdio: ["pipe", "pipe", "inherit"], signal: deadline });
guest.stdin.on("error", err => { failure ??= err; });
let routeReady = !pollOnly, settingRoute = false;
async function forcePolling() {
    const config = createConnection(qtestPath);
    try {
        await once(config, "connect", { signal: deadline });
        for (const [request, expected] of [["outl 0xcf8 0x80002800", "OK"], ["inw 0xcfc", "OK 0x1af4"],
            ["outl 0xcf8 0x8000283c", "OK"], ["outb 0xcfc 0xff", "OK"]]) {
            const reply = once(config, "data", { signal: deadline });
            config.write(`${request}\n`);
            assert.equal((await reply)[0].toString().trim(), expected);
        }
    } finally { config.destroy(); }
}
guest.stdout.setEncoding("utf8").on("data", chunk => {
    output += chunk.replaceAll("\r", "");
    if (replyStarted && replyCompleted === undefined && output.includes("echo: hello\n"))
        replyCompleted = performance.now() - replyStarted;
    if (!docsStarted && output.includes("http://127.0.0.1:9002\n")) {
        docsStarted = true;
    }
    if (!holdStarted && output.includes("netprobe: UDP endpoint stalled\n")) {
        holdStarted = true;
        docsReply(flows[0], 2);
        for (let i = 0; i < 12; i++) udp(guestMac, target, address, 7000, 9002, Buffer.of(i));
    }
    if (!monitorStarted && output.includes("nettraffic: sampling\n")) {
        monitorStarted = true;
        const reply = Buffer.alloc(46);
        reply.writeUInt16BE(1, 0);
        reply.writeUInt16BE(0x0800, 2);
        reply[4] = 6;
        reply[5] = 4;
        reply.writeUInt16BE(2, 6);
        mac.copy(reply, 8);
        reply.writeUInt32BE(router, 14);
        guestMac.copy(reply, 18);
        reply.writeUInt32BE(address, 24);
        ethernet(Buffer.alloc(6, 255), 0x0806, reply);
        const ipv6 = Buffer.alloc(40);
        ipv6[0] = 0x60;
        ethernet(guestMac, 0x86dd, ipv6);
    }
    if (!routeReady && !settingRoute && output.includes("greenfield> ")) {
        settingRoute = true;
        forcePolling().then(() => { routeReady = true; feedCommands(); }).catch(error => {
            failure = error;
            guest.kill("SIGKILL");
        });
    }
    feedCommands();
});
function feedCommands() {
    while (routeReady && command < commands.length) {
        if (commands[command - 1] === "docs 9002 &" && !docsStarted) break;
        if (commands[command - 1] === "netprobe hold" &&
            !output.includes("IPv4 lease expired; renew or reacquire it")) break;
        if (commands[command - 1] === "nettraffic 1 &" && !monitorStarted) break;
        const at = output.indexOf("greenfield> ", cursor);
        if (at < 0) break;
        cursor = at + "greenfield> ".length;
        const index = command++;
        if (commands[index] === "dhcp renew" && index === commands.lastIndexOf("dhcp renew")) {
            rebindTimer = setTimeout(() => guest.stdin.write(commands[index] + "\n"),
                                     Math.max(0, renewedAt + 1150 - performance.now()));
        } else guest.stdin.write(commands[index] + "\n");
    }
}

try {
    const [exit] = await once(guest, "close");
    if (failure) throw failure;
    assert.equal(exit, 33);
    assert.equal(command, commands.length);
    assert.match(output, /nettraffic\ntype  RX frames  RX bytes  TX frames  TX bytes\ntotal  0  0  0  0\n/);
    const sampleEnd = output.indexOf("greenfield> nettraffic 1\n");
    const sample = output.slice(output.indexOf("nettraffic: sampling\n"), sampleEnd);
    assert.match(sample, /ping 192\.0\.2\.80\nreply from 192\.0\.2\.80 seq=1/);
    assert.match(sample, /^total  4  \d+  2  \d+$/m);
    assert.match(sample, /^ARP  2  \d+  1  \d+$/m);
    assert.match(sample, /^ICMPv4  1  \d+  1  \d+$/m);
    assert.match(sample, /^IPv6  1  54  0  0$/m);
    assert.match(sample, /^broadcast  1  60  1  42$/m);
    const quiet = output.slice(sampleEnd, output.indexOf("greenfield> netbench "));
    assert.match(quiet, /^total  0  0  0  0$/m);
    const number = (text, label) => {
        const field = new RegExp(`^${label}: (\\d+)$`, "m").exec(text);
        assert(field, `missing ${label}`);
        return Number(field[1]);
    };
    const polls = number(quiet, "RX polls");
    assert(polls > 0);
    assert.equal(number(quiet, "RX empty polls"), polls);
    assert.equal(number(quiet, "RX budget hits"), 0);
    assert.equal(number(quiet, "NIC interrupts"), 0);
    const elapsed = number(quiet, "sample us");
    assert(elapsed >= 1000000 && elapsed < 1300000);
    const wakes = number(quiet, "network timer wakes");
    assert(wakes > 0 && wakes <= number(quiet, "network timer waits"));
    assert(wakes <= polls);
    assert.equal(number(quiet, "network polling wakes"), pollOnly ? wakes : 0);
    if (pollOnly) {
        const rate = Math.round(wakes * 1000000 / elapsed);
        assert(rate >= 100 && rate <= 1100, `unexpected polling wake rate: ${rate}/s`);
        console.log(`PASS: quiet polling sample: ${rate} timer wakes/s, zero RX and NIC interrupts`);
    }
    const rtt = /192\.0\.2\.80: payload 1472 bytes, attempted 3 received 2 lost 1 ICMP errors 0\nRTT us: min (\d+) mean (\d+) p95 (\d+) max (\d+)\n/.exec(output);
    assert(rtt, "expected two MTU-sized replies and one controlled loss");
    const [min, mean, p95, max] = rtt.slice(1).map(Number);
    assert(min <= mean && mean <= max && p95 === max);
    const totals = output.slice(output.lastIndexOf("greenfield> nettraffic\n"));
    assert.match(totals, /^DHCPv4  [1-9]\d*  \d+  [1-9]\d*  \d+$/m);
    assert.match(totals, /^DNSv4  [1-9]\d*  \d+  [1-9]\d*  \d+$/m);
    if (!pollOnly) assert.match(output, /kernel: virtio-net modern PCI MMIO \+ MSI-X/);
    assert.match(output, /dhcp show\n(?:kernel: virtio-net modern PCI MMIO \+ MSI-X[^\n]*\n)?network: no active lease; run dhcp\nexit status 1\n/);
    assert.match(output, /netinfo\ndriver: virtio-net \(not active\)\nlink: unknown\nIPv4: not configured\n/);
    assert.match(output, /netinfo\ndriver: virtio-net\nlink: (?:up|unknown)\nIPv4: static\naddress: 10\.7\.0\.44\nnetmask: 255\.255\.255\.0\ngateway: 10\.7\.0\.1\nDNS: 10\.7\.0\.53\ninterrupts: \d+\n/);
    assert.match(output, new RegExp(`1af4:${pollOnly ? "1000" : "1041"} class=[\\da-f]{6} rev=[\\da-f]{2} driver=virtio-net`));
    const lease = "address 10.7.0.44 mask 255.255.255.0 gateway 10.7.0.1 dns 10.7.0.53";
    assert(output.includes(`dhcp\n${lease}\ngreenfield> dhcp renew\n${lease}\ngreenfield> dhcp show\n${lease}\n`));
    assert.match(output, /possible IPv4 address conflict; configuration unchanged/);
    assert(output.includes(`dhcp static 10.7.0.44 255.255.255.0 10.7.0.1 10.7.0.53\n${lease}\ngreenfield> dhcp show\n${lease}\n`));
    assert.match(output, /dig fixture\.test\.\nfixture\.test\. A 192\.0\.2\.80\n/);
    assert.match(output, /ping fixture\.test\nreply from 192\.0\.2\.80 seq=1 time=\d+ us\n/);
    assert.match(output, /traceroute fixture\.test 3\n1  10\.7\.0\.1  \d+ us\n2  192\.0\.2\.80  \d+ us\n/);
    assert.match(output, /netcat fixture\.test 9000 'hello world!'\necho: hello\n/);
    assert.match(output, /usage: curl .*IPv4 HTTP only.*\nexit status 2/);
    assert.match(output, /cat fetched\nfetched\ngreenfield> /);
    assert.match(output, /curl -I http:\/\/192\.0\.2\.80:9011\/\nHTTP\/1\.0 200 OK\nContent-Length: 8\n\ngreenfield> /);
    assert.match(output, /curl: HTTP status 404\nexit status 1/);
    assert(!output.includes("hidden\n"));
    assert.match(output, /short\nfatal: curl: incomplete HTTP response\nexit status 1/);
    assert.match(output, /curl: HTTP transfer encoding is not supported\nexit status 1/);
    assert.match(output, /close framed\ngreenfield> /);
    assert.match(output, /connected to 192\.0\.2\.80:9016 in \d+ us/);
    assert.equal(httpRequests, webReplies.length);
    assert.equal(tcpChecks, 1);
    assert(output.includes(`netcat 192.0.2.80 9001 ${fastText}\nfast recovery complete\n`));
    assert.match(output, /IPv4 lease expired; renew or reacquire it/);
    assert.equal(discovered, 1);
    assert.equal(requested, 1);
    assert.equal(renewed, 2);
    assert.equal(probeCount, 7);
    assert.equal(dnsQueries, 6);
    assert(Number.isFinite(dnsTcpMs) && dnsTcpMs < 500);
    console.log(`DNS truncated UDP reply to TCP completion: ${dnsTcpMs.toFixed(2)} ms`);
    assert.equal(echoCount, 1);
    assert(overlappedHold);
    assert.match(output, /netprobe: UDP queue isolated and drained in order/);
    console.log("PASS: Docs served TCP while dig waited and while the foreground UDP queue was full");
    assert(flows.every(flow => flow.completed && flow.shrunkAt > flow.firstOversize));
    assert.deepEqual(flows[0].data.subarray(flows[0].data.indexOf("\r\n\r\n") + 4),
                     flows[1].data.subarray(flows[1].data.indexOf("\r\n\r\n") + 4));
    console.log(`ICMP Echo reply: ${echoMs.toFixed(2)} ms`);
    console.log(`TCP path MTU adjustment: ${(flows[0].shrunkAt - flows[0].firstOversize).toFixed(2)} ms with ICMP, ` +
                `${(flows[1].shrunkAt - flows[1].firstOversize).toFixed(2)} ms without ICMP`);
    assert.equal(traces, 1);
    assert.equal(received, "hello world!");
    assert.equal(syns, 2);
    assert.equal(probes, 3);
    assert.equal(mssSegments, 1);
    assert(overlapInFlight, "guest sent another segment before the earlier one was acknowledged");
    assert(fastRecoveryMs >= 0);
    if (!allowTimeout) {
        assert(fastDuplicateAcks >= 3, "peer acknowledged at least three segments beyond the gap");
        assert(fastRecoveryMs < 150, `retransmission fell back to the timer (${fastRecoveryMs} ms)`);
        assert(Number.isFinite(replyCompleted));
        if (!compareAdverse) assert(replyCompleted < 150, "reordered data waited for retransmission");
        console.log(`TCP reordered reply after a bad checksum and older ACK: ${replyCompleted.toFixed(2)} ms`);
    }
    console.log(`TCP isolated loss recovery: ${fastRecoveryMs.toFixed(2)} ms (${fastDuplicateAcks} duplicate ACKs)`);
    console.log("PASS: DHCP, DNS, ICMP and TCP recovery over isolated QEMU Ethernet");
} finally {
    clearTimeout(backupResponse);
    clearTimeout(rebindTimer);
    if (guest.exitCode === null && guest.signalCode === null) guest.kill("SIGKILL");
    socket?.destroy();
    fixture.close();
    if (qtestDir) {
        await rm(qtestPath, { force: true });
        await rmdir(qtestDir);
    }
    process.stdout.write(output);
}

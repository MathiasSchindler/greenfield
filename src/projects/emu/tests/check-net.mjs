import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { createSocket } from 'node:dgram';
import { once } from 'node:events';

const [emu, image] = process.argv.slice(2);
const hostMac = Buffer.from([0x52, 0x54, 0, 0, 0, 1]);
const hostIp = Buffer.from([10, 0, 2, 2]), guestIp = Buffer.from([10, 0, 2, 15]);
const listen = async socket => { socket.bind(0, '127.0.0.1'); await once(socket, 'listening'); return socket.address().port; };
const peer = createSocket('udp4'), reservation = createSocket('udp4');
const peerPort = await listen(peer), guestPort = await listen(reservation);
reservation.close();
await once(reservation, 'close');
peer.connect(guestPort, '127.0.0.1');
await once(peer, 'connect');

function checksum(data, sum = 0) {
    for (let i = 0; i < data.length; i += 2) sum += (data[i] << 8) + (data[i + 1] ?? 0);
    while (sum > 0xffff) sum = (sum & 0xffff) + (sum >>> 16);
    return sum ^ 0xffff;
}

function arp() {
    const frame = Buffer.alloc(42);
    frame.fill(255, 0, 6);
    hostMac.copy(frame, 6);
    frame.writeUInt16BE(0x0806, 12);
    frame.writeUInt16BE(1, 14);
    frame.writeUInt16BE(0x0800, 16);
    frame[18] = 6; frame[19] = 4; frame[21] = 1;
    hostMac.copy(frame, 22);
    hostIp.copy(frame, 28);
    guestIp.copy(frame, 38);
    return frame;
}

const sequence = 0x12345678, sourcePort = 41629, targetPort = 18443;
let guestMac;
function tcp(flags, seq, ack, payload = Buffer.alloc(0)) {
    const frame = Buffer.alloc(54 + payload.length);
    guestMac.copy(frame);
    hostMac.copy(frame, 6);
    frame.writeUInt16BE(0x0800, 12);
    const ip = frame.subarray(14, 34), segment = frame.subarray(34);
    ip[0] = 0x45; ip[8] = 64; ip[9] = 6;
    ip.writeUInt16BE(20 + segment.length, 2);
    ip.writeUInt16BE(0x4000, 6);
    hostIp.copy(ip, 12); guestIp.copy(ip, 16);
    ip.writeUInt16BE(checksum(ip), 10);
    segment.writeUInt16BE(sourcePort, 0); segment.writeUInt16BE(targetPort, 2);
    segment.writeUInt32BE(seq, 4); segment.writeUInt32BE(ack, 8);
    segment[12] = 0x50; segment[13] = flags;
    segment.writeUInt16BE(65535, 14);
    payload.copy(segment, 20);
    const pseudo = Buffer.concat([hostIp, guestIp]);
    segment.writeUInt16BE(checksum(segment, (checksum(pseudo) ^ 0xffff) + 6 + segment.length), 16);
    return frame;
}

const guest = spawn(emu, [image, '--stdin', '--net-local', String(guestPort), '--net-peer', String(peerPort),
    '--max-steps', '1500000000']);
const done = once(guest, 'close');
const timer = setTimeout(() => guest.kill('SIGKILL'), 16000);
let output = '', diagnostics = '', stage = 0, inputError;
peer.on('error', error => { inputError = error; guest.kill(); });
guest.stdin.on('error', error => { inputError = error; });
guest.stderr.setEncoding('utf8').on('data', chunk => { diagnostics += chunk; });
guest.stdout.setEncoding('utf8').on('data', chunk => {
    output += chunk.replaceAll('\r', '');
    if (stage === 0 && output.includes('greenfield> ')) {
        stage = 1;
        guest.stdin.write('netprobe\n');
    }
    if (stage === 1 && output.includes('netprobe: ready\n')) {
        stage = 2;
        peer.send(arp());
    }
    if (stage === 5 && /netprobe: HTTP response sent\n[\s\S]*greenfield> $/.test(output)) {
        stage = 6;
        guest.stdin.end('exit\n');
    }
});

peer.on('message', frame => {
    if (stage === 2 && frame.length >= 42 && frame.readUInt16BE(12) === 0x0806 && frame.readUInt16BE(20) === 2 &&
        frame.subarray(28, 32).equals(guestIp) && frame.subarray(38, 42).equals(hostIp)) {
        guestMac = frame.subarray(6, 12);
        stage = 3;
        peer.send(tcp(2, sequence, 0));
    } else if (stage === 3 && frame.length >= 54 && frame.readUInt16BE(12) === 0x0800 &&
        frame[47] === 0x12 && frame.readUInt32BE(42) === sequence + 1) {
        stage = 4;
        peer.send(tcp(0x18, sequence + 1, (frame.readUInt32BE(38) + 1) >>> 0, Buffer.from('GET /health HTTP/1.1\r\n\r\n')));
    } else if (stage === 4 && frame.length >= 54 && frame.subarray(54).includes('HTTP/1.1 200 OK') &&
        frame.subarray(54).includes('greenfield guest\n')) {
        stage = 5;
        if (/netprobe: HTTP response sent\n[\s\S]*greenfield> $/.test(output)) {
            stage = 6;
            guest.stdin.end('exit\n');
        }
    }
});

try {
    const [status, signal] = await done;
    const detail = `stage ${stage}\n${output}${diagnostics}`;
    assert.ifError(inputError);
    assert.equal(signal, null, detail);
    assert.equal(status, 0, detail);
    assert.equal(stage, 6, detail);
    assert.match(diagnostics, /^net sent=3 received=3$/m);
    console.log('PASS: Greenfield guest discovered PCI virtio-net and answered ARP and HTTP over loopback Ethernet');
} finally {
    clearTimeout(timer);
    peer.close();
}

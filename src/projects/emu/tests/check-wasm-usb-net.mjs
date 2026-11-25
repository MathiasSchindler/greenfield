import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { createEmulator, state } from '../wasm/host.mjs';
import { usbTransfer } from '../wasm/usb-realtek.mjs';
import { checksum, ethernetFrame, ipv4Packet, tcpSegment } from '../../kernel/tests/network-wire.mjs';

const [wasm, image] = await Promise.all(['build/wasm64/emu/emu.wasm',
    'build/kernel/x86_64/emu-rtl8153-net/kernel.bin'].map(path => readFile(path)));
const mac = Buffer.from([2, 1, 2, 3, 4, 5]), peer = Buffer.from([2, 5, 4, 3, 2, 1]);
const host = Buffer.from([192, 0, 2, 2]), lease = Buffer.from([192, 0, 2, 8]);
const broadcast = Buffer.alloc(6, 255), broadcastIp = Buffer.alloc(4, 255);
const clientPort = 49152, idlePort = 49153, httpPort = 8080;
const SYN = 2, ACK = 16, FIN = 1, PSH = 8;
const requestParts = ['GET / HTTP/1.1\r\nHost: ', '192.0.2.8\r\nConnection: close\r\n', '\r\n'];
let guestSeq, clientSeq = 123456, httpResponse = '', httpArp = false, httpClosed = false, startedHttp = false;
let idleConnected = false;
const descriptors = new Map([
    [0x100, Buffer.from('1201000300000009da0b5381003001020602', 'hex')],
    [0x200, Buffer.from('09023900010100a0200904000003ffff0000070581020004000630030000000705020200040006300300000007058303020008063000000200', 'hex')],
]);
const registers = [Buffer.alloc(65536), Buffer.alloc(65536)];
registers[1].set(mac, 0xc000);
registers[1].writeUInt16LE(0x5c20, 0xe612);
for (const offset of [0xe004, 0xe84f, 0xe908]) registers[1][offset] = 2;
const received = bytes => ({ status: 'ok', data: new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength) });
let waiting = null, offer = 0, ack = 0, arp = 0, echoes = 0;
const queue = [];
function enqueue(frame) {
    frame = frame.subarray(4); // network-wire returns a QEMU length prefix.
    const length = Math.max(frame.length, 60) + 4;
    const record = Buffer.alloc((24 + length + 7) & ~7);
    record.writeUInt32LE(length);
    frame.copy(record, 24);
    queue.push(record);
    sendPending();
}
function sendPending() {
    if (!waiting || !queue.length) return;
    waiting(received(queue.shift()));
    waiting = null;
}

function clientPacket(port, seq, ack, flags, data) {
    const source = host.readUInt32BE(), dest = lease.readUInt32BE();
    enqueue(ethernetFrame(mac, peer, 0x800, ipv4Packet(source, dest, 6,
        tcpSegment(source, dest, port, httpPort, seq, ack, flags, 4096, data, 1460))));
}

function httpPacket(flags, text = '') {
    const data = Buffer.from(text);
    clientPacket(clientPort, clientSeq, guestSeq ?? 0, flags, data);
    clientSeq += data.length + Number(!!(flags & (SYN | FIN)));
}

function answer(frame) {
    const type = frame.readUInt16BE(12);
    if (type === 0x806) {
        if (frame.readUInt16BE(20) === 2) {
            assert(frame.subarray(28, 32).equals(lease));
            assert(frame.subarray(38, 42).equals(host));
            httpArp = true;
            clientPacket(idlePort, 234567, 0, SYN, Buffer.alloc(0));
            httpPacket(SYN);
            return;
        }
        if (!frame.subarray(38, 42).equals(host)) return; // Ignore the client's own address probe.
        const reply = Buffer.from(frame.subarray(14, 42));
        reply.writeUInt16BE(2, 6);
        peer.copy(reply, 8);
        host.copy(reply, 14);
        mac.copy(reply, 18);
        frame.copy(reply, 24, 28, 32);
        arp++;
        enqueue(ethernetFrame(mac, peer, type, reply));
        return;
    }
    assert.equal(type, 0x800);
    if (frame[23] === 17) {
        const request = frame.subarray(42);
        assert.deepEqual([...request.subarray(240, 242)], [53, 1]);
        const msg = request[242];
        assert([1, 3].includes(msg));
        if (msg === 1) offer++; else ack++;
        const dhcp = Buffer.alloc(300);
        dhcp.set([2, 1, 6]);
        request.copy(dhcp, 4, 4, 8);
        lease.copy(dhcp, 16);
        mac.copy(dhcp, 28);
        dhcp.writeUInt32BE(0x63825363, 236);
        dhcp.set([53, 1, msg === 1 ? 2 : 5, 54, 4, ...host, 1, 4, 255, 255, 255, 0,
            3, 4, ...host, 6, 4, ...host, 51, 4, 0, 0, 14, 16, 255], 240);
        const udp = Buffer.alloc(8 + dhcp.length);
        udp.writeUInt16BE(67); udp.writeUInt16BE(68, 2); udp.writeUInt16BE(udp.length, 4);
        dhcp.copy(udp, 8);
        enqueue(ethernetFrame(broadcast, peer, type, ipv4Packet(host.readUInt32BE(), broadcastIp.readUInt32BE(), 17, udp)));
    } else if (frame[23] === 6) {
        const tcp = frame.subarray(34, 14 + frame.readUInt16BE(16));
        assert.equal(tcp.readUInt16BE(0), httpPort);
        const flags = tcp[13], seq = tcp.readUInt32BE(4);
        if (tcp.readUInt16BE(2) === idlePort) {
            assert.equal(flags & (SYN | ACK), SYN | ACK);
            clientPacket(idlePort, 234568, (seq + 1) >>> 0, ACK, Buffer.alloc(0));
            idleConnected = true;
            return;
        }
        assert.equal(tcp.readUInt16BE(2), clientPort);
        if ((flags & (SYN | ACK)) === (SYN | ACK)) {
            assert.equal(tcp.readUInt32BE(8), clientSeq);
            guestSeq = (seq + 1) >>> 0;
            httpPacket(ACK);
            for (const part of requestParts) httpPacket(PSH | ACK, part);
            return;
        }
        const data = tcp.subarray((tcp[12] >> 4) * 4);
        if (data.length || (flags & FIN)) {
            assert.equal(seq, guestSeq);
            httpResponse += data.toString();
            guestSeq = (guestSeq + data.length + Number(!!(flags & FIN))) >>> 0;
            if (flags & FIN) httpClosed = true;
            // A browser can acknowledge the server FIN without immediately sending its own.
            httpPacket(ACK);
        }
    } else {
        assert.equal(frame[23], 1);
        const reply = Buffer.from(frame.subarray(34, 14 + frame.readUInt16BE(16)));
        assert.equal(reply[0], 8);
        reply[0] = 0;
        reply.writeUInt16BE(0, 2);
        reply.writeUInt16BE(checksum(reply), 2);
        echoes++;
        enqueue(ethernetFrame(mac, peer, type, ipv4Packet(host.readUInt32BE(), lease.readUInt32BE(), 1, reply)));
    }
}

const adapter = {
    bulkIn: 1, bulkOut: 2,
    device: {
        async controlTransferIn(setup, size) {
            if (setup.requestType === 'standard') return received(descriptors.get(setup.value).subarray(0, size));
            const reg = registers[setup.index >> 8];
            return received(reg.subarray(setup.value, setup.value + size));
        },
        async controlTransferOut(setup, data) {
            const reg = registers[setup.index >> 8];
            for (let i = 0; i < 4; i++) if (setup.index & (1 << i)) reg[setup.value + i] = data[i];
            if (setup.value === 0xe810) reg[0xe813] &= ~0x10;
            return { status: 'ok', bytesWritten: data.length };
        },
        async transferOut(endpoint, data) {
            assert.equal(endpoint, 2);
            assert.equal(registers[1][0xe813] & 12, 12);
            answer(Buffer.from(data.subarray(8)));
            return { status: 'ok', bytesWritten: data.length };
        },
        async transferIn(endpoint) {
            assert.equal(endpoint, 1);
            assert.equal(waiting, null);
            return new Promise(resolve => { waiting = resolve; sendPending(); });
        },
    },
};
const guest = await createEmulator(wasm, image, 3);
let serial = '', pending, backgroundError;
async function untilStop() {
    for (let i = 0; i < 5000; i++) {
        if (backgroundError) throw backgroundError;
        let step;
        try { step = guest.step(); }
        catch (error) { throw new Error(`${error.message}\n${serial}${error.output ?? ''}`, { cause: error }); }
        serial += step.output;
        if (!startedHttp && serial.includes('httpcheck: listening on port 8080 for one request')) {
            startedHttp = true;
            const request = Buffer.from([0, 1, 8, 0, 6, 4, 0, 1,
                ...peer, ...host, ...Buffer.alloc(6), ...lease]);
            enqueue(ethernetFrame(broadcast, peer, 0x806, request));
        }
        if (step.status === state.usb) {
            const request = guest.usbRequest();
            const transfer = usbTransfer(adapter, request).then(completion => guest.usbComplete({ ...completion, lane: request.lane }));
            if (request.lane) pending = transfer.catch(error => { backgroundError = error; });
            else await transfer;
            await Promise.resolve();
        } else if (step.status === state.idle) {
            await new Promise(resolve => setImmediate(resolve));
        } else if (step.status !== state.more) return step.status;
    }
    assert.fail(serial);
}
assert.equal(await untilStop(), state.input);
assert.match(serial, /USB RTL8153 ready; run dhcp/);
guest.send('dhcp\n');
assert.equal(await untilStop(), state.input);
assert.match(serial, /address 192\.0\.2\.8 mask 255\.255\.255\.0 gateway 192\.0\.2\.2/);
guest.send('ping 192.0.2.2\n');
assert.equal(await untilStop(), state.input);
assert.match(serial, /reply from 192\.0\.2\.2 seq=1/);
assert.deepEqual([offer, ack, arp, echoes], [1, 1, 1, 1]);
guest.send('httpcheck\n');
assert.equal(await untilStop(), state.input);
assert.match(serial, /httpcheck: response sent/);
assert(httpArp && httpClosed && idleConnected, 'expected an acknowledged HTTP close alongside an idle connection');
assert.doesNotMatch(serial, /fatal: httpcheck|exit status 1/);
assert.equal(httpResponse, 'HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n' +
    'Content-Length: 17\r\nConnection: close\r\n\r\ngreenfield guest\n');
if (backgroundError) throw backgroundError;
assert(pending, 'expected a persistent bulk IN');
guest.send('exit\n');
assert.equal(await untilStop(), state.exit);
assert.match(serial, /all allocated pages reclaimed/);
console.log('PASS: RTL8153 guest DHCP and ping, and inbound ARP/TCP/HTTP from a simulated LAN client');

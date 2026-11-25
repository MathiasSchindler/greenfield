import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { createEmulator, state } from '../wasm/host.mjs';
import { usbTransfer } from '../wasm/usb-realtek.mjs';

const [wasmPath = 'build/wasm64/emu/emu.wasm',
    imagePath = 'build/kernel/x86_64/emu-rtl8152/kernel.bin'] = process.argv.slice(2);
const [wasm, image] = await Promise.all([readFile(wasmPath), readFile(imagePath)]);
const descriptors = new Map([
    [0x100, Buffer.from('1201100200000040da0b5281002001020302', 'hex')],
    [0x200, Buffer.from('09022700010100a0320904000003ffff0000070581020002000705020200020007058303020008', 'hex')],
]);
const mac = [2, 1, 2, 3, 4, 5], peer = [2, 5, 4, 3, 2, 1];
const registers = [new Uint8Array(65536), new Uint8Array(65536)];
const reply = new Uint8Array(88);
let sent = 0, got = 0, xidReads = 0, wrongPeer = false;
const received = bytes => ({ status: 'ok', data: new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength) });
registers[1].set(mac, 0xc000);
registers[1].set([0x10, 0x4c], 0xe612);
registers[1][0xe84f] = registers[1][0xe908] = 2;

const adapter = {
    bulkIn: 1, bulkOut: 2,
    device: {
        async controlTransferIn(setup, size) {
            if (setup.requestType === 'standard') {
                assert.equal(setup.request, 6);
                return received(descriptors.get(setup.value).subarray(0, size));
            }
            assert.equal(setup.request, 5);
            assert((setup.index & 255) === 0 || (setup.index === 0x133 || setup.index === 0x1cc) &&
                setup.value >= 0xb000 && setup.value < 0xc000);
            if (setup.index === 0x100 && setup.value === 0xe610) xidReads++;
            return received(registers[setup.index >> 8].subarray(setup.value, setup.value + size));
        },
        async controlTransferOut(setup, data) {
            assert.equal(setup.request, 5);
            const reg = registers[setup.index >> 8];
            const lanes = setup.index & 15;
            assert.equal((setup.index >> 4) & 15, lanes);
            for (let i = 0; i < 4; i++) if (lanes & (1 << i)) reg[setup.value + i] = data[i];
            if (setup.value === 0xe810) reg[0xe813] &= ~0x10;
            return { status: 'ok', bytesWritten: data.length };
        },
        async transferOut(endpoint, data) {
            assert.equal(endpoint, 2);
            assert.equal(registers[1][0xe813] & 12, 12);
            assert.equal(data.length, 68);
            assert.deepEqual([...data.slice(0, 8)], [60, 0, 0, 192, 0, 0, 0, 0]);
            const frame = data.slice(8);
            assert.deepEqual([...frame.slice(0, 12)], [...Array(6).fill(255), ...mac]);
            assert.deepEqual([...frame.slice(12, 22)], [8, 6, 0, 1, 8, 0, 6, 4, 0, 1]);
            assert.deepEqual([...frame.slice(28, 32)], [192, 0, 2, 1]);
            assert.deepEqual([...frame.slice(38, 42)], [192, 0, 2, 2]);
            const response = frame.slice();
            response.set([...mac, ...peer]);
            response[21] = 2;
            response.set([...peer, 192, 0, 2, 2, ...mac, 192, 0, 2, 1], 22);
            reply[0] = 64;
            reply.set(response, 24);
            sent++;
            return { status: 'ok', bytesWritten: data.length };
        },
        async transferIn(endpoint, length) {
            assert.equal(endpoint, 1);
            assert.equal(length, 16384);
            assert.equal(sent, 1);
            got++;
            if (wrongPeer) {
                if (got > 1) return { status: 'stall' };
                const unrelated = reply.slice();
                unrelated[24 + 31] = 3; // Sender IPv4 is 192.0.2.3, not the cable peer.
                return received(unrelated);
            }
            return received(reply);
        },
    },
};

assert.deepEqual(await usbTransfer(adapter, { kind: 2, input: true, endpoint: 6, size: 10 }), { result: 1, size: 0 });
let guest = await createEmulator(wasm, image, true);
let serial = '';
async function untilStop() {
    for (let i = 0; i < 350; i++) {
        const step = guest.step();
        serial += step.output;
        if (step.status === state.usb) guest.usbComplete(await usbTransfer(adapter, guest.usbRequest()));
        else if (step.status !== state.more) return step.status;
    }
    assert.fail(serial);
}
assert.equal(await untilStop(), state.input);
assert.match(serial, /USB Realtek 0bda:8152 XID=0x4c10/i);
assert.match(serial, /matched ARP reply from 192\.0\.2\.2/);
assert.match(serial, /greenfield> $/);
assert.deepEqual([xidReads > 0, sent, got, registers[1][0xe813] & 12], [true, 1, 1, 0]);
guest.send('exit\n');
assert.equal(await untilStop(), state.exit);

wrongPeer = true;
sent = got = xidReads = 0;
serial = '';
guest = await createEmulator(wasm, image, true);
assert.equal(await untilStop(), state.input);
assert.doesNotMatch(serial, /matched ARP reply/);
assert.match(serial, /Realtek bulk RX failed/);
assert.deepEqual([sent, got, registers[1][0xe813] & 12], [1, 2, 0]);
console.log('PASS: guest enumeration, RTL8152 ARP exchange, wrong-peer rejection and cleanup after a USB stall');

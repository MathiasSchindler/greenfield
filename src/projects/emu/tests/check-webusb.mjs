import assert from 'node:assert/strict';
import { probeRealtek } from '../wasm/usb-probe.mjs';

function adapter({ productId = 0x8152, configuration = 0, bytes = 4, rejectClaim = false } = {}) {
    const calls = [];
    const descriptor = {
        configurationValue: 1,
        interfaces: [{ interfaceNumber: 0, alternate: {
            alternateSetting: 0, interfaceClass: 255, interfaceSubclass: 255,
            endpoints: [{ type: 'bulk', direction: 'in', endpointNumber: 1 },
                { type: 'bulk', direction: 'out', endpointNumber: 2 }],
        } }],
    };
    const device = {
        vendorId: 0x0bda, productId,
        configuration: configuration ? { ...descriptor, configurationValue: configuration } : null,
        async open() { calls.push('open'); },
        async selectConfiguration(value) {
            calls.push(['configuration', value]);
            this.configuration = descriptor;
        },
        async claimInterface(number) {
            calls.push(['claim', number]);
            if (rejectClaim) throw new Error('Interface busy');
        },
        async controlTransferIn(setup, length) {
            calls.push(['read', setup, length]);
            return { status: 'ok', data: new DataView(Uint8Array.of(0, 0, 0x1f, 0x4c).buffer, 0, bytes) };
        },
        async close() { calls.push('close'); },
    };
    return { calls, usb: { async requestDevice({ filters }) {
        assert.deepEqual(filters, [{ vendorId: 0x0bda, productId: 0x8152 }, { vendorId: 0x0bda, productId: 0x8153 }]);
        return device;
    } } };
}

const rtl8152 = adapter();
assert.deepEqual(await probeRealtek(rtl8152.usb), { model: 'RTL8152', xid: 0x4c10, bulkIn: 1, bulkOut: 2 });
assert.deepEqual(rtl8152.calls, ['open', ['configuration', 1], ['claim', 0], ['read', {
    requestType: 'vendor', recipient: 'device', request: 5, value: 0xe610, index: 0x100,
}, 4], 'close']);

const rtl8153 = adapter({ productId: 0x8153, configuration: 1 });
assert.equal((await probeRealtek(rtl8153.usb)).model, 'RTL8153');
assert.equal(rtl8153.calls.some(call => call[0] === 'configuration'), false);

for (const [options, expected] of [[{ configuration: 2 }, /vendor configuration 1/],
    [{ rejectClaim: true }, /Interface busy/], [{ bytes: 2 }, /2\/4 bytes/]]) {
    const fake = adapter(options);
    await assert.rejects(probeRealtek(fake.usb), expected);
    assert.equal(fake.calls.at(-1), 'close');
}
console.log('PASS: Realtek WebUSB selection, vendor interface, XID read, and handle cleanup');

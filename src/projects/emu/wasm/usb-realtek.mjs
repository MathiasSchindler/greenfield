export async function usbTransfer(adapter, request) {
    if (request.lane === 1) return transfer(adapter, request);
    let timer;
    try {
        return await Promise.race([
            transfer(adapter, request),
            new Promise((_, reject) => {
                timer = setTimeout(() => reject(new Error('WebUSB transfer timed out')), 4000);
            }),
        ]);
    } finally { clearTimeout(timer); }
}

async function transfer({ device, bulkIn, bulkOut }, request) {
    const { kind, input, endpoint, size, setup, data } = request;
    if (!Number.isInteger(size) || size < 0 || size > 16384 ||
        (!input && data?.byteLength !== size)) throw new Error('Invalid guest USB transfer');
    let response;
    if (kind === 1) {
        const type = Number(setup & 255n), code = Number(setup >> 8n & 255n);
        const value = Number(setup >> 16n & 65535n), index = Number(setup >> 32n & 65535n);
        if (input !== !!(type & 128) || size !== Number(setup >> 48n)) throw new Error('Invalid guest USB setup');
        if (type === 0 && code === 9 && value === 1 && !index && !size)
            return { result: 0, size: 0 }; // The host has already selected configuration 1.
        if (type === 0x80 && code === 6 && [0x100, 0x200].includes(value) && !index && size <= 512) {
            response = await device.controlTransferIn({ requestType: 'standard', recipient: 'device',
                request: code, value, index }, size);
        } else if ((type === 0xc0 || type === 0x40) && code === 5 && (value & 3) === 0 &&
                   (index & ~0x1ff) === 0 && (size === 4 || (input && size === 8))) {
            const packet = { requestType: 'vendor', recipient: 'device', request: code, value, index };
            response = input ? await device.controlTransferIn(packet, size)
                : await device.controlTransferOut(packet, data);
        } else {
            return { result: 1, size: 0 };
        }
    } else if (kind === 2 && size && endpoint === (input ? bulkIn : bulkOut)) {
        response = input ? await device.transferIn(endpoint, size) : await device.transferOut(endpoint, data);
    } else {
        return { result: 1, size: 0 };
    }
    if (response.status !== 'ok') return { result: response.status === 'stall' ? 1 : 2, size: 0 };
    if (!input) return { result: 0, size: response.bytesWritten };
    const bytes = new Uint8Array(response.data.buffer, response.data.byteOffset, response.data.byteLength);
    return { result: 0, size: bytes.byteLength, data: bytes.slice() };
}

const vendorId = 0x0bda;
const products = new Map([[0x8152, 'RTL8152'], [0x8153, 'RTL8153']]);

export async function openRealtek(usb, targetProduct) {
    const device = await usb.requestDevice({
        filters: (targetProduct ? [targetProduct] : [...products.keys()]).map(productId => ({ vendorId, productId })),
    });
    const model = products.get(device.productId);
    if (device.vendorId !== vendorId || !model || (targetProduct && device.productId !== targetProduct))
        throw new Error('Unsupported Realtek USB device');

    await device.open();
    try {
        if (!device.configuration) await device.selectConfiguration(1);
        if (device.configuration?.configurationValue !== 1)
            throw new Error('The adapter is not in Realtek vendor configuration 1');
        const iface = device.configuration.interfaces.find(entry => entry.interfaceNumber === 0);
        const alt = iface?.alternate;
        if (!alt || alt.alternateSetting !== 0 || alt.interfaceClass !== 0xff || alt.interfaceSubclass !== 0xff)
            throw new Error('The adapter does not expose Realtek vendor interface 0');
        const bulkIn = alt.endpoints.find(ep => ep.type === 'bulk' && ep.direction === 'in');
        const bulkOut = alt.endpoints.find(ep => ep.type === 'bulk' && ep.direction === 'out');
        if (!bulkIn || !bulkOut) throw new Error('The vendor interface is missing bulk IN or OUT');

        await device.claimInterface(iface.interfaceNumber);
        return { device, model, bulkIn: bulkIn.endpointNumber, bulkOut: bulkOut.endpointNumber,
            superspeed: bulkIn.packetSize === 1024 };
    } catch (error) {
        await device.close();
        throw error;
    }
}

export async function probeRealtek(usb) {
    const { device, model, bulkIn, bulkOut } = await openRealtek(usb);
    try {
        // RTL815x PLA register read, aligned to the 32-bit block that contains TCR1.
        const result = await device.controlTransferIn({
            requestType: 'vendor', recipient: 'device', request: 5, value: 0xe610, index: 0x100,
        }, 4);
        if (result.status !== 'ok' || result.data?.byteLength !== 4)
            throw new Error(`Realtek silicon ID read failed (${result.status}, ${result.data?.byteLength ?? 0}/4 bytes)`);
        return { model, xid: result.data.getUint16(2, true) & 0x7cf0, bulkIn, bulkOut };
    } finally {
        await device.close();
    }
}

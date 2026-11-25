import { createEmulator, state } from './host.mjs';

let machine;
let slices;
let pendingOutput = '';

function runSlice() {
    try {
        if (!slices--) throw new Error('Guest exceeded 12 million steps without pausing');
        const { status, output } = machine.step();
        pendingOutput += output;
        if (status === state.more) {
            if (pendingOutput.length >= 1024) flush();
            setTimeout(runSlice, 0);
        } else if (status === state.usb) {
            flush();
            postMessage({ usbRequest: machine.usbRequest() });
        } else if (status === state.input) flush('Waiting for guest input.', true);
        else flush('Guest exited cleanly.', false, true);
    } catch (error) {
        flush(error.message, false, true);
    }
}

function flush(status, input = false, finished = false) {
    postMessage({ output: pendingOutput, status, input, finished });
    pendingOutput = '';
}

self.onmessage = async ({ data }) => {
    try {
        if (data.boot) {
            if (data.image && data.image.size > 8 * 1024 * 1024) throw new Error('Guest image exceeds 8 MiB');
            const root = new URL('../../../../', import.meta.url);
            const response = await fetch(new URL('build/wasm64/emu/emu.wasm', root));
            if (!response.ok) throw new Error(`Could not load emu.wasm (HTTP ${response.status})`);
            const wasm = await response.arrayBuffer();
            if (!WebAssembly.validate(wasm)) throw new Error('This browser cannot load the Memory64 module');
            let image = data.image;
            if (!image) {
                const path = data.usb ? 'build/kernel/x86_64/emu-rtl8152/kernel.bin' : 'build/kernel/x86_64/kernel.bin';
                image = await fetch(new URL(path, root));
                if (!image.ok)
                    throw new Error(`Could not load ${path} (HTTP ${image.status}). Build the ${data.usb ? 'KERNEL_EMU_RTL8152=1' : 'Multiboot'} image or choose a custom image.`);
            }
            machine = await createEmulator(wasm, new Uint8Array(await image.arrayBuffer()), data.usb);
        } else if (data.usbComplete) {
            machine.usbComplete(data.usbComplete);
            runSlice();
            return;
        } else {
            machine.send(data.text);
        }
    } catch (error) {
        const recoverable = !data.boot && !data.usbComplete;
        flush(error.message, recoverable, !recoverable);
        return;
    }
    slices = 240;
    runSlice();
};

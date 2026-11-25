import { createEmulator, state } from './host.mjs';

let machine;
let slices;
let pendingOutput = '';
let timer;
let network;
let deadline;
let idleSince;

function schedule(delay = 0) {
    if (timer !== undefined) return;
    timer = setTimeout(() => { timer = undefined; runSlice(); }, delay);
}

function runSlice() {
    try {
        if (network && performance.now() >= deadline) throw new Error('Guest command or boot exceeded 30 seconds');
        if (!slices--) throw new Error('Guest exceeded its instruction budget without pausing');
        const now = performance.now();
        const elapsed = idleSince === undefined ? 0 : Math.min(0xffffffff, Math.floor((now - idleSince) * 1e6));
        idleSince = undefined;
        const { status, output, idleNs } = machine.step(50000, elapsed);
        pendingOutput += output;
        if (status === state.more) {
            if (pendingOutput.length >= 1024) flush();
            schedule();
        } else if (status === state.idle) {
            if (pendingOutput) flush();
            slices = network ? 2000 : 240;
            if (network) deadline = performance.now() + 30000;
            idleSince = performance.now();
            schedule(Math.ceil(idleNs / 1e6));
        } else if (status === state.usb) {
            flush();
            const request = machine.usbRequest();
            postMessage({ usbRequest: request });
            if (request.lane) schedule();
        } else if (status === state.input) flush('Waiting for guest input.', true);
        else flush('Guest exited cleanly.', false, true);
    } catch (error) {
        pendingOutput += error.output ?? '';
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
            network = data.usb >= 2;
            if (data.image && data.image.size > 8 * 1024 * 1024) throw new Error('Guest image exceeds 8 MiB');
            const root = new URL('../../../../', import.meta.url);
            const response = await fetch(new URL('build/wasm64/emu/emu.wasm', root));
            if (!response.ok) throw new Error(`Could not load emu.wasm (HTTP ${response.status})`);
            const wasm = await response.arrayBuffer();
            if (!WebAssembly.validate(wasm)) throw new Error('This browser cannot load the Memory64 module');
            let image = data.image;
            if (!image) {
                const profile = network ? 'emu-rtl8153-net/' : data.usb ? 'emu-rtl8152/' : '';
                const path = `build/kernel/x86_64/${profile}kernel.bin`;
                image = await fetch(new URL(path, root));
                if (!image.ok)
                    throw new Error(`Could not load ${path} (HTTP ${image.status}). Build the requested Multiboot image.`);
            }
            machine = await createEmulator(wasm, new Uint8Array(await image.arrayBuffer()), data.usb);
        } else if (data.usbComplete) {
            machine.usbComplete(data.usbComplete);
            if (!data.usbComplete.lane) {
                if (network) slices = 2000;
                schedule();
            } else if (idleSince !== undefined) {
                clearTimeout(timer);
                timer = undefined;
                schedule();
            }
            return;
        } else {
            machine.send(data.text);
        }
    } catch (error) {
        const recoverable = !data.boot && !data.usbComplete;
        flush(error.message, recoverable, !recoverable);
        return;
    }
    slices = network ? 2000 : 240;
    deadline = performance.now() + 30000;
    runSlice();
};

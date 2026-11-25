import { openRealtek, probeRealtek } from './usb-probe.mjs';
import { usbTransfer } from './usb-realtek.mjs';

const image = document.querySelector('#image');
const selectedImage = document.querySelector('#selected-image');
const resetImage = document.querySelector('#reset-image');
const boot = document.querySelector('#boot');
const status = document.querySelector('#status');
const terminal = document.querySelector('#terminal');
const serial = document.querySelector('#serial');
const command = document.querySelector('#command');
let worker;
let attached;

async function releaseUsb() {
    const usb = attached;
    if (!usb) return;
    attached = null;
    try { await usb.device.close(); }
    catch (error) { usbStatus.textContent = `Could not close the USB adapter: ${error.message}`; }
    finally { setUsbButtons(false); }
}

function enableInput(enabled) {
    command.disabled = !enabled;
    command.hidden = !enabled;
    if (enabled) command.focus();
}

function updateImage() {
    const file = image.files[0];
    selectedImage.textContent = file ? `Image: ${file.name}` : 'Image: kernel.bin (default)';
    resetImage.hidden = !file;
}

image.addEventListener('change', updateImage);
resetImage.addEventListener('click', () => {
    image.value = '';
    updateImage();
    boot.focus();
});
updateImage();

terminal.closest('.console').addEventListener('click', event => {
    if (command.disabled || event.target === command) return;
    const selection = document.getSelection();
    if (selection && !selection.isCollapsed &&
        (terminal.contains(selection.anchorNode) || terminal.contains(selection.focusNode))) return;
    command.focus();
});

boot.addEventListener('click', () => {
    void releaseUsb();
    startBoot();
});

function startBoot(usb) {
    worker?.terminate();
    serial.textContent = '';
    command.value = '';
    status.textContent = 'Booting…';
    enableInput(false);
    const url = new URL('./worker.mjs', import.meta.url);
    let active;
    try {
        active = new Worker(url, { type: 'module' });
    } catch (error) {
        worker = undefined;
        status.textContent = `Could not start the emulator worker: ${error.message}`;
        if (usb) void releaseUsb();
        return;
    }
    worker = active;
    active.onmessage = async ({ data }) => {
        if (worker !== active) return;
        if (data.usbRequest) {
            let completion;
            try {
                if (!usb || attached !== usb) throw new Error('No RTL8152 is attached');
                completion = await usbTransfer(usb, data.usbRequest);
            } catch (error) {
                if (worker !== active) return;
                usbStatus.textContent = `USB transfer failed: ${error.message}`;
                void releaseUsb();
                completion = { result: 2, size: 0 };
            }
            if (worker === active) active.postMessage({ usbComplete: { ...completion, lane: data.usbRequest.lane } });
            return;
        }
        if (data.output) serial.append(document.createTextNode(data.output));
        if (data.status) status.textContent = data.status;
        if (data.input) enableInput(true);
        if (usb && (data.finished || (data.input && usb.model === 'RTL8152'))) void releaseUsb();
        terminal.scrollTop = terminal.scrollHeight;
    };
    active.onerror = async event => {
        if (worker !== active) return;
        active.terminate();
        enableInput(false);
        if (usb) void releaseUsb();
        if (event.message) {
            status.textContent = `Emulator worker failed: ${event.message}`;
            return;
        }
        let detail = 'Could not load the emulator worker or its modules. Check the browser console for details.';
        try {
            const response = await fetch(url, { cache: 'no-store' });
            if (!response.ok) detail = `Could not load worker.mjs (HTTP ${response.status}). Serve the repository root and try again.`;
        } catch {
            detail = `Cannot reach ${url.origin}. Restart the local HTTP server and try again.`;
        }
        if (worker === active) status.textContent = detail;
    };
    const usbMode = !usb ? 0 : usb.model === 'RTL8152' ? 1 : usb.superspeed ? 3 : 2;
    active.postMessage({ boot: true, image: usb ? undefined : image.files[0], usb: usbMode });
}

command.addEventListener('keydown', event => {
    if (event.key !== 'Enter' || event.isComposing || command.disabled) return;
    event.preventDefault();
    const text = `${command.value}\n`;
    if (new TextEncoder().encode(text).length > 1024) {
        status.textContent = 'Guest command is too long (1023 UTF-8 bytes maximum).';
        return;
    }
    command.value = '';
    enableInput(false);
    worker.postMessage({ text });
});

const probeButton = document.querySelector('#probe-usb');
const bootUsb = document.querySelector('#boot-usb');
const bootUsbNet = document.querySelector('#boot-usb-net');
const usbStatus = document.querySelector('#usb-status');

function setUsbButtons(busy) {
    probeButton.disabled = bootUsb.disabled = bootUsbNet.disabled = busy || !navigator.usb;
}

if (!navigator.usb) {
    setUsbButtons(false);
    usbStatus.textContent = 'WebUSB is unavailable. Use a supported browser on localhost or HTTPS.';
}
probeButton.addEventListener('click', async () => {
    setUsbButtons(true);
    usbStatus.textContent = 'Select the Realtek USB adapter to check.';
    try {
        const { model, xid, bulkIn, bulkOut } = await probeRealtek(navigator.usb);
        usbStatus.textContent = `${model}: XID 0x${xid.toString(16).padStart(4, '0')}, bulk IN ${bulkIn}, bulk OUT ${bulkOut}. Probe passed; USB handle closed.`;
    } catch (error) {
        usbStatus.textContent = `${error.name === 'NotFoundError' ? 'No Realtek adapter selected or available' : 'WebUSB check failed'}: ${error.message}`;
    } finally {
        setUsbButtons(false);
    }
});

async function attach(product) {
    setUsbButtons(true);
    usbStatus.textContent = `Select the RTL${product.toString(16)} for Greenfield.`;
    try {
        attached = await openRealtek(navigator.usb, product);
        usbStatus.textContent = `${attached.model} attached (USB ${attached.superspeed ? 'SuperSpeed' : 'High Speed'}). See the serial output for the result.`;
        startBoot(attached);
    } catch (error) {
        usbStatus.textContent = `Could not attach adapter: ${error.message}`;
        setUsbButtons(false);
    }
}
bootUsb.addEventListener('click', () => attach(0x8152));
bootUsbNet.addEventListener('click', () => attach(0x8153));

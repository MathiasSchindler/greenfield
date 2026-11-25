const image = document.querySelector('#image');
const selectedImage = document.querySelector('#selected-image');
const resetImage = document.querySelector('#reset-image');
const boot = document.querySelector('#boot');
const status = document.querySelector('#status');
const terminal = document.querySelector('#terminal');
const serial = document.querySelector('#serial');
const command = document.querySelector('#command');
let worker;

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

boot.addEventListener('click', () => {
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
        return;
    }
    worker = active;
    active.onmessage = ({ data }) => {
        if (worker !== active) return;
        if (data.output) serial.append(document.createTextNode(data.output));
        if (data.status) status.textContent = data.status;
        if (data.input) enableInput(true);
        terminal.scrollTop = terminal.scrollHeight;
    };
    active.onerror = async event => {
        if (worker !== active) return;
        active.terminate();
        enableInput(false);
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
    active.postMessage({ boot: true, image: image.files[0] });
});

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

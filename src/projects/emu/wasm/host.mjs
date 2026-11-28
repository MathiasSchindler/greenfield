export const state = Object.freeze({ more: 0, input: 1, exit: 2, error: 3, usb: 4, idle: 5 });
const decoder = new TextDecoder();
const encoder = new TextEncoder();

export async function createEmulator(wasm, image, usb = false) {
    let output = '';
    let diagnostic = '';
    const serialDecoder = new TextDecoder();
    const { instance } = await WebAssembly.instantiate(wasm, {
        host: {
            output(offset, size) { output += serialDecoder.decode(view(offset, size), { stream: true }); },
            report(offset, size) { diagnostic = decoder.decode(view(offset, size)); },
            random(offset, size) {
                if (!globalThis.crypto?.getRandomValues) return -1;
                globalThis.crypto.getRandomValues(view(offset, size));
                return 0;
            },
        },
    });
    const core = instance.exports;
    function view(offset, size) { return new Uint8Array(core.memory.buffer, offset, size); }
    if (!image.byteLength || image.byteLength > core.image_capacity()) throw new Error('Unsupported guest image size');
    view(core.image_offset(), image.byteLength).set(image);
    if (!core.boot(image.byteLength, Number(usb))) throw new Error(diagnostic);
    let status = state.more;

    return {
        step(budget = 50000, idleNs = 0xffffffff) {
            if (status !== state.more && status !== state.idle) throw new Error('Guest is not running');
            try { status = core.step(budget, idleNs); }
            catch (err) {
                if (!diagnostic) throw err;
                throw new Error(diagnostic, { cause: err });
            }
            if (status === state.error) throw Object.assign(new Error(diagnostic), { output });
            if (status === state.exit) output += serialDecoder.decode();
            const result = { status, output, retired: core.retired(),
                idleNs: status === state.idle ? core.idle_delay_ns() : 0 };
            output = '';
            return result;
        },
        send(text) {
            if (status !== state.input) throw new Error('Guest is not waiting for serial input');
            const bytes = encoder.encode(text);
            if (!bytes.length || bytes.length > core.input_capacity()) throw new Error('Serial input must be 1–1024 bytes');
            view(core.input_offset(), bytes.length).set(bytes);
            if (!core.serial_input(bytes.length)) throw new Error('Guest rejected serial input');
            status = state.more;
        },
        usbRequest() {
            if (status !== state.usb) throw new Error('Guest has no pending USB transfer');
            const lane = core.usb_lane();
            const pipe = core.usb_pipe(lane), size = core.usb_size(lane), input = !!(pipe & 0x80);
            if (!core.usb_posted(lane)) throw new Error('Invalid virtual xHCI transfer state');
            if (lane) status = state.more;
            return { lane, kind: core.usb_kind(lane), setup: core.usb_setup(lane), endpoint: pipe & 15, size, input,
                data: input ? null : view(core.usb_buffer(lane), size).slice() };
        },
        usbComplete({ lane = 0, result, size, data }) {
            if (!Number.isInteger(lane) || lane < 0 || lane > 2 || (!lane && status !== state.usb) ||
                !Number.isInteger(size) || size < 0 || size > core.usb_size(lane) ||
                ((core.usb_pipe(lane) & 0x80) ? (data?.byteLength ?? 0) !== size : !!data))
                throw new Error('Invalid USB completion');
            if (data) view(core.usb_buffer(lane), size).set(data);
            if (!core.usb_complete(lane, result, size)) throw new Error('Virtual xHCI rejected the USB completion');
            if (!lane) status = state.more;
        },
    };
}

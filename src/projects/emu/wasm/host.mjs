export const state = Object.freeze({ more: 0, input: 1, exit: 2, error: 3 });
const decoder = new TextDecoder();
const encoder = new TextEncoder();

export async function createEmulator(wasm, image) {
    let output = '';
    let diagnostic = '';
    const serialDecoder = new TextDecoder();
    const { instance } = await WebAssembly.instantiate(wasm, {
        host: {
            output(offset, size) { output += serialDecoder.decode(view(offset, size), { stream: true }); },
            report(offset, size) { diagnostic = decoder.decode(view(offset, size)); },
        },
    });
    const core = instance.exports;
    function view(offset, size) { return new Uint8Array(core.memory.buffer, offset, size); }
    if (!image.byteLength || image.byteLength > core.image_capacity()) throw new Error('Unsupported guest image size');
    view(core.image_offset(), image.byteLength).set(image);
    if (!core.boot(image.byteLength)) throw new Error(diagnostic);
    let status = state.more;

    return {
        step(budget = 50000) {
            if (status !== state.more) throw new Error('Guest is not running');
            try { status = core.step(budget); }
            catch (err) {
                if (!diagnostic) throw err;
                throw new Error(diagnostic, { cause: err });
            }
            if (status === state.error) throw new Error(diagnostic);
            if (status === state.exit) output += serialDecoder.decode();
            const result = { status, output, retired: core.retired() };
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
    };
}

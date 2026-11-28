import { execFileSync } from 'node:child_process';
import { mkdirSync, readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import assert from 'node:assert/strict';

const root = fileURLToPath(new URL('../../../', import.meta.url));
const out = 'build/wasm64/emu/emu.wasm';
const clang = process.env.WASM_CC || 'clang';
const sources = ['wasm', 'wasm_wide', 'x86', 'x86_crypto', 'pc', 'multiboot', 'disk', 'net', 'usb_xhci'];
mkdirSync(new URL('../../../build/wasm64/emu/', import.meta.url), { recursive: true });

execFileSync(clang, [
    '--target=wasm64-unknown-unknown', '-std=c11', '-O2', '-ffreestanding', '-fno-builtin',
    '-nostdlib', '-Wall', '-Wextra', '-Werror', '-Wconversion', '-Wshadow', '-Wstrict-prototypes',
    '-Isrc/shared', '-Wl,-mwasm64,--no-entry,--export-memory', '-o', out,
    ...sources.map(name => `src/projects/emu/${name}.c`),
], { cwd: root, stdio: 'inherit', timeout: 120000 });

const module = new WebAssembly.Module(readFileSync(new URL(`../../../${out}`, import.meta.url)));
assert.deepEqual(WebAssembly.Module.imports(module).map(({ module, name, kind }) => `${module}.${name}:${kind}`).sort(),
    ['host.output:function', 'host.random:function', 'host.report:function']);
console.log(`Built ${out} (wasm64, no libc or WASI imports)`);

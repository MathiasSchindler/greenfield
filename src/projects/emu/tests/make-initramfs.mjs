import { readFileSync, writeFileSync } from 'node:fs';

const [executable, path] = process.argv.slice(2);
const chunks = [];
const pad = size => Buffer.alloc((4 - size % 4) % 4);
let ino = 1;

function entry(name, mode, data = Buffer.alloc(0), major = 0, minor = 0) {
    const fields = [ino++, mode, 0, 0, 1, 0, data.length, 0, 0, major, minor, name.length + 1, 0];
    const header = Buffer.from(`070701${fields.map(n => n.toString(16).padStart(8, '0')).join('')}${name}\0`);
    chunks.push(header, pad(header.length), data, pad(data.length));
}

entry('dev', 0o040755);
entry('dev/console', 0o020600, undefined, 5, 1);
entry('dev/null', 0o020666, undefined, 1, 3);
entry('init', 0o100755, readFileSync(executable));
entry('TRAILER!!!', 0);
writeFileSync(path, Buffer.concat(chunks));

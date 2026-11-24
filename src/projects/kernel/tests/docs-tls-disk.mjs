import { open, writeFile } from "node:fs/promises";

const [chain, key, disk] = process.argv.slice(2);
if (!chain || !key || !disk || process.argv.length !== 5) {
    throw new Error("usage: node docs-tls-disk.mjs CHAIN.der KEY.der PRIVATE.raw");
}

async function credential(path, limit) {
    const file = await open(path, "r");
    try {
        const info = await file.stat();
        if (!info.isFile() || !info.size || info.size > limit)
            throw new Error(`expected a nonempty DER file of at most ${limit} bytes: ${path}`);
        const bytes = Buffer.alloc(info.size);
        for (let at = 0; at < bytes.length;) {
            const { bytesRead } = await file.read(bytes, at, bytes.length - at, at);
            if (!bytesRead) throw new Error(`credential file was truncated: ${path}`);
            at += bytesRead;
        }
        return bytes;
    } finally { await file.close(); }
}

const cert = await credential(chain, 12288), secret = await credential(key, 4096);
const bytes = Buffer.alloc(Math.ceil((16 + cert.length + secret.length) / 512) * 512);
try {
    bytes.write("GFDOCST1");
    bytes.writeUInt32LE(cert.length, 8);
    bytes.writeUInt32LE(secret.length, 12);
    cert.copy(bytes, 16);
    secret.copy(bytes, 16 + cert.length);
    await writeFile(disk, bytes, { flag: "wx", mode: 0o600 });
} finally {
    secret.fill(0);
    bytes.fill(0);
}

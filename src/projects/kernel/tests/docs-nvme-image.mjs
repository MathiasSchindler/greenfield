import { createHash } from "node:crypto";
import { open } from "node:fs/promises";
import { resolve } from "node:path";
import { fileURLToPath } from "node:url";

export const page = 4096, bank = 16 * 1024 * 1024 + page;

export function journalImage() {
    const image = Buffer.alloc(page + 2 * bank);
    image.write("GFDOCSJ1");
    const header = image.subarray(page, 2 * page);
    header.write("GFBANK01");
    header.writeBigUInt64LE(1n, 8);
    createHash("sha256").update(header.subarray(0, 24)).digest().copy(header, 24);
    return image;
}

if (process.argv[1] && resolve(process.argv[1]) === fileURLToPath(import.meta.url)) {
    if (process.argv.length !== 3) throw new Error("usage: node docs-nvme-image.mjs NEW_RAW_IMAGE");
    const file = await open(process.argv[2], "wx", 0o600);
    try {
        await file.writeFile(journalImage());
        await file.sync();
    } finally { await file.close(); }
}

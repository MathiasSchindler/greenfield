import { execFile } from "node:child_process";
import { constants } from "node:fs";
import { copyFile, mkdtemp, rename, rm, stat, truncate } from "node:fs/promises";
import { dirname, join, resolve } from "node:path";
import { promisify } from "node:util";

const [snapshot, disk] = process.argv.slice(2);
if (!snapshot || !disk || resolve(snapshot) === resolve(disk))
    throw new Error("usage: node gnd-disk.mjs SNAPSHOT.gnd DISK.raw");
const input = resolve(snapshot), target = resolve(disk);
const source = await stat(input);
if (!source.isFile() || source.size < 128) throw new Error("invalid GND snapshot file");
const stage = await mkdtemp(join(dirname(target), ".gnd-disk-"));
const temp = join(stage, "snapshot.raw");
try {
    // Darwin's cp uses clonefile even when Node's clone hint falls back to copying.
    if (process.platform === "darwin") await promisify(execFile)("/bin/cp", ["-c", input, temp]);
    else await copyFile(input, temp, constants.COPYFILE_EXCL | constants.COPYFILE_FICLONE);
    const { size } = await stat(temp);
    if (size % 512) await truncate(temp, Math.ceil(size / 512) * 512);
    await rename(temp, target);
} finally {
    await rm(stage, { recursive: true, force: true });
}

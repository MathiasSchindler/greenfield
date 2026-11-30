import assert from "node:assert/strict";
import { execFileSync, spawn } from "node:child_process";
import { once } from "node:events";
import { mkdtemp, readFile, rm, rmdir, stat } from "node:fs/promises";
import { get } from "node:http";
import { createConnection, createServer } from "node:net";
import { join } from "node:path";
import { setTimeout as delay } from "node:timers/promises";

const [timeout, seconds, cpus, threads, fault, ...qemu] = process.argv.slice(2);
const duration = Number(seconds);
assert(Number.isInteger(duration) && duration > 0 && duration <= 600);
const trace = process.env.KERNEL_BOOT_TRACE === "1";
const overlap = process.env.KERNEL_FAST_BOOT === "1" && Number(cpus) > 1;
const isolated = process.env.KERNEL_UEFI_AMDVI === "1";
const benchProfile = fault === "0" && !isolated ? process.env.DOCS_BENCH_PROFILE : "";
const bootDhcp = !isolated && process.env.KERNEL_UEFI_RTL8168_NET === "1" && !benchProfile;
const noDhcp = process.env.KERNEL_BOOT_DHCP_NO_SERVER === "1";
const smep = process.env.KERNEL_CHECK_SMEP === "1";
if (smep) {
    const cpu = qemu.indexOf("-cpu");
    assert(cpu >= 0);
    qemu[cpu + 1] += ",+smep";
}
const hub = fault === "0" ? process.env.KERNEL_UEFI_USB_HUB ?? "" : "";
const iommu = fault === "0" ? process.env.KERNEL_UEFI_XHCI_AMDVI ?? (isolated ? "isolated" : "") : "";
const dmar = fault === "0" && process.env.KERNEL_UEFI_DMAR === "1";
assert(!dmar || !iommu, "Intel DMAR and AMD-Vi fixtures are mutually exclusive");
assert(["", "active", "inactive", "isolated"].includes(iommu));
assert(["", "1", "empty", "split"].includes(hub), "expected KERNEL_UEFI_USB_HUB=1, empty or split");
if (hub === "1" || hub === "split") {
    const keyboard = qemu.indexOf("usb-kbd,bus=xhci.0,port=2");
    assert(keyboard > 0, "USB hub check needs the default UEFI USB keyboard fixture");
    const keyboardPath = hub === "split" ? "second.0,port=2.2.3" : "xhci.0,port=2.2.3";
    qemu.splice(keyboard - 1, 2,
        "-device", "usb-hub,bus=xhci.0,port=2,ports=3,port-power=on",
        "-device", "usb-mouse,bus=xhci.0,port=2.1,usb_version=1");
    if (hub === "split") qemu.push(
        "-device", "qemu-xhci,id=unused,msi=on,msix=off",
        "-device", "qemu-xhci,id=second,msi=on,msix=off",
        "-device", "usb-hub,bus=second.0,port=2,ports=3");
    qemu.push("-device", `usb-hub,bus=${hub === "split" ? "second.0" : "xhci.0"},port=2.2,ports=3`,
        "-device", `usb-kbd,bus=${keyboardPath},usb_version=1`);
} else if (hub === "empty") {
    const keyboard = qemu.indexOf("usb-kbd,bus=xhci.0,port=2");
    assert(keyboard > 0, "USB hub check needs the default UEFI USB keyboard fixture");
    qemu.splice(keyboard - 1, 2,
        "-device", "usb-hub,bus=xhci.0,port=2,ports=3",
        "-device", "usb-kbd,bus=xhci.0,port=3");
}
const dir = await mkdtemp("/tmp/greenfield-uefi-");
const monitor = join(dir, "qmp"), image = join(dir, "screen.ppm"), qtest = join(dir, "qtest");
const deadline = AbortSignal.timeout(duration * 1000);
const downstream = fault !== "0" ? [] : [
    ...(hub === "1" || hub === "split" ? [] : ["-device", "usb-mouse,bus=xhci.0,port=1"]),
    "-device", "pcie-root-port,id=inventory-net,chassis=1,slot=1", "-device", "e1000e,bus=inventory-net",
    "-device", "pcie-root-port,id=inventory-disk,chassis=2,slot=2",
    "-blockdev", "driver=null-co,node-name=inventory-media,read-only=on",
    "-device", "nvme,bus=inventory-disk,drive=inventory-media,serial=inventory",
];
if (iommu) downstream.push("-device", iommu === "isolated" ? "amd-iommu,dma-remap=on,intremap=off" : "amd-iommu");
if (dmar) downstream.push("-device", "intel-iommu,intremap=on");
if (iommu === "isolated") downstream.push("-trace", "enable=amdvi_page_fault");
if (bootDhcp) downstream.push("-netdev", `user,id=dhcp,restrict=on${noDhcp ? ",ipv4=off" : ""}`,
    "-device", "virtio-net-pci,netdev=dhcp,disable-legacy=on,mq=on,vectors=6");
let benchPort;
if (benchProfile) {
    const listener = createServer().listen(0, "127.0.0.1");
    await once(listener, "listening");
    benchPort = listener.address().port;
    await new Promise(resolve => listener.close(resolve));
    downstream.push("-netdev", "user,id=bench,restrict=on,net=10.203.17.0/24,host=10.203.17.1," +
        `dhcpstart=10.203.17.2,hostfwd=tcp:127.0.0.1:${benchPort}-10.203.17.2:18445`,
        "-device", "virtio-net-pci,netdev=bench,disable-legacy=on,mq=on,vectors=6");
}
if (["active", "isolated"].includes(iommu))
    downstream.push("-qtest", `unix:${qtest},server=on,wait=off`, "-qtest-log", "/dev/null");
if (iommu === "active") downstream.push("-S");
const guest = spawn(timeout, [seconds, ...qemu, ...downstream, "-qmp", `unix:${monitor},server=on,wait=off`],
    { stdio: ["pipe", "pipe", iommu === "isolated" ? "pipe" : "inherit"] });
guest.stdin.on("error", () => {});
const exited = once(guest, "close");
exited.catch(() => {});
let output = "", dmaTrace = "", qmp;
guest.stdout.setEncoding("utf8").on("data", chunk => output += chunk.replaceAll("\r", ""));
guest.stderr?.setEncoding("utf8").on("data", chunk => dmaTrace += chunk);

async function waitFor(text) {
    while (!output.includes(text)) {
        if (guest.exitCode !== null || guest.signalCode !== null) throw new Error("UEFI guest exited early");
        await delay(20, undefined, { signal: deadline });
    }
}

async function connect(path) {
    while (!await stat(path).catch(error => {
        if (error.code === "ENOENT") return false;
        throw error;
    })) {
        if (guest.exitCode !== null) throw new Error("UEFI guest exited before creating a test socket");
        await delay(20, undefined, { signal: deadline });
    }
    const socket = createConnection(path);
    await once(socket, "connect", { signal: deadline });
    socket.on("error", () => {});
    return socket;
}

async function qtestCall(socket, op, ...args) {
    const reply = once(socket, "data", { signal: deadline });
    socket.write(`${op} ${args.map(value => `0x${value.toString(16)}`).join(" ")}\n`);
    const result = /^(?:OK)(?: (0x[\da-f]+))?$/.exec((await reply)[0].toString().trim());
    assert(result, `qtest ${op} failed`);
    return result[1] && BigInt(result[1]);
}

const requesterId = ([, bus, slot, fn]) => BigInt(`0x${bus}`) * 256n + BigInt(`0x${slot}`) * 8n + BigInt(fn);

async function checkDeniedDma(command, controller, inventory, key, shell) {
    const symbols = execFileSync("llvm-nm", [process.env.KERNEL_TEST_ELF], { encoding: "utf8", timeout: 5000 });
    const symbol = name => {
        const address = new RegExp(`^([\\da-f]+) [bB] ${name}$`, "m").exec(symbols);
        assert(address, `missing DMA fixture symbol ${name}`);
        return BigInt(`0x${address[1]}`);
    };
    const target = symbol("__rtl_tx_start");
    const id = requesterId(controller);
    const ecam = /PCI ECAM base=(0x[\da-f]+)/.exec(output);
    const pciConfig = device => BigInt(ecam[1]) + requesterId(device) * 4096n;
    const cfg = pciConfig(controller);
    const socket = await connect(qtest);
    const read = (size, addr) => qtestCall(socket, `read${size}`, addr);
    const write = (size, addr, value) => qtestCall(socket, `write${size}`, addr, value);
    try {
        await command("stop");
        const iommu = inventory.find(device => device[4] === "1022" && device[6].startsWith("0806"));
        const unclaimed = inventory.find(device => device[6] === "010802" && device[8] === "unclaimed");
        assert(iommu && unclaimed, "expected AMD-Vi and an unclaimed NVMe requester");
        const iommuCfg = pciConfig(iommu);
        let cap = await read("b", iommuCfg + 0x34n), iommuBar = 0n;
        const caps = new Set();
        while (cap >= 0x40n && cap <= 0xf4n && cap % 4n === 0n && !caps.has(cap)) {
            caps.add(cap);
            const header = await read("w", iommuCfg + cap);
            if ((header & 255n) === 0x0fn) {
                iommuBar = ((await read("l", iommuCfg + cap + 8n)) << 32n) |
                    ((await read("l", iommuCfg + cap + 4n)) & ~0x3fffn);
                break;
            }
            cap = header >> 8n;
        }
        assert(iommuBar, "missing AMD-Vi PCI capability");
        const pageMask = 0x000ffffffffff000n;
        const dte = (await read("q", iommuBar) & pageMask) + requesterId(unclaimed) * 32n;
        const entry = await read("q", dte);
        assert.equal(entry & 0x0e03n, 0x0403n, "unclaimed requester must use a valid translation");
        const root = entry & pageMask;
        assert(root, "unclaimed requester needs an empty page-table root");
        assert.equal(await read("q", root + target / (2n * 1024n * 1024n) * 8n), 0n);
        console.log("PASS: an unclaimed PCI requester has a blocking AMD-Vi page table");
        const barLo = await read("l", cfg + 0x10n);
        assert.equal(barLo & 7n, 4n);
        const bar = (await read("l", cfg + 0x14n)) << 32n | barLo & ~15n;
        const intr = bar + (await read("l", bar + 0x18n)) + 0x20n;
        const table = (await read("l", intr + 0x14n)) << 32n | (await read("l", intr + 0x10n));
        assert(table && table % 64n === 0n, "invalid xHCI event ring segment table");
        assert(!output.includes("AMD-Vi event type="), "unexpected fault before the denial fixture");
        const guard = [0x1122334455667788n, 0x8877665544332211n];
        await write("q", target, guard[0]);
        await write("q", target + 8n, guard[1]);
        // Redirect the emulated xHCI event ring to a page that belongs to the RTL domain.
        await write("q", table, target);
        await write("l", intr + 0x18n, target);
        await write("l", intr + 0x14n, table >> 32n);
        await command("cont");
        await key("a");
        assert.deepEqual([await read("q", target), await read("q", target + 8n)], guard,
            "xHCI modified a page outside its DMA domain");
        await shell("dmesg");
        // QEMU 10.2 can zero the fault address in its event record; the trace has the actual IOVA.
        assert.match(dmaTrace, new RegExp(`amdvi_page_fault:?.* address 0x${target.toString(16)}\\b`));
        assert.match(output, new RegExp(`AMD-Vi event type=0x2 requester=0x${id.toString(16).padStart(4, "0")} ` +
            `address=0x(?:0{16}|${target.toString(16).padStart(16, "0")})\\n`));
        console.log("PASS: AMD-Vi blocked an xHCI DMA write to an unmapped RTL buffer");
    } finally { socket.destroy(); }
}

function controller(socket) {
    let remaining = "", next = 0;
    const calls = new Map();
    socket.setEncoding("utf8").on("data", chunk => {
        remaining += chunk;
        for (let at; (at = remaining.indexOf("\n")) >= 0;) {
            const line = remaining.slice(0, at);
            remaining = remaining.slice(at + 1);
            const message = JSON.parse(line);
            calls.get(message.id)?.(message);
        }
    });
    return async (execute, args) => {
        const id = ++next;
        let reply;
        try {
            calls.set(id, message => { reply = message; });
            socket.write(JSON.stringify({ execute, arguments: args, id }) + "\n");
            while (!reply) await delay(10, undefined, { signal: deadline });
        } finally {
            calls.delete(id);
        }
        assert(!reply.error, reply.error?.desc);
        return reply.return;
    };
}

async function checkConsoleLine(command, text, columns, atTop = false) {
    await command("screendump", { filename: image });
    const bytes = await readFile(image);
    const header = /^P6\s+(\d+)\s+(\d+)\s+255\n/.exec(bytes.subarray(0, 64).toString("ascii"));
    assert(header, "expected a QEMU PPM screen capture");
    const width = Number(header[1]), height = Number(header[2]);
    const start = output.indexOf("kernel: UEFI GOP console\n");
    const line = output.indexOf(`\n${text}`, start) + 1;
    assert(start >= 0 && line > start, text);
    const rows = Math.floor(height / 12), chars = Math.floor(width / 8);
    const row = atTop ? 0 : Math.min(rows - 1, output.slice(start, line).split("\n").slice(0, -1)
        .reduce((n, value) => n + Math.max(1, Math.ceil(value.length / chars)), 0));
    assert(width >= columns * 8 && height >= (row + 1) * 12 &&
           bytes.length === header[0].length + width * height * 3);
    const isInk = (x, y) => {
        const at = header[0].length + (y * width + x) * 3;
        return bytes[at] === 238 && bytes[at + 1] === 238 && bytes[at + 2] === 238;
    };
    let ink = 0, paper = 0;
    for (let y = row * 12; y < (row + 1) * 12; y++)
        for (let x = 0; x < columns * 8; x++) {
            const at = header[0].length + (y * width + x) * 3;
            if (isInk(x, y)) ink++;
            if (bytes[at] === 24 && bytes[at + 1] === 24 && bytes[at + 2] === 24) paper++;
        }
    assert(ink > columns * 6 && paper > columns * 40, `${text} was not drawn to GOP`);
    if (atTop) {
        for (let y = 12; y < rows * 12; y++) {
            const startRow = header[0].length + y * width * 3;
            const contents = bytes.subarray(startRow, startRow + chars * 8 * 3);
            assert(!contents.some(byte => byte !== 24), "clear left pixels from earlier output");
        }
    }
    return column => Array.from({ length: 12 }, (_, y) =>
        Array.from({ length: 8 }, (_, x) => isInk(column * 8 + x, row * 12 + y)));
}

async function checkShell(command) {
    if (smep) {
        const registers = await command("human-monitor-command", { "command-line": "info registers -a" });
        const cr4 = [...registers.matchAll(/\bCR4=([0-9a-f]+)/gi)];
        assert.equal(cr4.length, Number(cpus));
        assert(cr4.every(([, value]) => Number.parseInt(value, 16) & (1 << 20)), "SMEP on every CPU");
        console.log(`PASS: SMEP enabled on all ${cpus} CPUs`);
    }
    const count = Number(cpus).toString(16).padStart(8, "0");
    const acpi = new RegExp(`kernel: ACPI MADT CPUs=0x${count} IOAPICs=0x0*[1-9a-f][0-9a-f]*; MCFG validated`);
    assert.match(output, acpi);
    assert.match(output, /kernel: PCI ECAM base=0x[0-9a-f]{16} buses=00-ff\n/);
    const bootInventory = [...output.matchAll(/^kernel: PCI ([\da-f]{2}:.+)$/gm)].map(match => match[1]);
    const verifyInventory = async pci => {
        const inventory = [...pci.matchAll(/^([\da-f]{2}):([\da-f]{2})\.([0-7]) ([\da-f]{4}):([\da-f]{4}) class=([\da-f]{6}) rev=([\da-f]{2}) driver=([\w-]+)$/gm)];
        assert.equal(inventory.length, pci.split("\n").length);
        const bdf = (bus, slot, fn) => `${bus}:${slot}.${fn}`;
        const fromGuest = new Map(inventory.map(([, bus, slot, fn, vendor, device, cls]) => [
            bdf(parseInt(bus, 16), parseInt(slot, 16), Number(fn)),
            [parseInt(vendor, 16), parseInt(device, 16), parseInt(cls, 16) >> 8],
        ]));
        const fromQemu = new Map();
        function collect(devices) {
            for (const dev of devices) {
                fromQemu.set(bdf(dev.bus, dev.slot, dev.function), [dev.id.vendor, dev.id.device, dev.class_info.class]);
                if (dev.pci_bridge?.devices) collect(dev.pci_bridge.devices);
            }
        }
        for (const bus of await command("query-pci")) collect(bus.devices);
        assert.equal(fromGuest.size, inventory.length, "duplicate PCI function");
        assert.deepEqual(fromGuest, fromQemu);
        assert(inventory.some(([, bus, , , vendor, , cls]) => bus !== "00" && vendor === "8086" && cls === "020000"),
            "expected the test NIC behind a PCI bridge");
        assert(inventory.some(([, bus, , , , , cls]) => bus !== "00" && cls === "010802"),
            "expected the test NVMe controller behind a PCI bridge");
        assert.deepEqual(bootInventory, trace ? inventory.map(match => match[0].split(" driver=")[0]) : []);
        assert.match(pci, / 1b36:000d class=0c0330 rev=[0-9a-f]{2} driver=xhci$/m);
        return inventory;
    };
    const ram = /kernel: UEFI RAM eligible ([1-9]\d*) MiB \((\d+) MiB above 4 GiB\)\n/.exec(output);
    assert(ram && Number(ram[2]) <= Number(ram[1]));
    if (qemu[qemu.indexOf("-m") + 1] === "7G") {
        assert(Number(ram[1]) > 6500 && Number(ram[2]) > 3000);
    }
    assert.match(output, /kernel: UEFI RAM bounds \[0x[\da-f]{16},0x[\da-f]{16}\)\n/);
    assert.match(output, /kernel: ACPI IVRS (?:not found|checksum valid; DMA remapping not configured)\n/);
    if (dmar) assert.match(output, /^kernel: ACPI DMAR remapping units=0x01; interrupt remapping advertised; VT-d not configured$/m);
    if (iommu === "inactive") {
        assert.match(output, /ACPI IVRS checksum valid/);
        assert.match(output, /experimental xHCI DMA preflight passed/);
    }
    if (iommu === "isolated")
        assert.match(output, /^kernel: AMD-Vi isolates xHCI; unclaimed DMA denied$/m);
    assert.match(output, /kernel: USB HID boot keyboard ready\n/);
    if (qemu.includes("qemu-xhci,id=xhci,msi=on,msix=on")) assert.match(output, /kernel: xHCI MSI-X enabled\n/);
    if (qemu.includes("qemu-xhci,id=xhci,msi=on,msix=off")) assert.match(output, /kernel: xHCI MSI enabled\n/);
    assert.equal(output.match(/^kernel: probing USB keyboard$/gm)?.length, 1);
    if (Number(cpus) > 1) {
        const usbReady = output.indexOf("kernel: USB HID boot keyboard ready\n");
        const smpReady = output.indexOf(`kernel: SMP verified ${cpus} CPUs\n`);
        assert(smpReady >= 0);
        assert.equal(usbReady < smpReady, overlap, "unexpected USB/SMP initialization order");
    }
    assert.match(output, /kernel: TSC calibrated to [1-9]\d* kHz using PIT\n/);
    assert.match(output, /kernel: x2?APIC active; legacy PIC masked\nkernel: (?:calibrated local APIC one-shot|local APIC TSC-deadline) timer ready\n/);
    const features = qemu[qemu.indexOf("-cpu") + 1].split(",");
    if (features.includes("+smap")) assert.match(output, /kernel: SMAP self-test passed: blocked an unguarded user read\n/);
    if (features.includes("+x2apic")) assert.match(output, /kernel: x2APIC active/);
    const protectedBits = [["smep", 20], ["smap", 21], ["umip", 11]].reduce((mask, [feature, bit]) =>
        features.includes("+" + feature) ? mask | 1 << bit : mask, 0);
    const registers = await command("human-monitor-command", { "command-line": "info registers -a" });
    const cr4 = [...registers.matchAll(/\bCR4=([0-9a-f]+)/gi)].map(match => parseInt(match[1], 16));
    assert.equal(cr4.length, Number(cpus));
    for (const flags of cr4) assert.equal(flags & protectedBits, protectedBits);
    await checkConsoleLine(command, "greenfield> ", 10);

    const key = async (...codes) => {
        await command("send-key", {
            keys: codes.map(data => ({ type: "qcode", data })), "hold-time": 30
        });
        await delay(65, undefined, { signal: deadline });
    };
    // No serial input until this command has woken the guest and executed.
    await delay(100, undefined, { signal: deadline });
    for (const code of ["e", "c", "tab"]) await key(code);
    await key("shift", "u");
    for (const code of ["s", "x", "backspace", "b", "ret"]) await key(code);
    await waitFor("Usb\ngreenfield> ");

    for (const code of ["up", "left", "backspace"]) await key(code);
    await key("shift", "e");
    for (const code of ["end", "ret"]) await key(code);
    await waitFor("\nUEb\ngreenfield> ");

    const long = "abcdefghijklmnopqrstuvwxyz0123456789";
    for (const code of ["e", "c", "h", "o", "spc", ...long, "ret"]) await key(code);
    await waitFor(`greenfield> echo ${long}\n${long}\ngreenfield> `);

    guest.stdin.write("echo SERIAL\n");
    await waitFor("greenfield> echo SERIAL\nSERIAL\ngreenfield> ");
    const mixed = "GgPpYy";
    guest.stdin.write(`echo ${mixed}\n`);
    await waitFor(`\n${mixed}\ngreenfield> `);
    const glyph = await checkConsoleLine(command, mixed, mixed.length);
    for (let column = 0; column < mixed.length; column += 2) {
        const upper = glyph(column), lower = glyph(column + 1);
        assert(!upper.slice(9).flat().some(Boolean) && lower.slice(9).flat().some(Boolean),
            `expected ${mixed[column + 1]} to descend below ${mixed[column]}'s baseline`);
    }
    const waitAfter = async (start, text) => {
        while (!output.slice(start).includes(text)) {
            if (guest.exitCode !== null || guest.signalCode !== null) throw new Error("UEFI guest exited early");
            await delay(20, undefined, { signal: deadline });
        }
    };
    const shell = async line => {
        const start = output.length;
        guest.stdin.write(line + "\n");
        await waitAfter(start, "\ngreenfield> ");
        return output.slice(start).split("\n").slice(1, -1).join("\n");
    };
    const inventory = await verifyInventory(await shell("lspci"));
    assert.equal(await shell("rtl8168"), "rtl8168: no Realtek 10ec:8168 Ethernet controller found\nexit status 1");
    const controllers = inventory.filter(match => match[4] === "1b36" && match[5] === "000d");
    assert.deepEqual(controllers.map(match => match[8]),
        hub === "split" ? ["xhci", "unclaimed", "xhci"] : ["xhci"]);
    const prefix = (controller, route) => `xHCI ${controller[1]}:${controller[2]}.${controller[3]} -> Root port ${route}`;
    const nested = hub === "1" || hub === "split";
    const route = nested ? "6 -> hub port 2 -> hub port 3" : hub === "empty" ? "7" : "6";
    const [keyboard, mouse, baseline] = (await shell("lsusb")).split("\n");
    assert(keyboard.startsWith(`${prefix(controllers.at(-1), route)} -> boot keyboard: `));
    assert.match(keyboard, /ID 0627:0001 interface=03:01:01 \((?:12|480) Mb\/s\) \(configured devices only\)$/);
    assert(mouse.startsWith(`${prefix(controllers[0], nested ? "6 -> hub port 1" : "5")} -> boot mouse: `));
    assert.match(mouse, /interface=03:01:02 /);
    assert.equal(baseline, "Mouse reports: 0; dx=0; dy=0; buttons=0");
    await command("input-send-event", { events: [
        { type: "rel", data: { axis: "x", value: 7 } },
        { type: "rel", data: { axis: "y", value: -4 } },
        { type: "btn", data: { down: true, button: "left" } },
    ] });
    await delay(100, undefined, { signal: deadline });
    assert.match(await shell("lsusb"), /Mouse reports: [1-9]\d*; dx=7; dy=-4; buttons=1$/);
    await command("input-send-event", { events: [{ type: "btn", data: { down: false, button: "left" } }] });
    await delay(100, undefined, { signal: deadline });
    assert.match(await shell("lsusb"), /Mouse reports: [1-9]\d*; dx=7; dy=-4; buttons=0$/);
    console.log("PASS: USB boot keyboard and mouse reports on the expected controller and hub ports");
    const log = await shell("dmesg");
    assert.match(log, /^\[\d+\.\d{3} ms\] kernel: UEFI GOP console$/m);
    assert.match(log, /^\[\d+\.\d{3} ms\] kernel: USB HID boot keyboard ready$/m);
    const kernelBooted = /^\[(\d+\.\d{3}) ms\] kernel: x86-64 booted$/m.exec(log);
    const prompt = /^\[(\d+\.\d{3}) ms\] kernel: first shell prompt ready$/m.exec(log);
    assert(kernelBooted && prompt && Number(prompt[1]) >= Number(kernelBooted[1]));
    assert.equal(log.match(/kernel: first shell prompt ready/g)?.length, 1);
    assert([...log.matchAll(/^\[\d+\.(\d{3}) ms\]/gm)].some(match => match[1] !== "000"),
        "expected dmesg to preserve sub-millisecond timing");
    assert.equal(/kernel: PCI [\da-f]{2}:/.test(log), trace);
    const netinfo = await shell("netinfo");
    if (benchProfile) {
        assert.match(netinfo, /IPv4: static\naddress: 10\.203\.17\.2\nnetmask: 255\.255\.255\.252\n/);
        assert(output.includes(`docs benchmark (${benchProfile}): wait for the peer to finish.\n`));
        assert(output.includes(benchProfile.endsWith("-trace") ?
            "Allow at least 75 seconds for two 30-second phases.\n" :
            "Allow about 45 seconds for the standard 0/100 Mb/s run.\n"));
        await waitFor("http://127.0.0.1:18445\n");
        const metrics = async (path, headers = {}, check = () => {}) => {
            const request = get(`http://127.0.0.1:${benchPort}${path}`, {
                headers: { Host: "127.0.0.1:18445", ...headers }, signal: deadline,
            });
            const [response] = await once(request, "response");
            let body = "";
            for await (const chunk of response.setEncoding("utf8")) body += chunk;
            assert.equal(response.statusCode, 200);
            check(response.headers);
            return JSON.parse(body);
        };
        assert.deepEqual(await metrics("/net-benchmark"), { benchmark: "docs-cable-v1", profile: benchProfile });
        if (benchProfile.includes("-direct-rx")) {
            const before = (await metrics("/net-load")).direct_rx_bytes;
            const socket = createConnection(benchPort, "127.0.0.1");
            try {
                await once(socket, "connect", { signal: deadline });
                socket.write("GET /hea");
                await delay(75, undefined, { signal: deadline });
                socket.end("lth HTTP/1.1\r\nHost: 127.0.0.1:18445\r\nConnection: close\r\n\r\n");
                let response = "";
                for await (const chunk of socket.setEncoding("utf8")) response += chunk;
                assert.match(response, /^HTTP\/1\.1 200 /);
                assert.equal(JSON.parse(response.split("\r\n\r\n")[1]).writable, true);
            } finally { socket.destroy(); }
            assert((await metrics("/net-load")).direct_rx_bytes > before);
            console.log("PASS: split HTTP request completed with direct receive delivery");
        }
        if (benchProfile.endsWith("-trace")) {
            const before = await metrics("/net-latency");
            await metrics("/health", { "X-Greenfield-Probe": "873" }, headers => {
                assert.match(headers["x-greenfield-timing"], /^873(?:,\d+){4}$/);
            });
            await metrics("/health", { "X-Greenfield-Probe": "873x" }, headers => {
                assert.equal(headers["x-greenfield-timing"], undefined);
            });
            const after = await metrics("/net-latency");
            assert.deepEqual(Object.keys(after), [
                "irq_to_tcp_endpoint", "tcp_read_to_http", "tx_deferral_to_progress", "probe_rx_to_tx_enqueue",
            ]);
            for (const hist of Object.values(after))
                assert(hist.length === 6 && hist.every(n => Number.isSafeInteger(n) && n >= 0));
            assert.equal(after.tcp_read_to_http.reduce((a, b) => a + b) -
                before.tcp_read_to_http.reduce((a, b) => a + b), 3);
            assert.equal(after.probe_rx_to_tx_enqueue.reduce((a, b) => a + b) -
                before.probe_rx_to_tx_enqueue.reduce((a, b) => a + b), 1);
            console.log("PASS: probe timing correlates valid IDs and omits malformed IDs");
        }
        console.log("PASS: benchmark boot configured static IPv4 and started Docs unattended");
    } else if (bootDhcp) {
        const startup = output.split("greenfield> ")[0];
        assert.match(startup, /network: attempting DHCP\n/);
        assert.match(netinfo, /^driver: virtio-net$/m);
        if (noDhcp) {
            assert.match(startup, /dhcp: no offer received\nnetwork: boot DHCP failed;/);
            assert.match(netinfo, /^IPv4: (?!DHCP)/m);
            assert.equal(await shell("dhcp"), "dhcp: no offer received\nexit status 1");
        } else {
            assert.match(startup, /address 10\.0\.2\.15 mask 255\.255\.255\.0 gateway 0\.0\.0\.0 dns 0\.0\.0\.0\nnetwork: boot DHCP configured IPv4\n/);
            assert.match(netinfo, /^IPv4: DHCP$/m);
            assert.match(await shell("nettraffic"), /^DHCPv4  [1-9]\d*  \d+  [1-9]\d*  \d+$/m);
            for (let attempt = 0; attempt < 2; attempt++) {
                const start = output.length;
                guest.stdin.write("netprobe\n");
                await waitAfter(start, "netprobe: ready\n");
                await key("ctrl", "c");
                await waitAfter(start, "netprobe: ready\n^C\nexit status 130\ngreenfield> ");
            }
            guest.stdin.write("nettraffic 60\n");
            await waitFor("nettraffic 60\nnettraffic: sampling\n");
            guest.stdin.write("echo AFTER-");
            await delay(100, undefined, { signal: deadline });
            guest.stdin.write("\x03CANCEL\n");
            await waitFor("^C\nexit status 130\ngreenfield> echo AFTER-CANCEL\nAFTER-CANCEL\ngreenfield> ");
            if (Number(cpus) > 1) {
                const start = output.length;
                guest.stdin.write("nettraffic 3 &\n");
                await waitAfter(start, "nettraffic: sampling\n");
                assert.equal(await shell("probe"), "probe: hello from ring 3 on CPU 0\nexit status 7");
                assert.equal(await shell("echo ramfs > scratch"), "");
                assert.equal(await shell("cp scratch copy"), "");
                assert.equal(await shell("cat copy"), "ramfs");
                const joined = await shell("wait");
                assert.match(joined, /exit status 0$/m);
                console.log("PASS: foreground VM and RAM files stay on the BSP while a network job is live");
            }
        }
    } else assert.match(netinfo, /^driver: none \(unsupported PCI network device\)$/m);
    // The virtual TSC frequency can vary by host; check the calibrated clock against elapsed time.
    const started = performance.now();
    assert.equal(await shell("cpuburn 250"), "exit status 10");
    const elapsed = performance.now() - started;
    assert(elapsed >= 200 && elapsed < 850, `250 ms user clock interval took ${elapsed.toFixed(1)} ms`);
    const timed = /^exit status 10\nelapsed: (\d+) ms$/.exec(await shell("time cpuburn 250"));
    assert(timed && Number(timed[1]) >= 250 && Number(timed[1]) < 850);
    const cpu = await shell("cpuinfo");
    assert.match(cpu, /^Vendor: [A-Za-z0-9]{12}$/m);
    assert.match(cpu, /^Model name: .+$/m);
    assert.match(cpu, new RegExp(`^Online CPUs: ${cpus}$`, "m"));
    assert.match(cpu, new RegExp(`^Firmware CPUs: ${cpus}$`, "m"));
    const ids = /^Online APIC IDs: (\d+(?: \d+)*)$/m.exec(cpu);
    assert(ids);
    const apicIds = ids[1].split(" ");
    assert.equal(apicIds.length, Number(cpus));
    assert.equal(new Set(apicIds).size, apicIds.length);
    if (threads === "2") {
        assert.match(cpu, /^Threads per core: 2$/m);
        assert.match(cpu, new RegExp(`^Online physical cores: ${Number(cpus) / 2}$`, "m"));
    }
    if (Number(cpus) > 1) {
        assert.match(log, new RegExp(`^\\[\\d+\\.\\d{3} ms\\] kernel: SMP verified ${cpus} CPUs$`, "m"));
        const seen = new Set();
        for (let i = 1; i < Number(cpus); i++) {
            const probe = /^probe: hello from ring 3 on CPU (\d+)\nexit status 7$/.exec(await shell("probe --quick"));
            assert(probe, "expected ring-3 probe on a secondary CPU");
            seen.add(Number(probe[1]));
        }
        assert.deepEqual([...seen].sort((a, b) => a - b), Array.from({length: Number(cpus) - 1}, (_, i) => i + 1));
        console.log(`PASS: ${cpus} firmware CPUs online and ring-3 work on all secondary CPUs`);
    }
    const mem = /^MemTotal: (\d+) KiB\nMemFree: (\d+) KiB\nMemUsed: (\d+) KiB\nMemAbove4GiB: (\d+) KiB\nMemPeakUsed: (\d+) KiB\nMemAllocFailures: 0\nMemQuarantined: 0 KiB$/
        .exec(await shell("meminfo"));
    assert(mem);
    const [total, free, used, high, peak] = mem.slice(1).map(Number);
    assert(free > 0 && used > 0 && total === free + used && high <= total && peak >= used);
    if (qemu[qemu.indexOf("-m") + 1] === "7G") assert(high > 3 * 1024 * 1024);
    for (const code of ["c", "l", "e", "a", "r", "ret"]) await key(code);
    await waitFor("greenfield> clear\n\x1b[2J\x1b[Hgreenfield> ");
    await checkConsoleLine(command, "greenfield> ", 10, true);
    if (iommu === "isolated") await checkDeniedDma(command, controllers.at(-1), inventory, key, shell);
    guest.stdin.end("shutdown\n");
    const [exit] = await exited;
    assert.equal(exit, 33);
    assert.match(output, /shutdown complete; all allocated pages reclaimed/);
    console.log("PASS: OVMF, PCI inventory including downstream devices, visible prompt, USB keyboard, and hardware commands");
}

try {
    if (iommu === "active") {
        const socket = await connect(qtest);
        try { await qtestCall(socket, "writeq", 0xfed80018n, 1n); }
        finally { socket.destroy(); }
        qmp = await connect(monitor);
        const resume = controller(qmp);
        await resume("qmp_capabilities");
        await resume("cont");
    }
    const pageFault = "kernel: page fault address 0x0000000000001000";
    await waitFor(fault === "1" ? "kernel: invalid UEFI memory map\n" :
        fault === "trap" ? `${pageFault}\n` : "greenfield> ");
    const stages = [
        "Greenfield: UEFI loader entered",
        "Greenfield: leaving UEFI boot services",
        "kernel: UEFI GOP console",
        "kernel: validating UEFI memory map",
    ];
    if (fault !== "1") stages.push(
        "kernel: checking ACPI tables",
        "kernel: switching to kernel page tables",
        "kernel: kernel page tables active",
        "kernel: calibrating TSC against PIT",
        "kernel: initializing boot CPU and exceptions",
    );
    if (fault === "0") stages.push(
        "kernel: initializing local APIC",
        "kernel: probing USB keyboard",
    );
    let previous = -1;
    for (const stage of stages) {
        const index = output.indexOf(`${stage}\n`);
        assert(index > previous, `missing or out-of-order boot stage: ${stage}`);
        previous = index;
    }
    const gop = /kernel: GOP ([1-9]\d*)x([1-9]\d*) stride=([1-9]\d*)\n/.exec(output);
    assert(gop && Number(gop[3]) >= Number(gop[1]));
    if (iommu === "active") {
        assert.match(output, isolated ? /USB keyboard unavailable: AMD-Vi firmware translation or queues are already active/ :
            /USB keyboard unavailable: AMD-Vi is active; identity DMA is unsafe/);
        assert(!output.includes("USB HID boot keyboard ready"));
        guest.stdin.end("shutdown\n");
        assert.equal((await exited)[0], 33);
        console.log("PASS: active AMD-Vi rejected before xHCI takeover; serial shell still works");
    } else {
        qmp = await connect(monitor);
        const command = controller(qmp);
        await command("qmp_capabilities");
        if (fault === "1") {
            assert(!output.includes("kernel: switching to kernel page tables"));
            assert(!output.includes("kernel: x86-64 booted"));
            await checkConsoleLine(command, "kernel: invalid UEFI memory map", 31);
            console.log("PASS: early memory-map rejection visible on GOP before kernel paging");
        } else if (fault === "trap") {
            const exception = /^kernel: exception 0x0e at RIP=0x00000000020[0-9a-f]{5} error=0x0000000000000000$/m.exec(output);
            assert(exception, "expected the page-fault vector, kernel RIP and hardware error code");
            assert(!output.includes("kernel: initializing local APIC"));
            await checkConsoleLine(command, exception[0], exception[0].length);
            await checkConsoleLine(command, pageFault, pageFault.length);
            console.log("PASS: fatal exception vector, RIP, error code, and fault address visible on GOP");
        } else await checkShell(command);
    }
} finally {
    qmp?.destroy();
    if (guest.exitCode === null && guest.signalCode === null) {
        guest.kill("SIGTERM");
        await exited.catch(() => {});
    }
    process.stdout.write(output);
    if (dmaTrace) process.stderr.write(dmaTrace);
    for (const path of [image, monitor, qtest]) await rm(path, { force: true });
    await rmdir(dir);
}

import { spawn } from "node:child_process";
import { createConnection, createServer } from "node:net";
import { once } from "node:events";

const [secondsArg, qemu, ...args] = process.argv.slice(2);
const seconds = Number(secondsArg);
const txFault = process.env.KERNEL_NET_TX_FAULT === "1";
if (!Number.isInteger(seconds) || seconds < 1 || seconds > 600)
    throw new Error("expected KERNEL_TIMEOUT in 1..600 seconds");

const server = createServer().listen(0, "127.0.0.1");
await once(server, "listening");
const { port } = server.address();
await new Promise((resolve, reject) => server.close(err => err ? reject(err) : resolve()));

const child = spawn(qemu, [...args,
    "-netdev", `user,id=gf,restrict=on,hostfwd=tcp:127.0.0.1:${port}-10.0.2.15:18443`,
    "-device", "pcie-root-port,id=nic-port,chassis=1",
    "-device", "virtio-net-pci,bus=nic-port,netdev=gf,disable-legacy=on,mq=on,vectors=6",
], { stdio: ["pipe", "pipe", "inherit"] });
let output = "", response = "", phase = 0, connection, failure;
const expected = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n" +
    "Content-Length: 17\r\nConnection: close\r\n\r\ngreenfield guest\n";
function finish() {
    if (phase === 3 && response === expected &&
        output.includes("netprobe: HTTP response sent\ngreenfield> ")) {
        phase = 4;
        connection.destroy();
        child.stdin.write("netinfo\n");
    }
    const stats = /greenfield> netinfo\n[\s\S]*interrupts: (\d+)\n[\s\S]*greenfield> $/.exec(output);
    if (phase === 4 && stats) {
        if (!Number(stats[1])) failure ??= new Error("virtio MSI-X did not reach the guest");
        phase = 5;
        child.stdin.end("shutdown\n");
    }
}
const deadline = setTimeout(() => {
    failure = new Error("timed out waiting for guest packet I/O");
    connection?.destroy();
    child.kill("SIGKILL");
}, seconds * 1000);
child.stdin.on("error", err => { failure ??= err; });
child.on("error", err => { failure ??= err; });
child.stdout.setEncoding("utf8");
child.stdout.on("data", chunk => {
    output += chunk.replaceAll("\r", "");
    if (phase === 0 && output.includes("greenfield> ")) {
        phase = txFault ? -1 : 1;
        child.stdin.write(txFault ? "netprobe loan\n" : "netprobe fault\n");
    }
    if (phase === -1 && output.includes("netprobe: remote unmap rejected busy TX loan; pages reusable after reset\ngreenfield> ")) {
        phase = 1;
        child.stdin.write("netprobe fault\n");
    }
    if (phase === 1 && /netprobe fault\n(?:kernel: virtio-net modern PCI MMIO \+ MSI-X[^\n]*\n)?exit status 134\ngreenfield> /.test(output)) {
        phase = 2;
        child.stdin.write("netprobe pinned\n");
    }
    if (phase === 2 && output.includes("netprobe: ready\n")) {
        phase = 3;
        connection = createConnection({ port, host: "127.0.0.1" }, () => {
            connection.write("GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        });
        connection.on("error", err => { if (phase === 3) failure ??= err; });
        connection.setEncoding("utf8");
        connection.on("data", bytes => { response += bytes; finish(); });
    }
    finish();
});
child.on("close", status => {
    clearTimeout(deadline);
    connection?.destroy();
    process.stdout.write(output);
    if (failure || status !== 33 || phase !== 5 || !output.includes("netprobe: ARP reply sent\n") ||
        !output.includes("netprobe: running on pinned CPU\n") ||
        !output.includes("kernel: virtio-net modern PCI MMIO + MSI-X")) {
        console.error("FAIL: expected guest ARP reply, exact HTTP response, virtio MSI-X and clean shutdown", failure ?? status);
        process.exitCode = 1;
    } else console.log("PASS: user fault released TCP endpoint; a pinned thread served HTTP over virtio MSI-X");
});

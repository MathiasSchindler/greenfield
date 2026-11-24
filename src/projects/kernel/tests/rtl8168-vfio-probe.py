import os
import select
import signal
import subprocess
import sys
import time
from pathlib import Path


PROMPT = b"greenfield> "
SUCCESS = b"rtl8168: transmitted probe and received matching reply"


def show(output):
    sys.stdout.buffer.write(output)
    sys.stdout.buffer.flush()


def wait_for(process, marker, seconds, stage):
    end = time.monotonic() + seconds
    output = bytearray()
    while (remaining := end - time.monotonic()) > 0:
        if not select.select([process.stdout], [], [], remaining)[0]:
            break
        data = os.read(process.stdout.fileno(), 4096)
        if not data:
            raise RuntimeError(f"{stage}: process closed its output")
        show(data)
        output.extend(data)
        if marker in output:
            return output
    raise RuntimeError(f"{stage}: timed out")


def send(guest, command):
    guest.stdin.write(command + b"\n")
    guest.stdin.flush()


def probe(interface, mode, command):
    guest = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
    peer = None
    try:
        wait_for(guest, PROMPT, 25, "Greenfield shell")
        send(guest, b"rtl8168")
        wait_for(guest, PROMPT, 5, "RTL8168 diagnostics")
        peer_script = Path(__file__).with_name("rtl8168-peer.py").resolve()
        peer_args = ["--load", "--timeout", "26"] if mode == "load" else ["--timeout", "12"]
        peer = subprocess.Popen(["sudo", "-n", "python3", "-I", str(peer_script), interface, *peer_args],
                                stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        show(b"\nUSB peer:\n")
        wait_for(peer, f"Waiting on {interface} ".encode(), 5, "USB peer")
        show(b"\nGreenfield packet test:\n")
        send(guest, f"rtl8168 {mode}".encode())
        result = wait_for(guest, PROMPT, 25 if mode == "load" else 10, f"RTL8168 {mode}")
        rest, _ = guest.communicate(input=b"exit\n", timeout=5)
        show(rest)
        if guest.returncode not in (0, 33):
            raise RuntimeError(f"QEMU exited with status {guest.returncode}")
        rest, _ = peer.communicate(timeout=27 if mode == "load" else 13)
        show(rest)
        success = b"rtl8168: load complete" if mode == "load" else SUCCESS
        if success not in result.splitlines() or peer.returncode != 0:
            raise RuntimeError("guest and USB peer did not confirm the requested packet exchanges")
    finally:
        if guest.poll() is None:
            guest.kill()
        guest.wait()
        if peer is not None and peer.poll() is None:
            peer.terminate()
            try:
                peer.wait(timeout=2)
            except subprocess.TimeoutExpired:
                peer.kill()
                peer.wait()


def on_term(signum, _frame):
    raise SystemExit(128 + signum)


if __name__ == "__main__":
    if len(sys.argv) < 4 or sys.argv[2] not in ("test", "load"):
        sys.exit(f"usage: {sys.argv[0]} INTERFACE (test|load) QEMU [ARGS ...]")
    signal.signal(signal.SIGTERM, on_term)
    try:
        probe(sys.argv[1], sys.argv[2], sys.argv[3:])
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        sys.exit(f"RTL8168 VFIO probe: {error}")

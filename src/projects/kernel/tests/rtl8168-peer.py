#!/usr/bin/env python3
import argparse
import socket
import time
from collections import Counter
from pathlib import Path


ETHERTYPE = 0x88B5


def reply_to(frame, mac, frame_bytes=60):
    if (len(frame) != frame_bytes or frame[:6] != b"\xff" * 6
            or frame[12:21] != b"\x88\xb5GFRTL1\x01"):
        return None
    src = frame[6:12]
    if not any(src) or src[0] & 1 or src == mac:
        return None
    return src + mac + frame[12:20] + b"\x02" + frame[21:]


def main():
    parser = argparse.ArgumentParser(description="Reply to Greenfield RTL8168H test frames on an isolated cable.")
    parser.add_argument("interface")
    parser.add_argument("--timeout", type=int, default=30, help="seconds to wait (default: 30)")
    parser.add_argument("--load", action="store_true", help="echo 4096 full Ethernet frames")
    args = parser.parse_args()
    if not 1 <= args.timeout <= 300 or "/" in args.interface or args.interface in (".", ".."):
        parser.error("expected a local interface name and timeout in 1..300 seconds")

    target, frame_bytes = (4096, 1514) if args.load else (1, 60)
    count = warmup = 0
    sizes = Counter()
    try:
        mac = bytes.fromhex(Path(f"/sys/class/net/{args.interface}/address").read_text().strip().replace(":", ""))
        if len(mac) != 6 or not any(mac) or mac[0] & 1:
            parser.exit(1, "The interface has no usable Ethernet address.\n")
        with socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETHERTYPE)) as peer:
            peer.bind((args.interface, ETHERTYPE))
            print(f"Waiting on {args.interface} for {target} RTL8168H test frame(s).", flush=True)
            deadline = time.monotonic() + args.timeout
            while (remaining := deadline - time.monotonic()) > 0:
                peer.settimeout(remaining)
                frame, address = peer.recvfrom(2048)
                if address[2] == socket.PACKET_OUTGOING:
                    continue
                size = len(frame)
                sizes[size] += 1
                reply = reply_to(frame, mac, 60 if args.load and size == 60 else frame_bytes)
                if reply is not None:
                    if peer.send(reply) != len(reply):
                        parser.exit(1, "Short Ethernet reply write.\n")
                    if args.load and size == 60:
                        warmup += 1
                        continue
                    count += 1
                    if count == target:
                        print(f"Replied to {frame[6:12].hex(':')} ({count} frame(s)).")
                        return
    except TimeoutError:
        pass
    except (OSError, ValueError) as error:
        parser.exit(1, f"{args.interface}: {error}\n")
    if args.load:
        observed = ", ".join(f"{n} × {size} bytes" for size, n in sorted(sizes.items())) or "none"
        print(f"USB peer: {warmup} readiness replies; incoming test EtherType frames: {observed}.", flush=True)
    parser.exit(1, f"Replied to {count}/{target} RTL8168H test frames before timeout.\n")


if __name__ == "__main__":
    main()

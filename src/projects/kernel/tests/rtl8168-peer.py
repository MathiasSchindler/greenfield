#!/usr/bin/env python3
import argparse
import socket
import time
from pathlib import Path


ETHERTYPE = 0x88B5


def reply_to(frame, mac):
    if (len(frame) != 60 or frame[:6] != b"\xff" * 6
            or frame[12:21] != b"\x88\xb5GFRTL1\x01"):
        return None
    src = frame[6:12]
    if not any(src) or src[0] & 1 or src == mac:
        return None
    return src + mac + frame[12:20] + b"\x02" + frame[21:]


def main():
    parser = argparse.ArgumentParser(description="Reply to one Greenfield RTL8168H probe on an isolated cable.")
    parser.add_argument("interface")
    parser.add_argument("--timeout", type=int, default=30, help="seconds to wait (default: 30)")
    args = parser.parse_args()
    if not 1 <= args.timeout <= 300 or "/" in args.interface or args.interface in (".", ".."):
        parser.error("expected a local interface name and timeout in 1..300 seconds")

    try:
        mac = bytes.fromhex(Path(f"/sys/class/net/{args.interface}/address").read_text().strip().replace(":", ""))
        if len(mac) != 6 or not any(mac) or mac[0] & 1:
            parser.exit(1, "The interface has no usable Ethernet address.\n")
        with socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(ETHERTYPE)) as peer:
            peer.bind((args.interface, ETHERTYPE))
            print(f"Waiting on {args.interface} for one RTL8168H test frame.", flush=True)
            deadline = time.monotonic() + args.timeout
            while (remaining := deadline - time.monotonic()) > 0:
                peer.settimeout(remaining)
                frame, address = peer.recvfrom(2048)
                if address[2] == socket.PACKET_OUTGOING:
                    continue
                reply = reply_to(frame, mac)
                if reply is not None:
                    if peer.send(reply) != len(reply):
                        parser.exit(1, "Short Ethernet reply write.\n")
                    print(f"Replied to {frame[6:12].hex(':')}.")
                    return
    except TimeoutError:
        pass
    except (OSError, ValueError) as error:
        parser.exit(1, f"{args.interface}: {error}\n")
    parser.exit(1, "No RTL8168H test frame received before timeout.\n")


if __name__ == "__main__":
    main()

import io
import json
import os
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib


def varint(value):
    data = bytearray()
    while value >= 128:
        data.append((value & 127) | 128)
        value >>= 7
    data.append(value)
    return bytes(data)


def take(stream, size):
    data = stream.read(size)
    assert len(data) == size, f"Expected {size} bytes, got {len(data)}"
    return data


def number(stream):
    value = 0
    for shift in range(0, 35, 7):
        byte = take(stream, 1)[0]
        value |= (byte & 127) << shift
        if byte < 128:
            return value
    raise AssertionError("Oversized response VarInt")


def string(data):
    return varint(len(data)) + data


def handshake(state):
    return string(b"\0" + varint(777) + string(b"localhost") + b"\x63\xdd" + varint(state))


def frame(stream):
    return take(stream, number(stream))


def game_frame(stream):
    body = io.BytesIO(frame(stream))
    size = number(body)
    payload = body.read()
    if size:
        payload = zlib.decompress(payload)
        assert size == len(payload)
    return payload


def send(sock, *bodies):
    sock.sendall(b"".join(string(b"\0" + body) for body in bodies))


def connect(port):
    return socket.create_connection(("127.0.0.1", port), timeout=5)


def check_status(port, online):
    with connect(port) as sock, sock.makefile("rb") as stream:
        hello = handshake(1)
        sock.sendall(hello[:3])
        time.sleep(0.03)
        ping = b"\x01" + bytes(range(8))
        sock.sendall(hello[3:] + string(b"\0") + string(ping))
        status = io.BytesIO(frame(stream))
        assert take(status, 1) == b"\0"
        info = json.loads(frame(status))
        assert not status.read(1)
        assert info["version"] == {"name": "26.3", "protocol": 777}
        assert info["players"] == {"max": 2, "online": online}
        assert frame(stream) == ping
        assert stream.read(1) == b"", "Server did not close after sending pong"


def block_pos(x, y, z):
    return struct.pack(">Q", (x << 38) | (z << 12) | y)


def check_world(port):
    with connect(port) as sock, sock.makefile("rb") as stream:
        identity = bytes(range(16)) + string(b"Greenfield")
        sock.sendall(handshake(2) + string(b"\0" + string(b"Greenfield") + bytes(range(16))))
        assert frame(stream) == b"\x03" + varint(2048)
        assert game_frame(stream) == b"\x02" + identity + bytes(17)
        send(sock, b"\x03")
        assert game_frame(stream) == b"\x0d\x01" + string(b"minecraft:vanilla")
        pack = b"\x01" + string(b"minecraft") + string(b"core") + string(b"26.3")
        assert game_frame(stream) == b"\x0f" + pack
        send(sock, b"\x07" + pack)
        while (item := game_frame(stream))[0] == 7:
            pass
        assert item[0] == 14 and game_frame(stream) == b"\x03"
        send(sock, b"\x03")

        assert game_frame(stream)[0] == 50
        while (item := game_frame(stream))[0] != 73:
            assert item[0] in (71, 96, 44), item[0]
        assert struct.unpack_from(">3d", item, 2) == (8.5, 64.0, 8.5)
        while (item := game_frame(stream))[0] != 12:
            assert item[0] in (65, 110, 39), item[0]
        chunks = set()
        for _ in range(25):
            item = game_frame(stream)
            assert item[0] == 46 and len(item) > 2048
            chunks.add(struct.unpack_from(">2i", item, 1))
        assert chunks == {(x, z) for x in range(-2, 3) for z in range(-2, 3)}
        assert game_frame(stream) == b"\x0b\x19"
        send(sock, b"\x0b" + struct.pack(">f", 8), b"\x2c")
        keep_alive = game_frame(stream)
        assert keep_alive[0] == 45 and len(keep_alive) == 9
        send(sock, b"\x1c" + keep_alive[1:])

        send(sock, b"\x42\0" + block_pos(10, 63, 9) + b"\x01"
             + struct.pack(">3f", 0.5, 1, 0.5) + b"\0\0\x01")
        assert game_frame(stream) == b"\x08" + block_pos(10, 64, 9) + b"\x01"
        assert game_frame(stream) == b"\x04\x01"
        assert game_frame(stream)[:3] == b"\x31\0\0", "Missing updated sky light"
        check_status(port, 1)


def check_guest(seconds, command):
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    with tempfile.TemporaryFile() as log:
        with subprocess.Popen(command + [
            "-netdev", f"user,id=gf,restrict=on,hostfwd=tcp:127.0.0.1:{port}-10.0.2.15:25565",
            "-device", "virtio-net-pci,netdev=gf,disable-legacy=on,mq=on,vectors=6",
        ], stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT) as guest:
            def output():
                return os.pread(log.fileno(), 65536, 0).decode(errors="replace").replace("\r", "")

            def wait_for(text):
                while text not in output():
                    assert guest.poll() is None, "Guest exited early"
                    time.sleep(0.02)

            def deadline(_signal, _frame):
                raise TimeoutError(f"Guest check exceeded {seconds} seconds")

            signal.signal(signal.SIGALRM, deadline)
            signal.alarm(seconds)
            try:
                wait_for("minecraft: listening on TCP 25565 (Ethernet)")
                assert "network: boot DHCP configured IPv4" in output()
                check_status(port, 0)
                with connect(port) as sock:
                    sock.sendall(b"\x80")
                    assert sock.recv(1) == b"", "Incomplete handshake did not time out"
                check_world(port)
                guest.stdin.write(b"probe simd\n")
                guest.stdin.flush()
                wait_for("probe: PASS fresh and preserved XMM state")
                guest.stdin.write(b"shutdown\n")
                guest.stdin.flush()
                assert guest.wait() == 33, "Guest failed to shut down cleanly"
                assert "all allocated pages reclaimed" in output()
            except Exception:
                print(output(), file=sys.stderr)
                raise
            finally:
                signal.alarm(0)
                if guest.poll() is None:
                    guest.kill()
    print("PASS: Minecraft boot autostart, fragmented status and ping, timeout, login, chunks, block edit and SIMD")


if __name__ == "__main__":
    seconds = int(sys.argv[1])
    assert seconds > 0
    check_guest(seconds, sys.argv[2:])

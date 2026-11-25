#!/usr/bin/env python3
"""Measure Docs from the isolated Linux cable peer, with paced UDP ingress."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stdout
from datetime import datetime, timezone
import hashlib
import http.client
import json
import math
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

PEER = "10.203.17.1"
GUEST = "10.203.17.2"
LOAD_PORT = 18459
PATHS = ("/", "/edit.wasm", "/visual.mjs")
PAYLOAD = 1472
RATES = (100, 150, 470, 925)


def emit(**values):
    print(json.dumps(values, sort_keys=True), flush=True)


def connect(port, timeout=1):
    return http.client.HTTPConnection(GUEST, port, timeout=timeout, source_address=(PEER, 0))


def read(conn, path):
    conn.request("GET", path, headers={"Host": f"127.0.0.1:{conn.port}"})
    with conn.getresponse() as reply:
        length = int(reply.getheader("Content-Length", "-1"))
        if reply.status != 200 or not 0 < length <= 128 * 1024:
            raise ValueError(f"{path}: HTTP {reply.status}, Content-Length {length}")
        body = reply.read()
        if len(body) != length:
            raise ValueError(f"{path}: got {len(body)} of {length} bytes")
        return body


def fetch(port, path, timeout=1):
    conn = connect(port, timeout)
    try:
        return read(conn, path)
    finally:
        conn.close()


def wait_for_docs(port, wait, expected_profile):
    deadline = time.monotonic() + wait
    path = "/net-benchmark" if expected_profile is not None else "/health"
    while True:
        try:
            reply = fetch(port, path)
            if expected_profile is not None:
                info = json.loads(reply)
                if info != {"benchmark": "docs-cable-v1", "profile": expected_profile}:
                    raise ValueError(f"expected benchmark profile {expected_profile!r}, got {info!r}")
            return
        except (OSError, ValueError, http.client.HTTPException) as error:
            if time.monotonic() >= deadline:
                raise TimeoutError(f"{path} did not become ready: {error}") from error
            time.sleep(0.2)


def percentiles(samples_ns):
    samples_ns.sort()
    return {f"p{p}_us": samples_ns[math.ceil(len(samples_ns) * p / 100) - 1] / 1000
            if samples_ns else None for p in (50, 95, 99)}


def docs(port, count, clients, digests, health=False):
    gate = threading.Barrier(clients + 1, timeout=5)

    def requests(index, deadline):
        timings, errors, size = [], Counter(), 0
        conn = connect(port, timeout=0.5)
        try:
            gate.wait()
            for i in range(index, count, clients):
                if time.perf_counter() >= deadline:
                    break
                path = "/health" if health else PATHS[i % len(PATHS)]
                start = time.perf_counter_ns()
                try:
                    body = read(conn, path)
                    end = time.perf_counter_ns()
                    if health:
                        status = json.loads(body)
                        if not isinstance(status, dict) or status.get("writable") is not True:
                            raise ValueError("/health: Docs is not writable")
                    elif hashlib.sha256(body).hexdigest() != digests[path]:
                        raise ValueError(f"{path}: body differs from the reference")
                except (OSError, ValueError, http.client.HTTPException) as error:
                    errors[f"{type(error).__name__}: {error}"] += 1
                    conn.close()
                else:
                    size += len(body)
                    timings.append(end - start)
        finally:
            conn.close()
        return timings, errors, size

    with ThreadPoolExecutor(max_workers=clients) as pool:
        start = time.perf_counter()
        jobs = [pool.submit(requests, i, start + 2.5) for i in range(clients)]
        gate.wait()
        rows = [job.result() for job in jobs]
    seconds = time.perf_counter() - start
    samples = [sample for samples, _, _ in rows for sample in samples]
    errors = Counter()
    for _, failed, _ in rows:
        errors.update(failed)
    return dict(workload="health" if health else "assets", clients=clients, offered=count, passed=len(samples),
                under_1000_us=sum(sample < 1_000_000 for sample in samples),
                skipped=count - len(samples) - sum(errors.values()), errors=dict(errors),
                req_s=round(len(samples) / seconds, 1),
                body_mbps=round(sum(n for _, _, n in rows) * 8 / seconds / 1e6, 2),
                **percentiles(samples))


def udp(rate):
    done = False

    def stop(_signum, _frame):
        nonlocal done
        done = True

    signal.signal(signal.SIGTERM, stop)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((PEER, 0))
        sock.settimeout(0.1)
        payload = bytes(PAYLOAD)
        destination = (GUEST, LOAD_PORT)
        interval = len(payload) * 8 / (rate * 1e6)
        frames = 0
        start = due = time.perf_counter()
        while not done and due - start < 18:
            now = time.perf_counter()
            if due - now > 0.0002:
                time.sleep(due - now - 0.0001)
            elif now >= due:
                if sock.sendto(payload, destination) != len(payload):
                    raise OSError("partial UDP submission")
                frames += 1
                due = max(due + interval, now)
        elapsed = time.perf_counter() - start
    emit(frames=frames, seconds=elapsed, payload_mbps=round(frames * PAYLOAD * 8 / elapsed / 1e6, 2))


def probe():
    # Greenfield's userland responder permits one echo reply per 250 ms.
    count = 8
    result = subprocess.run(["ping", "-n", "-3", "-I", PEER, "-c", str(count), "-i", "0.30",
                             "-W", "0.3", "-w", "3", GUEST], capture_output=True, text=True,
                            env={**os.environ, "LC_ALL": "C"}, timeout=4)
    if result.returncode not in (0, 1):
        raise RuntimeError(result.stderr.strip() or result.stdout)
    samples_ns = [int(ms) * 1_000_000 + int(us) * 1000 for ms, us in
                  re.findall(r" time=(\d+)\.(\d{3}) ms$", result.stdout, re.MULTILINE)]
    summary = re.search(r"^(\d+) packets transmitted, (\d+) received", result.stdout, re.MULTILINE)
    if not summary or len(samples_ns) != int(summary[2]):
        raise RuntimeError(f"unexpected precision ping output: {result.stdout.strip()}")
    return dict(offered=int(summary[1]), passed=len(samples_ns), **percentiles(samples_ns))


def measure(port, count, digests, rate, health):
    def counters():
        return {key: value for path in ("/net-traffic", "/net-load")
                for key, value in json.loads(fetch(port, path, timeout=3)).items()}

    before = counters()
    load = None
    if rate:
        load = subprocess.Popen([sys.executable, __file__, "--udp", str(rate)], stdout=subprocess.PIPE)
    try:
        if load:
            time.sleep(0.25)
        emit(target_mbps=rate, icmp=probe())
        for clients in (1, 4, 8):
            emit(target_mbps=rate, **docs(port, count, clients, digests))
        if health:
            emit(target_mbps=rate, **docs(port, count, 1, digests, health=True))
    finally:
        if load:
            early = load.poll() is not None
            if not early:
                load.terminate()
            try:
                output, _ = load.communicate(timeout=3)
            except subprocess.TimeoutExpired:
                load.kill()
                load.wait()
                raise
            if early or load.returncode:
                raise RuntimeError(f"UDP source stopped early with status {load.returncode}")
            offered = json.loads(output)
            emit(target_mbps=rate, udp_offered=offered)
    time.sleep(0.1)
    after = counters()
    delta = {key: after[key] - before[key] for key in after}
    if load:
        if offered["payload_mbps"] < rate * 0.90:
            emit(target_mbps=rate, warning="UDP source did not reach 90% of its target")
        emit(target_mbps=rate, udp=offered, received_mbps=round(
             delta["rx_udp_frames"] * PAYLOAD * 8 / offered["seconds"] / 1e6, 2), counters=delta)
    else:
        emit(target_mbps=rate, counters=delta)


def run(args):
    wait_for_docs(args.port, args.wait, args.expect_profile)
    digests = {path: hashlib.sha256(fetch(args.port, path)).hexdigest() for path in PATHS}
    emit(state="ready", sha256=digests)
    for rate in args.rates:
        measure(args.port, args.requests, digests, rate, args.health)
    emit(state="complete")


def archive(args):
    args.results_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    now = datetime.now(timezone.utc)
    stamp = now.strftime("%Y%m%dT%H%M%SZ")
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=args.results_dir,
                                     prefix=f"docs-{stamp}-", suffix=".jsonl", delete=False) as output:
        print(f"Armed Docs benchmark: {output.name}", flush=True)
        with redirect_stdout(output):
            emit(state="armed", utc=now.isoformat(), port=args.port, profile=args.expect_profile,
                 rates=args.rates, requests=args.requests, health=args.health, wait_seconds=args.wait,
                 client_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest())
            try:
                run(args)
            except (OSError, ValueError, RuntimeError, http.client.HTTPException, subprocess.SubprocessError) as error:
                emit(state="failed", error=f"{type(error).__name__}: {error}")
                raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", type=int, nargs="?")
    parser.add_argument("--requests", type=int, default=600)
    parser.add_argument("--health", action="store_true", help="also measure a separate one-client /health case")
    parser.add_argument("--rates", type=int, choices=(0, *RATES), nargs="+", default=(0, 470, 925))
    parser.add_argument("--wait", type=int, default=55, metavar="SECONDS",
                        help="readiness timeout (1 to 600 seconds; default: 55)")
    parser.add_argument("--expect-profile", help="wait for this cable benchmark profile instead of /health")
    parser.add_argument("--results-dir", type=Path, help="archive one armed run here; requires --expect-profile")
    parser.add_argument("--udp", type=int, choices=RATES, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.udp:
        udp(args.udp)
        return
    if args.port is None or not 1024 <= args.port <= 65535 or not 24 <= args.requests <= 1024:
        parser.error("port or request count outside supported range")
    if not 1 <= args.wait <= 600:
        parser.error("--wait must be between 1 and 600 seconds")
    if (args.expect_profile is None) != (args.results_dir is None) or args.expect_profile == "":
        parser.error("--expect-profile and --results-dir must be supplied together with a nonempty profile")
    if args.results_dir is not None:
        archive(args)
    else:
        run(args)


if __name__ == "__main__":
    main()

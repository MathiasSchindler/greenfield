#!/usr/bin/env python3
"""Measure Docs from the isolated Linux cable peer, with paced UDP ingress."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stdout
from datetime import datetime, timezone
import hashlib
import http.client
import itertools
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
LATENCY_KEYS = ("irq_to_tcp_endpoint", "tcp_read_to_http", "tx_deferral_to_progress")
PROBE_DEVICE_LATENCY = "probe_rx_to_tx_enqueue"
LATENCY_BOUNDS_US = (10, 50, 100, 250, 1000)
HEALTH_INTERVAL_NS = 5_000_000
PROBE_STAGES = ("launch_late", "send_to_first_byte", "first_byte_to_body",
                "endpoint_to_readable", "readable_to_read", "read_to_dispatch", "dispatch_to_header")


def emit(**values):
    print(json.dumps(values, sort_keys=True), flush=True)


def connect(port, timeout=1):
    return http.client.HTTPConnection(GUEST, port, timeout=timeout, source_address=(PEER, 0))


class TimedResponse(http.client.HTTPResponse):
    def begin(self):
        self.fp.peek(1)
        self.first_byte_ns = time.perf_counter_ns()
        super().begin()


def read(conn, path, probe_id=None):
    headers = {"Host": f"127.0.0.1:{conn.port}"}
    if probe_id is not None:
        headers["X-Greenfield-Probe"] = str(probe_id)
    conn.request("GET", path, headers=headers)
    with conn.getresponse() as reply:
        length = int(reply.getheader("Content-Length", "-1"))
        if reply.status != 200 or not 0 < length <= 128 * 1024:
            raise ValueError(f"{path}: HTTP {reply.status}, Content-Length {length}")
        body = reply.read()
        end = time.perf_counter_ns() if probe_id is not None else 0
        if len(body) != length:
            raise ValueError(f"{path}: got {len(body)} of {length} bytes")
        if probe_id is not None:
            timing = reply.getheader("X-Greenfield-Timing", "")
            if not re.fullmatch(r"\d+(?:,\d+){4}", timing):
                raise ValueError("/health: missing or invalid probe timing")
            echoed, *stages = map(int, timing.split(","))
            if echoed != probe_id:
                raise ValueError(f"/health: expected probe {probe_id}, got {echoed}")
            return body, reply.first_byte_ns, end, stages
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


def docs(port, count, clients, digests, health=False, window=None, probe_timing=False):
    gate = threading.Barrier(clients + 1, timeout=5)
    paced = health and window is not None
    if paced:
        count = (window[1] - window[0]) // HEALTH_INTERVAL_NS

    def requests(index, started, deadline):
        timings, errors, size, probes = [], Counter(), 0, []
        conn = connect(port, timeout=0.5)
        if probe_timing:
            conn.response_class = TimedResponse
        try:
            gate.wait()
            if started > time.perf_counter_ns():
                time.sleep(max(0, started - time.perf_counter_ns()) / 1e9)
            indices = itertools.count(index, clients) if count is None else range(index, count, clients)
            for i in indices:
                due = started + i * HEALTH_INTERVAL_NS if paced else 0
                if due:
                    remaining = due - time.perf_counter_ns()
                    if remaining > 0:
                        time.sleep(remaining / 1e9)
                now = time.perf_counter_ns()
                if now >= deadline:
                    break
                if due and now >= due + HEALTH_INTERVAL_NS:
                    continue
                path = "/health" if health else PATHS[i % len(PATHS)]
                try:
                    if probe_timing:
                        body, first, end, guest = read(conn, path, probe_id=i + 1)
                    else:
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
                    timings.append(end - (due or now))
                    if probe_timing:
                        probes.append((end - due, i + 1, (now - due, first - now, end - first, *guest)))
        finally:
            conn.close()
        return timings, errors, size, probes

    with ThreadPoolExecutor(max_workers=clients) as pool:
        start = time.perf_counter_ns()
        started, deadline = window or (start, start + 2_500_000_000)
        jobs = [pool.submit(requests, i, started, deadline) for i in range(clients)]
        gate.wait()
        rows = [job.result() for job in jobs]
    seconds = (time.perf_counter_ns() - started) / 1e9
    samples = [sample for timings, _, _, _ in rows for sample in timings]
    errors = Counter()
    for _, failed, _, _ in rows:
        errors.update(failed)
    offered = count if count is not None else len(samples) + sum(errors.values())
    summary = dict(workload="health" if health else "assets", clients=clients, offered=offered, passed=len(samples),
                under_1000_us=sum(sample < 1_000_000 for sample in samples),
                skipped=offered - len(samples) - sum(errors.values()), errors=dict(errors),
                req_s=round(len(samples) / seconds, 1),
                body_mbps=round(sum(n for _, _, n, _ in rows) * 8 / seconds / 1e6, 2),
                **percentiles(samples))
    if probe_timing:
        probes = [probe for _, _, _, batch in rows for probe in batch]
        summary["stages"] = {key: percentiles([probe[2][i] for probe in probes])
                             for i, key in enumerate(PROBE_STAGES)}
        summary["slow_probes"] = [{"id": id, "total_us": total / 1000,
                                   **{f"{key}_us": ns / 1000 for key, ns in zip(PROBE_STAGES, stages)}}
                                  for total, id, stages in sorted(probes, reverse=True)[:8]]
    return summary


def udp(rate, limit):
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
        while not done and due - start < limit:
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


def latency(port):
    histograms = json.loads(fetch(port, "/net-latency", timeout=3))
    if not isinstance(histograms, dict) or not set(LATENCY_KEYS) <= histograms.keys() <= {
        *LATENCY_KEYS, PROBE_DEVICE_LATENCY,
    } or any(
        not isinstance(bins, list) or len(bins) != len(LATENCY_BOUNDS_US) + 1 or
        any(type(value) is not int or value < 0 for value in bins) for bins in histograms.values()
    ):
        raise ValueError("unexpected /net-latency histogram format")
    return histograms


def measure(port, count, digests, rate, health, concurrent_health, trace, asset_clients, probe_timing):
    def counters():
        return {key: value for path in ("/net-traffic", "/net-load")
                for key, value in json.loads(fetch(port, path, timeout=3)).items()}

    before = counters()
    latency_before = latency(port) if trace else None
    load = None
    if rate:
        load = subprocess.Popen([sys.executable, __file__, "--udp", str(rate),
                                 "--udp-limit", str(max(18, (concurrent_health or 0) + 10))],
                                stdout=subprocess.PIPE)
    try:
        if load:
            time.sleep(0.25)
        emit(target_mbps=rate, icmp=probe())
        if concurrent_health:
            with ThreadPoolExecutor(max_workers=2) as pool:
                start = time.perf_counter_ns() + 100_000_000
                window = (start, start + concurrent_health * 1_000_000_000)
                assets = pool.submit(docs, port, None, asset_clients, digests, window=window)
                probe_results = docs(port, None, 1, digests, health=True, window=window, probe_timing=probe_timing)
                emit(target_mbps=rate, concurrent=True, **assets.result())
                emit(target_mbps=rate, concurrent=True, interval_us=HEALTH_INTERVAL_NS // 1000,
                     **probe_results)
        else:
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
    if latency_before is not None:
        histograms = {key: [end - start for start, end in zip(latency_before[key], bins)]
                      for key, bins in latency(port).items()}
        if any(value < 0 for bins in histograms.values() for value in bins):
            raise RuntimeError("guest latency counters reset during the phase")
        emit(target_mbps=rate, latency_bin_upper_us=(*LATENCY_BOUNDS_US, None), latency=histograms)


def run(args):
    wait_for_docs(args.port, args.wait, args.expect_profile)
    digests = {path: hashlib.sha256(fetch(args.port, path)).hexdigest() for path in PATHS}
    emit(state="ready", sha256=digests)
    for rate in args.rates:
        measure(args.port, args.requests, digests, rate, args.health, args.concurrent_health,
                args.expect_profile is not None and args.expect_profile.endswith("-trace"),
                args.asset_clients, args.probe_timing)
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
                 concurrent_health_seconds=args.concurrent_health,
                 asset_clients=args.asset_clients, probe_timing=args.probe_timing,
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
    workload = parser.add_mutually_exclusive_group()
    workload.add_argument("--health", action="store_true", help="also measure a separate one-client /health case")
    workload.add_argument("--concurrent-health", type=int, metavar="SECONDS",
                          help="run seven asset clients and one paced health client for 5–60 seconds per rate")
    parser.add_argument("--asset-clients", type=int, choices=range(1, 8), default=7,
                        help="number of competing asset clients in concurrent health mode")
    parser.add_argument("--probe-timing", action="store_true",
                        help="correlate peer and guest timings for concurrent health requests on a trace image")
    parser.add_argument("--rates", type=int, choices=(0, *RATES), nargs="+", default=(0, 470, 925))
    parser.add_argument("--wait", type=int, default=55, metavar="SECONDS",
                        help="readiness timeout (1 to 600 seconds; default: 55)")
    parser.add_argument("--expect-profile", help="wait for this cable benchmark profile instead of /health")
    parser.add_argument("--results-dir", type=Path, help="archive one armed run here; requires --expect-profile")
    parser.add_argument("--udp", type=int, choices=RATES, help=argparse.SUPPRESS)
    parser.add_argument("--udp-limit", type=int, default=18, help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.udp:
        if not 18 <= args.udp_limit <= 70:
            parser.error("--udp-limit must be between 18 and 70 seconds")
        udp(args.udp, args.udp_limit)
        return
    if args.port is None or not 1024 <= args.port <= 65535 or not 24 <= args.requests <= 1024:
        parser.error("port or request count outside supported range")
    if not 1 <= args.wait <= 600:
        parser.error("--wait must be between 1 and 600 seconds")
    if args.concurrent_health is not None and not 5 <= args.concurrent_health <= 60:
        parser.error("--concurrent-health must be between 5 and 60 seconds")
    if args.probe_timing and not (args.concurrent_health and (args.expect_profile or "").endswith("-trace")):
        parser.error("--probe-timing requires --concurrent-health and a -trace profile")
    if (args.expect_profile is None) != (args.results_dir is None) or args.expect_profile == "":
        parser.error("--expect-profile and --results-dir must be supplied together with a nonempty profile")
    if args.results_dir is not None:
        archive(args)
    else:
        run(args)


if __name__ == "__main__":
    main()

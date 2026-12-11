#!/usr/bin/env python3

from __future__ import annotations

import argparse
import json
import os
import socket
import ssl
import statistics
import threading
import time
from collections import Counter
from pathlib import Path


def build_context(cafile: str) -> ssl.SSLContext:
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = True
    context.verify_mode = ssl.CERT_REQUIRED
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_verify_locations(cafile=cafile)
    return context


def one_request(args: argparse.Namespace) -> dict:
    record: dict = {"t": time.time(), "worker": -1}
    started = time.perf_counter()
    try:
        context = build_context(args.cafile)
        raw_socket = socket.create_connection((args.host, args.port), timeout=args.timeout)
        connected = time.perf_counter()
        tls_socket = context.wrap_socket(raw_socket, server_hostname=args.servername)
        handshake_done = time.perf_counter()
        record["connect_ms"] = (connected - started) * 1000.0
        record["handshake_ms"] = (handshake_done - connected) * 1000.0

        request = (
            f"GET {args.path} HTTP/1.1\r\n"
            f"Host: {args.servername}\r\n"
            "User-Agent: cert-rotation-load/1.0\r\n"
            "Connection: close\r\n\r\n"
        ).encode("ascii")
        tls_socket.sendall(request)
        chunks: list[bytes] = []
        while True:
            chunk = tls_socket.recv(4096)
            if not chunk:
                break
            chunks.append(chunk)
        finished = time.perf_counter()
        response = b"".join(chunks)
        status_line = response.split(b"\r\n", 1)[0] if response else b""
        parts = status_line.split()
        record["status"] = int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 0
        record["total_ms"] = (finished - started) * 1000.0
        try:
            tls_socket.close()
        except OSError:
            pass
    except Exception as exc:  # noqa: BLE001 - load generator must record every failure
        record["status"] = 0
        record["error"] = f"{type(exc).__name__}: {str(exc)[:240]}"
        record["total_ms"] = (time.perf_counter() - started) * 1000.0
        record.setdefault("handshake_ms", record["total_ms"])
    return record


def percentile(values: list[float], percent: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    index = min(len(ordered) - 1, int(round((percent / 100.0) * (len(ordered) - 1))))
    return ordered[index]


def summarize(records: list[dict]) -> dict:
    statuses = Counter(int(record.get("status", 0)) for record in records)
    errors = Counter(str(record.get("error", "")).split(":", 1)[0] for record in records if record.get("error"))
    handshake = [float(record["handshake_ms"]) for record in records if "handshake_ms" in record]
    total = [float(record["total_ms"]) for record in records if "total_ms" in record]
    successful_handshake = [
        float(record["handshake_ms"]) for record in records if int(record.get("status", 0)) == 200 and "handshake_ms" in record
    ]
    return {
        "total": len(records),
        "ok": statuses.get(200, 0),
        "failed": sum(count for status, count in statuses.items() if status != 200),
        "status_counts": dict(sorted(statuses.items())),
        "error_counts": dict(sorted(errors.items())),
        "handshake_ms": {
            "median": statistics.median(handshake) if handshake else 0.0,
            "p95": percentile(handshake, 95),
            "mean": statistics.fmean(handshake) if handshake else 0.0,
        },
        "successful_handshake_ms": {
            "median": statistics.median(successful_handshake) if successful_handshake else 0.0,
            "p95": percentile(successful_handshake, 95),
            "mean": statistics.fmean(successful_handshake) if successful_handshake else 0.0,
        },
        "total_ms": {
            "median": statistics.median(total) if total else 0.0,
            "p95": percentile(total, 95),
            "mean": statistics.fmean(total) if total else 0.0,
        },
    }


def run_load(args: argparse.Namespace) -> int:
    records: list[dict] = []
    records_lock = threading.Lock()
    output_handle = Path(args.output).open("w", encoding="utf-8") if args.output else None
    stop_event = threading.Event()
    deadline = time.monotonic() + args.duration if args.duration > 0 else None

    def worker(worker_id: int) -> None:
        while not stop_event.is_set():
            if deadline is not None and time.monotonic() >= deadline:
                return
            if args.stop_file and Path(args.stop_file).exists():
                return
            record = one_request(args)
            record["worker"] = worker_id
            with records_lock:
                records.append(record)
                if output_handle is not None:
                    output_handle.write(json.dumps(record, ensure_ascii=False, separators=(",", ":")) + "\n")

    threads = [threading.Thread(target=worker, args=(worker_id,), name=f"load-{worker_id}", daemon=True)
               for worker_id in range(args.workers)]
    for thread in threads:
        thread.start()

    try:
        while any(thread.is_alive() for thread in threads):
            if deadline is not None and time.monotonic() >= deadline:
                stop_event.set()
            if args.stop_file and Path(args.stop_file).exists():
                stop_event.set()
            time.sleep(0.05)
    except KeyboardInterrupt:
        stop_event.set()
    finally:
        stop_event.set()
        for thread in threads:
            thread.join(timeout=args.timeout + 2)
        if output_handle is not None:
            output_handle.close()

    summary = summarize(records)
    summary["elapsed_seconds"] = round(args.duration if args.duration > 0 else 0.0, 3)
    summary_json = json.dumps(summary, ensure_ascii=False, indent=2, sort_keys=True)
    if args.summary:
        Path(args.summary).write_text(summary_json + "\n", encoding="utf-8")
    print(summary_json)
    return 0


def run_bench(args: argparse.Namespace) -> int:
    args.duration = 0
    args.stop_file = None
    records: list[dict] = []
    records_lock = threading.Lock()

    def worker(worker_id: int) -> None:
        for _ in range(args.requests_per_worker):
            record = one_request(args)
            record["worker"] = worker_id
            with records_lock:
                records.append(record)

    threads = [threading.Thread(target=worker, args=(worker_id,), name=f"bench-{worker_id}", daemon=True)
               for worker_id in range(args.workers)]
    started = time.perf_counter()
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    elapsed = time.perf_counter() - started
    summary = summarize(records)
    summary["elapsed_seconds"] = round(elapsed, 3)
    summary["requests_per_second"] = round(len(records) / elapsed, 2) if elapsed else 0.0
    summary_json = json.dumps(summary, ensure_ascii=False, indent=2, sort_keys=True)
    if args.summary:
        Path(args.summary).write_text(summary_json + "\n", encoding="utf-8")
    print(summary_json)
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Concurrent full-handshake TLS load generator for cert rotation labs.")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--cafile", required=True)
    parser.add_argument("--servername", default="localhost")
    parser.add_argument("--path", default="/")
    parser.add_argument("--workers", type=int, default=16)
    parser.add_argument("--timeout", type=float, default=8.0)
    subparsers = parser.add_subparsers(dest="mode", required=True)

    load = subparsers.add_parser("load", help="Run until duration or stop file.")
    load.add_argument("--duration", type=float, default=120.0)
    load.add_argument("--stop-file")
    load.add_argument("--output")
    load.add_argument("--summary")
    load.set_defaults(func=run_load)

    bench = subparsers.add_parser("bench", help="Run a fixed number of requests per worker.")
    bench.add_argument("--requests-per-worker", type=int, default=80)
    bench.add_argument("--summary")
    bench.set_defaults(func=run_bench)
    return parser


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())

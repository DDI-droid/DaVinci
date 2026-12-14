#!/usr/bin/env python3
"""Measure how many UDP datagrams each benchmark profile delivers out of order on loopback."""

from __future__ import annotations

import json
import socket
import statistics
import struct
import sys
import threading
import time
import pathlib

import rt_run as rr

PACKETS = 40000
PAYLOAD = 800
PORT = 4466


def measure_current() -> dict:
    rx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    rx.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 64 << 20)
    rx.bind(("127.0.0.1", PORT))
    rx.settimeout(1.5)
    seen: list[tuple[int, int, int]] = []

    def receive() -> None:
        buf = bytearray(2048)
        while True:
            try:
                n = rx.recv_into(buf)
            except socket.timeout:
                return
            if n >= 16:
                seq, sent = struct.unpack_from("<QQ", buf, 0)
                seen.append((seq, sent, time.monotonic_ns()))

    thread = threading.Thread(target=receive)
    thread.start()
    tx = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    pad = bytes(PAYLOAD - 16)
    for seq in range(PACKETS):
        tx.sendto(struct.pack("<QQ", seq, time.monotonic_ns()) + pad, ("127.0.0.1", PORT))
    thread.join()
    rx.close()
    tx.close()
    highest = -1
    reordered = 0
    worst = 0
    skips = 0
    biggest_skip = 0
    for seq, _, _ in seen:
        if seq < highest:
            reordered += 1
            worst = max(worst, highest - seq)
        else:
            if highest >= 0 and seq - highest > 1:
                skips += 1
                biggest_skip = max(biggest_skip, seq - highest - 1)
            highest = seq
    delays = [(arrived - sent) / 1000.0 for _, sent, arrived in seen]
    return {
        "received": len(seen),
        "reordered_pct": round(100.0 * reordered / max(1, len(seen)), 3),
        "max_displacement_packets": worst,
        "skip_ahead_events_pct": round(100.0 * skips / max(1, len(seen)), 3),
        "max_skip_ahead_packets": biggest_skip,
        "delay_mean_us": round(statistics.fmean(delays), 1) if delays else None,
        "delay_stdev_us": round(statistics.pstdev(delays), 1) if delays else None,
    }


def main() -> int:
    out = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else "reorder.json")
    out.parent.mkdir(parents=True, exist_ok=True)
    results = []
    rr.clear_network()
    try:
        for profile in rr.PROFILES:
            if profile.get("direction") or profile["name"].endswith("_j0"):
                continue
            try:
                rr.configure_network(profile, out.parent / f"net-{profile['name']}.txt")
                result = measure_current()
            except Exception as exc:
                result = {"error": repr(exc)}
            result.update({"profile": profile["name"], "rtt_ms": profile["rtt_ms"], "jitter_ms": profile["jitter_ms"], "mode": profile.get("jitter_mode", "plain"), "loss_pct": profile["loss_pct"], "rate_kbit": profile["rate_kbit"]})
            results.append(result)
            print(json.dumps(result), flush=True)
    finally:
        rr.clear_network()
    out.write_text(json.dumps(results, indent=1), encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())

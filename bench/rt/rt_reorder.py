#!/usr/bin/env python3
"""Measure how many UDP datagrams each netem jitter configuration delivers out of order on loopback."""

from __future__ import annotations

import json
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time

PACKETS = 40000
PAYLOAD = 800
PORT = 4466


def tc(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(["sudo", "tc"] + command, text=True, capture_output=True, check=False)


def measure(netem: list[str]) -> dict:
    tc(["qdisc", "del", "dev", "lo", "root"])
    done = tc(["qdisc", "replace", "dev", "lo", "root", "netem", "limit", "250000"] + netem)
    if done.returncode != 0:
        return {"netem": " ".join(netem), "error": done.stderr.strip()}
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
    for seq, _, _ in seen:
        if seq < highest:
            reordered += 1
            worst = max(worst, highest - seq)
        else:
            highest = seq
    delays = [(arrived - sent) / 1000.0 for _, sent, arrived in seen]
    return {
        "netem": " ".join(netem),
        "received": len(seen),
        "reordered_pct": round(100.0 * reordered / max(1, len(seen)), 3),
        "max_displacement_packets": worst,
        "delay_mean_us": round(statistics.fmean(delays), 1) if delays else None,
        "delay_stdev_us": round(statistics.pstdev(delays), 1) if delays else None,
        "delay_min_us": round(min(delays), 1) if delays else None,
        "delay_max_us": round(max(delays), 1) if delays else None,
    }


def main() -> int:
    results = []
    cases = ((10, 1), (50, 2), (150, 5), (150, 30))
    for rtt, jitter in cases:
        delay = f"{rtt / 2:g}ms"
        variants = {
            "plain": ["delay", delay, f"{jitter}ms", "distribution", "normal"],
            "corr95": ["delay", delay, f"{jitter}ms", "95%", "distribution", "normal"],
            "corr99": ["delay", delay, f"{jitter}ms", "99%", "distribution", "normal"],
            "rate": ["delay", delay, f"{jitter}ms", "distribution", "normal", "rate", "400gbit"],
            "slot": ["delay", delay, "slot", "500us", "1500us"],
        }
        for name, netem in variants.items():
            try:
                result = measure(netem)
            except Exception as exc:
                result = {"netem": " ".join(netem), "error": repr(exc)}
            result.update({"rtt_ms": rtt, "jitter_ms": jitter, "mode": name})
            results.append(result)
            print(json.dumps(result), flush=True)
    tc(["qdisc", "del", "dev", "lo", "root"])
    json.dump(results, open(sys.argv[1] if len(sys.argv) > 1 else "reorder.json", "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())

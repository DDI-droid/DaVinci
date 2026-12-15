#!/usr/bin/env python3
"""Runs the fit proofs of the QUIC transport plain and behind a shaped loopback: delay, loss and reordering."""

from __future__ import annotations

import argparse
import os
import pathlib
import re
import signal
import subprocess
import sys

PROOFS = ("quic fit: sched", "quic fit: overtake", "quic fit: cap", "quic fit: reset in band", "quic fit: reset stream", "quic fit: max streams",
          "quic fit: datagram", "quic fit: resume", "quic fit: socket", "quic fit: batching never waits", "quic fit: credit follows what the receiver takes",
          "quic fit: cubic is selectable and carries the same traffic", "quic fit: events and another channel pass a channel that has no peer credit",
          "quic fit: a slow reader on six channels is held back and the connection stays up", "quic fit: the newest value of a latest-only key survives a lost datagram",
          "quic fit: a latest-only value that arrived is not lost when the connection ends before it was read",
          "quic fit: latest-only values the receiver has no room for are refused and arrive once it reads",
          "quic fit: a source that reads slowly is counted and reported and the stack carries on",
          "quic fit: a source that fails again and again leaves no streams behind on either side",
          "quic fit: a stream's credit grows with the path's bandwidth-delay product",
          "quic fit: without segmentation offload the traffic is the same", "quic fit: a loop that times its waits through a timer descriptor carries the same traffic")
MEMORY = "quic fit: memory stays bounded while a record far larger than it streams through"
PASSES = (
    {"tag": "plain", "rtt_ms": 0, "netem": None, "loss": 0.0, "tests": PROOFS + (MEMORY,)},
    {"tag": "rtt20", "rtt_ms": 20, "netem": ["delay", "10ms"], "loss": 0.0, "tests": PROOFS + (MEMORY,)},
    {"tag": "lossy", "rtt_ms": 20, "netem": ["delay", "10ms", "slot", "1ms", "3ms"], "loss": 1.0, "tests": PROOFS},
    {"tag": "reorder", "rtt_ms": 20, "netem": ["delay", "10ms", "2ms", "distribution", "normal"], "loss": 0.0, "tests": ("quic fit: datagram",)},
    {"tag": "shaped", "rtt_ms": 20, "netem": ["delay", "10ms", "rate", "100mbit"], "loss": 0.0, "tests": ("quic fit: the cap factor the stack is given bounds the data in flight",)},
    {"tag": "squeezed", "rtt_ms": 0, "netem": None, "tbf": ["rate", "30mbit", "burst", "70000", "latency", "60ms"], "loss": 0.0,
     "tests": ("quic fit: a send buffer that fills stalls the sender until the device drains and no packet is lost for it",
               "quic fit: an event flood leaves the data its share of the link")},
)
TIMEOUT_S = 300


def sh(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, text=True, capture_output=True)


def clear() -> None:
    sh(["sudo", "tc", "qdisc", "del", "dev", "lo", "root"])
    listing = sh(["sudo", "iptables", "-S", "INPUT"])
    for line in listing.stdout.splitlines():
        if "-m statistic" in line and "-i lo" in line and line.startswith("-A INPUT"):
            sh(["sudo", "iptables", "-D"] + line.split()[1:])


def shape(step: dict) -> None:
    clear()
    if step["netem"]:
        done = sh(["sudo", "tc", "qdisc", "replace", "dev", "lo", "root", "netem", "limit", "250000"] + step["netem"])
        if done.returncode != 0:
            raise RuntimeError("tc netem failed: " + done.stderr)
    if step.get("tbf"):
        done = sh(["sudo", "tc", "qdisc", "replace", "dev", "lo", "root", "tbf"] + step["tbf"])
        if done.returncode != 0:
            raise RuntimeError("tc tbf failed: " + done.stderr)
    if step["loss"] > 0:
        done = sh(["sudo", "iptables", "-I", "INPUT", "1", "-i", "lo", "-p", "udp", "-m", "statistic", "--mode", "random", "--probability", f"{step['loss'] / 100:.6f}", "-j", "DROP"])
        if done.returncode != 0:
            raise RuntimeError("iptables failed: " + done.stderr)


def run_one(binary: str, test: str, step: dict, log: pathlib.Path) -> bool:
    environment = dict(os.environ, DV_QUIC_TAG=step["tag"], DV_QUIC_RTT_MS=str(step["rtt_ms"]))
    process = subprocess.Popen(["taskset", "-c", "2,3", binary, f"-tc={test}"], text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=environment, start_new_session=True)
    try:
        output, _ = process.communicate(timeout=TIMEOUT_S)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        output, _ = process.communicate()
        output += "\nTIMEOUT\n"
    with log.open("a", encoding="utf-8") as handle:
        handle.write(f"== {test}\n{output}\n")
    for line in output.splitlines():
        if line.startswith("FIT "):
            print(line, flush=True)
    passed = process.returncode == 0 and re.search(r"test cases:\s+0\s+\|", output) is None
    print(f"{'PASS' if passed else 'FAIL'} [{step['tag']}] {test}", flush=True)
    if not passed:
        print(output[-3000:], flush=True)
    return passed


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    failures = 0
    try:
        for step in PASSES:
            shape(step)
            log = out / f"profile-{step['tag']}.log"
            for test in step["tests"]:
                if not run_one(args.binary, test, step, log):
                    failures += 1
            clear()
    finally:
        clear()
    print(f"failures: {failures}")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

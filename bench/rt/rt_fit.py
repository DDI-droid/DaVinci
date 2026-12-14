#!/usr/bin/env python3
"""Run the MsQuic design-fit proofs plain and under netem delay, loss and jitter on a Linux runner."""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import sys

import rt_run as rr

PASSES = (
    {"tag": "plain", "profile": None, "cap_kb": 1024},
    {"tag": "rtt20", "profile": {"name": "fit_rtt20", "rtt_ms": 20, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": None}, "cap_kb": 1024},
    {"tag": "hostile", "profile": {"name": "fit_hostile", "rtt_ms": 20, "jitter_ms": 2, "jitter_mode": "plain", "loss_pct": 1.0, "rate_kbit": None}, "cap_kb": 1024},
)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--certificate", required=True)
    parser.add_argument("--private-key", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--tests", default="sched,overtake,reset,datagram,resume,socket")
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    failures = 0
    rr.clear_network()
    try:
        for step in PASSES:
            profile = step["profile"]
            if profile is not None:
                rr.configure_network(profile, out / f"fit-{step['tag']}-net.txt")
            command = ["taskset", "-c", "2,3", args.binary, "--cert", args.certificate, "--key", args.private_key, "--tag", step["tag"],
                       "--rtt-ms", str(profile["rtt_ms"] if profile else 0), "--cap-kb", str(step["cap_kb"]), "--tests", args.tests]
            done = subprocess.run(command, text=True, capture_output=True, timeout=1500, check=False)
            (out / f"fit-{step['tag']}.log").write_text(done.stdout + "\n--- stderr ---\n" + done.stderr, encoding="utf-8")
            print(done.stdout, flush=True)
            if done.returncode != 0:
                failures += 1
                print(f"pass {step['tag']} exit code {done.returncode}\n{done.stderr[-600:]}", flush=True)
            rr.clear_network()
    finally:
        rr.clear_network()
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Run the design-fit proofs of one library plain and under netem delay, loss and jitter on a Linux runner."""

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
TESTS = ("sched", "overtake", "reset", "datagram", "resume", "socket")
TEST_TIMEOUT_S = 240


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--certificate", required=True)
    parser.add_argument("--private-key", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--tests", default=",".join(TESTS))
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
            for test in args.tests.split(","):
                command = ["taskset", "-c", "2,3", args.binary, "--cert", args.certificate, "--key", args.private_key, "--tag", step["tag"],
                           "--rtt-ms", str(profile["rtt_ms"] if profile else 0), "--cap-kb", str(step["cap_kb"]), "--tests", test]
                try:
                    done = subprocess.run(command, text=True, capture_output=True, timeout=TEST_TIMEOUT_S, check=False)
                    stdout, stderr, code = done.stdout, done.stderr, done.returncode
                except subprocess.TimeoutExpired as exc:
                    stdout = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
                    stderr = exc.stderr.decode() if isinstance(exc.stderr, bytes) else (exc.stderr or "")
                    code = -1
                    stdout += f"FIT [{step['tag']}] {test} TIMEOUT after {TEST_TIMEOUT_S} s\n"
                    subprocess.run(["pkill", "-KILL", "-f", args.binary], check=False)
                with (out / f"fit-{step['tag']}.log").open("a", encoding="utf-8") as log:
                    log.write(stdout + "\n--- stderr ---\n" + stderr[-2000:] + "\n")
                print(stdout, flush=True)
                if code != 0:
                    failures += 1
                    print(f"[{step['tag']}] {test} exit code {code}\n{stderr[-400:]}", flush=True)
            rr.clear_network()
    finally:
        rr.clear_network()
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

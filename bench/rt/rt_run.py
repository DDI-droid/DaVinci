#!/usr/bin/env python3
"""Run the R11b same-library event-delay matrix on a GitHub-hosted Linux runner."""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import time
from typing import Any

PORT = 4455
FULL_BULK_BYTES = 256 * 1024 * 1024
UNSHAPED_QUEUE_PACKETS = 250000
SHAPED_QUEUE_PACKETS = 1000
WARMUP_S = 0.5
BASELINE_S = 3.0
CONGESTION_CONTROLLERS = ("cubic", "bbr")

PROFILES = (
    {"name": "rtt10_loss0", "rtt_ms": 10, "jitter_ms": 1, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt10_loss1", "rtt_ms": 10, "jitter_ms": 1, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt50_loss0", "rtt_ms": 50, "jitter_ms": 2, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt50_loss1", "rtt_ms": 50, "jitter_ms": 2, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt150_loss0", "rtt_ms": 150, "jitter_ms": 5, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt150_loss1", "rtt_ms": 150, "jitter_ms": 5, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "shaped50_rtt50", "rtt_ms": 50, "jitter_ms": 2, "loss_pct": 0.1, "rate_kbit": 50000, "cap_s": 60},
    {"name": "shaped50_rtt150", "rtt_ms": 150, "jitter_ms": 5, "loss_pct": 0.1, "rate_kbit": 50000, "cap_s": 60},
    {"name": "heavy_rtt150", "rtt_ms": 150, "jitter_ms": 30, "loss_pct": 5.0, "rate_kbit": None, "cap_s": 40, "bulk_bytes": 64 * 1024 * 1024},
)
SMOKE_PROFILES = ("rtt10_loss0", "rtt150_loss1", "heavy_rtt150")


def sh(command: list[str], check: bool = False) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, text=True, capture_output=True, check=check)


def clear_network() -> None:
    sh(["sudo", "tc", "qdisc", "del", "dev", "lo", "root"])
    listing = sh(["sudo", "iptables", "-S", "INPUT"])
    for line in listing.stdout.splitlines():
        if "-m statistic" in line and "-i lo" in line and line.startswith("-A INPUT"):
            sh(["sudo", "iptables", "-D"] + line.split()[1:])


def configure_network(profile: dict[str, Any], log_path: pathlib.Path) -> str:
    clear_network()
    loss_pct = profile["loss_pct"]
    method = "none"
    log = ""
    if loss_pct > 0:
        rule = ["sudo", "iptables", "-I", "INPUT", "1", "-i", "lo", "-p", "udp", "-m", "statistic", "--mode", "random", "--probability", f"{loss_pct / 100:.6f}", "-j", "DROP"]
        done = sh(rule)
        log += "$ " + " ".join(rule) + "\n" + done.stdout + done.stderr
        method = "iptables-per-packet" if done.returncode == 0 else "netem-per-skb"
    delay = f"{profile['rtt_ms'] / 2:g}ms"
    limit = SHAPED_QUEUE_PACKETS if profile["rate_kbit"] else UNSHAPED_QUEUE_PACKETS
    command = ["sudo", "tc", "qdisc", "replace", "dev", "lo", "root", "netem", "limit", str(limit), "delay", delay]
    if profile["jitter_ms"]:
        command += [f"{profile['jitter_ms']:g}ms", "distribution", "normal"]
    if method == "netem-per-skb":
        command += ["loss", "random", f"{loss_pct:g}%"]
    if profile["rate_kbit"]:
        command += ["rate", f"{profile['rate_kbit']}kbit"]
    done = sh(command)
    log += "$ " + " ".join(command) + "\n" + done.stdout + done.stderr
    log_path.write_text(log, encoding="utf-8")
    if done.returncode != 0:
        raise RuntimeError("tc netem setup failed: " + done.stderr.strip())
    return method


def loss_rule_packets() -> int:
    listing = sh(["sudo", "iptables", "-L", "INPUT", "-v", "-n", "-x"])
    for line in listing.stdout.splitlines():
        if "statistic" in line and "DROP" in line:
            fields = line.split()
            if fields and fields[0].isdigit():
                return int(fields[0])
    return -1


def quantile(values: list[int], q: float) -> float:
    if not values:
        return -1.0
    ordered = sorted(values)
    index = max(1, min(len(ordered), math.ceil(q * len(ordered))))
    return float(ordered[index - 1])


def read_samples(path: pathlib.Path) -> tuple[list[int], list[int]]:
    base: list[int] = []
    load: list[int] = []
    if not path.exists():
        return base, load
    for line in path.read_text(encoding="utf-8").splitlines():
        parts = line.split(",")
        if len(parts) != 2:
            continue
        (base if parts[0] == "0" else load).append(int(parts[1]))
    return base, load


def last_json(text: str, prefix: str) -> dict[str, Any] | None:
    found = None
    for line in text.splitlines():
        if line.startswith(prefix + " "):
            try:
                found = json.loads(line[len(prefix) + 1:])
            except json.JSONDecodeError:
                found = None
    return found


def stop(process: subprocess.Popen[str]) -> None:
    if process.poll() is None:
        try:
            os.killpg(process.pid, signal.SIGTERM)
        except ProcessLookupError:
            return
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass


def run_one(args: argparse.Namespace, cc: str, profile: dict[str, Any], rep: int, out: pathlib.Path) -> dict[str, Any]:
    label = f"{args.lib}-{args.arch}-{cc}-{profile['name']}-r{rep}"
    method = configure_network(profile, out / f"{label}-net.txt")
    bulk_bytes = args.bulk_bytes or profile.get("bulk_bytes", FULL_BULK_BYTES)
    cap_s = args.cap_s or profile["cap_s"]
    samples = out / f"{label}.csv"
    common = ["--port", str(PORT), "--cc", cc]
    server_cmd = [str(args.binary), "--role", "server", "--duty", "receiver", "--cert", str(args.certificate), "--key", str(args.private_key)] + common
    client_cmd = [str(args.binary), "--role", "client", "--duty", "sender", "--host", "127.0.0.1", "--bulk-bytes", str(bulk_bytes), "--cap-seconds", str(cap_s), "--samples", str(samples), "--warmup", str(WARMUP_S), "--baseline", str(BASELINE_S)] + common
    server_log = (out / f"{label}-server.log").open("w", encoding="utf-8")
    server = subprocess.Popen(server_cmd, text=True, stdout=server_log, stderr=subprocess.STDOUT, start_new_session=True)
    started = time.monotonic()
    while time.monotonic() - started < 10:
        server_log.flush()
        if "LISTENING" in (out / f"{label}-server.log").read_text(encoding="utf-8"):
            break
        if server.poll() is not None:
            break
        time.sleep(0.05)
    time.sleep(0.3)
    record: dict[str, Any] = {
        "lib": args.lib, "arch": args.arch, "cc": cc, "profile": profile["name"], "rep": rep,
        "rtt_ms": profile["rtt_ms"], "jitter_ms": profile["jitter_ms"], "loss_pct": profile["loss_pct"],
        "rate_kbit": profile["rate_kbit"], "loss_method": method, "bulk_target_bytes": bulk_bytes, "cap_s": cap_s,
    }
    budget = WARMUP_S + BASELINE_S + cap_s + 25
    client_out = ""
    client_rc = None
    try:
        client = subprocess.run(client_cmd, text=True, capture_output=True, timeout=budget, check=False)
        client_out = client.stdout
        client_rc = client.returncode
        (out / f"{label}-client.log").write_text(client.stdout + "\n--- stderr ---\n" + client.stderr, encoding="utf-8")
        record["client_stderr_tail"] = client.stderr[-400:]
    except subprocess.TimeoutExpired as exc:
        client_out = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        record["client_timeout"] = True
    record["client_rc"] = client_rc
    record["loss_rule_packets"] = loss_rule_packets()
    try:
        server.wait(timeout=8)
    except subprocess.TimeoutExpired:
        stop(server)
    server_log.close()
    server_text = (out / f"{label}-server.log").read_text(encoding="utf-8")
    result = last_json(client_out, "RESULT") or {}
    receiver = last_json(server_text, "RECEIVER") or {}
    base, load = read_samples(samples)
    base_p50, base_p99 = quantile(base, 0.5), quantile(base, 0.99)
    load_p50, load_p99 = quantile(load, 0.5), quantile(load, 0.99)
    bulk = result.get("bulk_bytes", 0)
    kib = bulk / 1024.0 if bulk else 0.0
    error_text = " ".join(str(result.get(k, "")) for k in ("connection_error",)) + " " + str(receiver.get("connection_error", ""))
    codes = [result.get("local_error", 0), result.get("remote_error", 0), receiver.get("local_error", 0), receiver.get("remote_error", 0)]
    internal = bool(re.search(r"transport error code 1\b", error_text)) or (result.get("completed") is not True and 1 in codes)
    record.update({
        "completed": result.get("completed"), "bulk_bytes": bulk, "bulk_s": result.get("bulk_s"),
        "goodput_mbit_s": result.get("goodput_mbit_s"),
        "sender_cpu_us_per_kib": (result.get("sender_cpu_ns", 0) / 1000.0 / kib) if kib else None,
        "receiver_cpu_us_per_kib": (result.get("receiver_cpu_ns", 0) / 1000.0 / kib) if kib else None,
        "events_baseline": len(base), "events_loaded": len(load),
        "base_p50_us": base_p50, "base_p99_us": base_p99, "load_p50_us": load_p50, "load_p99_us": load_p99,
        "added_p50_us": load_p50 - base_p50 if base and load else None,
        "added_p99_us": load_p99 - base_p99 if base and load else None,
        "internal_error": internal,
        "connection_error": (str(result.get("connection_error", "")) or str(receiver.get("connection_error", ""))),
        "local_error": codes[0], "remote_error": codes[1],
        "receiver_local_error": codes[2], "receiver_remote_error": codes[3],
        "receiver_bulk_bytes": receiver.get("bulk_bytes"), "receiver_done": receiver.get("done"),
    })
    (out / f"{label}.json").write_text(json.dumps(record, indent=1), encoding="utf-8")
    print(f"{label}: completed={record['completed']} goodput={record['goodput_mbit_s']} Mbit/s added p50={record['added_p50_us']} p99={record['added_p99_us']} us internal_error={internal} err={record['connection_error']!r}", flush=True)
    return record


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--lib", required=True)
    parser.add_argument("--arch", required=True)
    parser.add_argument("--binary", required=True)
    parser.add_argument("--certificate", required=True)
    parser.add_argument("--private-key", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--reps", type=int, default=3)
    parser.add_argument("--smoke", action="store_true")
    parser.add_argument("--only-profile", default="")
    parser.add_argument("--bulk-bytes", type=int, default=0)
    parser.add_argument("--cap-s", type=float, default=0)
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    profiles = [p for p in PROFILES if (not args.smoke or p["name"] in SMOKE_PROFILES) and (not args.only_profile or p["name"] == args.only_profile)]
    ccs = ("cubic",) if args.smoke else CONGESTION_CONTROLLERS
    reps = 1 if args.smoke else args.reps
    if args.smoke:
        args.bulk_bytes = args.bulk_bytes or 32 * 1024 * 1024
        args.cap_s = args.cap_s or 12
    if shutil.which("sudo") is None or shutil.which("tc") is None:
        print("sudo and tc are required", file=sys.stderr)
        return 2
    clear_network()
    failures = 0
    try:
        for rep in range(1, reps + 1):
            for profile in profiles:
                for cc in ccs:
                    record = run_one(args, cc, profile, rep, out)
                    if record["completed"] is None:
                        failures += 1
    finally:
        clear_network()
    print(f"runs without a result line: {failures}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""R11c diagnostics: each library's own perf tool against the R11b harness on the same netem profiles."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import resource
import signal
import subprocess
import sys
import time
from typing import Any

import rt_run as rr

PROFILES = {
    "rtt0": {"name": "rtt0", "rtt_ms": 0, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 20},
    "rtt10_j0": {"name": "rtt10_j0", "rtt_ms": 10, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 20},
    "rtt10_j1": {"name": "rtt10_j1", "rtt_ms": 10, "jitter_ms": 1, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 20},
    "paced50": {"name": "paced50", "rtt_ms": 50, "jitter_ms": 2, "loss_pct": 0.1, "rate_kbit": 50000, "cap_s": 30},
    "l150_j0": {"name": "l150_j0", "rtt_ms": 150, "jitter_ms": 0, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 12},
    "l150_j5": {"name": "l150_j5", "rtt_ms": 150, "jitter_ms": 5, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 12},
    "r1_rtt10": {"name": "r1_rtt10", "rtt_ms": 10, "jitter_ms": 0, "jitter_mode": "reorder1", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 20},
    "r1_l150": {"name": "r1_l150", "rtt_ms": 150, "jitter_ms": 0, "jitter_mode": "reorder1", "loss_pct": 1.0, "rate_kbit": None, "cap_s": 12},
    "n150_j0": {"name": "n150_j0", "rtt_ms": 150, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 12},
    "n150_j5": {"name": "n150_j5", "rtt_ms": 150, "jitter_ms": 5, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 12},
}
APP_VARIANTS = (
    ("default", ""),
    ("exec-maxtput", "--exec maxtput"),
    ("send-buffering", "--send-buffering 1"),
    ("ideal-x4", "--ideal-mult 4"),
    ("chunk-256k", "--chunk 262144"),
    ("all-three", "--exec maxtput --ideal-mult 4 --chunk 262144"),
)
PORT = 4433


def cpu_children() -> float:
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def stop_group(process: subprocess.Popen[str]) -> None:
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
            process.wait()


def timed_pair(server_cmd: list[str], client_cmd: list[str], timeout: float, log: pathlib.Path) -> dict[str, Any]:
    server = subprocess.Popen(server_cmd, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
    time.sleep(1.0)
    before = cpu_children()
    started = time.monotonic()
    timed_out = False
    try:
        client = subprocess.run(client_cmd, text=True, capture_output=True, timeout=timeout, check=False)
        out, err, rc = client.stdout, client.stderr, client.returncode
    except subprocess.TimeoutExpired as exc:
        out = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        err, rc, timed_out = "", -1, True
    wall = time.monotonic() - started
    client_cpu = cpu_children() - before
    mid = cpu_children()
    stop_group(server)
    server_cpu = cpu_children() - mid
    log.write_text(" ".join(client_cmd) + "\n" + out + "\n--- stderr ---\n" + err, encoding="utf-8")
    return {"rc": rc, "wall_s": wall, "client_cpu_s": client_cpu, "server_cpu_s": server_cpu, "timed_out": timed_out, "stdout": out[-2000:]}


def secnetperf(binary: str, profile: dict[str, Any], direction: str, out: pathlib.Path, exec_mode: str = "maxtput", seconds: int = 3) -> dict[str, Any]:
    server_cmd = [binary, f"-port:{PORT}", "-exec:lowlat", "-cc:cubic"]
    client_cmd = [binary, "-target:127.0.0.1", "-ip:4", "-threads:1", "-cc:cubic", f"-exec:{exec_mode}", f"-{direction}:{seconds}s", "-ptput:1", f"-port:{PORT}"]
    result = timed_pair(server_cmd, client_cmd, 40 + seconds, out / f"secnetperf-{exec_mode}-{profile['name']}-{direction}.log")
    rates = re.findall(r"(\d+)\s*kbps", result["stdout"])
    result["secnetperf_mbit_s"] = int(rates[-1]) / 1000.0 if rates else None
    return result


def quicperf(binary: str, cert: str, key: str, profile: dict[str, Any], cc: str, direction: str, size: int, out: pathlib.Path) -> dict[str, Any]:
    server_cmd = [binary, "-p", str(PORT), "-a", "perf", "-G", cc, "-c", cert, "-k", key]
    scenario = f"*1:{size}:397;" if direction == "up" else f"*1:397:{size};"
    client_cmd = [binary, "-a", "perf", "-G", cc, "-n", "localhost", "127.0.0.1", str(PORT), scenario]
    result = timed_pair(server_cmd, client_cmd, 90, out / f"quicperf-{profile['name']}-{cc}-{direction}.log")
    result["size"] = size
    result["wall_mbit_s"] = size * 8 / result["wall_s"] / 1e6 if result["wall_s"] > 0 else None
    result["client_us_per_kib"] = result["client_cpu_s"] * 1e6 / (size / 1024.0)
    result["server_us_per_kib"] = result["server_cpu_s"] * 1e6 / (size / 1024.0)
    return result


def app_run(args: argparse.Namespace, lib: str, binary: str, profile: dict[str, Any], config: str, extra: str, bulk: int, out: pathlib.Path) -> dict[str, Any]:
    ns = argparse.Namespace(lib=lib, arch=args.arch, binary=binary, server_binary="", client_binary="", client_prefix="", client_extra="", app_extra=extra,
                            pin="", bulk_bytes=bulk, cap_s=profile["cap_s"], certificate=args.certificate, private_key=args.private_key)
    return rr.run_one(ns, config, profile, 1, out)


def strace_summary(binary: str, profile: dict[str, Any], cc: str, args: argparse.Namespace, out: pathlib.Path, tag: str) -> str:
    rr.configure_network(profile, out / f"strace-{tag}-net.txt")
    common = ["--port", str(PORT + 1), "--cc", cc]
    server = subprocess.Popen([binary, "--role", "server", "--duty", "receiver", "--cert", args.certificate, "--key", args.private_key] + common,
                              text=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
    time.sleep(1.0)
    summary = out / f"strace-{tag}.txt"
    cmd = ["strace", "-f", "-c", "-o", str(summary), binary, "--role", "client", "--duty", "sender", "--host", "127.0.0.1",
           "--bulk-bytes", str(24 << 20), "--cap-seconds", "10", "--warmup", "0.5", "--baseline", "1"] + common
    subprocess.run(cmd, text=True, capture_output=True, timeout=60, check=False)
    stop_group(server)
    return summary.read_text(encoding="utf-8")[:3000] if summary.exists() else "no strace output"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", required=True)
    parser.add_argument("--rt-msquic", required=True)
    parser.add_argument("--rt-picoquic", required=True)
    parser.add_argument("--secnetperf", required=True)
    parser.add_argument("--picoquicdemo", required=True)
    parser.add_argument("--rt-msquic-tolerant", default="")
    parser.add_argument("--certificate", required=True)
    parser.add_argument("--private-key", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    results: dict[str, Any] = {"arch": args.arch, "msquic": {}, "picoquic": {}, "strace": {}}
    rr.clear_network()

    def attempt(bucket: dict[str, Any], key: str, fn) -> None:
        try:
            bucket[key] = fn()
        except Exception as exc:
            bucket[key] = {"error": repr(exc)}
        print(key, json.dumps(bucket[key])[:400], flush=True)
        (out / "diag.json").write_text(json.dumps(results, indent=1), encoding="utf-8")

    try:
        for pname in ("rtt0", "rtt10_j0", "rtt10_j1"):
            profile = PROFILES[pname]
            rr.configure_network(profile, out / f"net-{pname}.txt")
            for direction in ("up", "down"):
                attempt(results["msquic"], f"secnetperf-{pname}-{direction}", lambda: secnetperf(args.secnetperf, profile, direction, out))
            attempt(results["msquic"], f"secnetperf-lowlat-{pname}-up", lambda: secnetperf(args.secnetperf, profile, "up", out, "lowlat"))
            for vname, extra in APP_VARIANTS:
                attempt(results["msquic"], f"app-{vname}-{pname}", lambda: {k: v for k, v in app_run(args, "diag-msquic", args.rt_msquic, profile, "cubic", extra, 512 << 20, out).items() if k in ("goodput_mbit_s", "completed", "sender_cpu_us_per_kib", "receiver_cpu_us_per_kib", "load_p50_us", "load_p99_us", "client_stderr_tail")})
        for pname, size in (("rtt10_j0", 256 << 20), ("rtt10_j1", 512 << 20), ("paced50", 48 << 20)):
            profile = PROFILES[pname]
            rr.configure_network(profile, out / f"net-quicperf-{pname}.txt")
            for cc in ("cubic", "bbr"):
                attempt(results["picoquic"], f"quicperf-{pname}-{cc}", lambda: quicperf(args.picoquicdemo, args.certificate, args.private_key, profile, cc, "up", size, out))
                attempt(results["picoquic"], f"app-{pname}-{cc}", lambda: {k: v for k, v in app_run(args, "diag-picoquic", args.rt_picoquic, profile, cc, "", size, out).items() if k in ("goodput_mbit_s", "completed", "sender_cpu_us_per_kib", "receiver_cpu_us_per_kib", "load_p50_us", "load_p99_us")})
        if args.rt_msquic_tolerant and pathlib.Path(args.rt_msquic_tolerant).exists():
            for pname in ("rtt10_j1", "r1_rtt10", "r1_l150", "l150_j5"):
                for tag, binary in (("stock", args.rt_msquic), ("tolerant", args.rt_msquic_tolerant)):
                    attempt(results["msquic"], f"reorder-{tag}-{pname}", lambda: {k: v for k, v in app_run(args, f"diag-msquic-{tag}", binary, PROFILES[pname], "cubic", "", 128 << 20, out).items() if k in ("goodput_mbit_s", "completed", "sender_cpu_us_per_kib", "load_p50_us", "load_p99_us", "client_stderr_tail")})
        for pname in ("n150_j0", "n150_j5", "l150_j0", "l150_j5"):
            profile = PROFILES[pname]
            rr.configure_network(profile, out / f"net-{pname}.txt")
            attempt(results["msquic"], f"secnetperf-{pname}-up", lambda: secnetperf(args.secnetperf, profile, "up", out, "maxtput", 10))
            attempt(results["msquic"], f"app-{pname}", lambda: {k: v for k, v in app_run(args, "diag-msquic", args.rt_msquic, profile, "cubic", "", 64 << 20, out).items() if k in ("goodput_mbit_s", "completed", "sender_cpu_us_per_kib", "load_p50_us", "load_p99_us", "client_stderr_tail")})
            attempt(results["picoquic"], f"app-{pname}", lambda: {k: v for k, v in app_run(args, "diag-picoquic", args.rt_picoquic, profile, "cubic", "", 64 << 20, out).items() if k in ("goodput_mbit_s", "completed", "sender_cpu_us_per_kib", "load_p50_us", "load_p99_us")})
        for pname, size in (("rtt10_j1", 256 << 20), ("paced50", 32 << 20)):
            rr.configure_network(PROFILES[pname], out / f"net-nogso-{pname}.txt")
            for cc in ("cubic", "bbr"):
                attempt(results["picoquic"], f"app-nogso-{pname}-{cc}", lambda: {k: v for k, v in app_run(args, "diag-picoquic", args.rt_picoquic, PROFILES[pname], cc, "--no-gso 1", size, out).items() if k in ("goodput_mbit_s", "completed", "sender_cpu_us_per_kib", "load_p50_us", "load_p99_us")})
        profile = PROFILES["paced50"]
        attempt(results["strace"], "picoquic-paced50", lambda: strace_summary(args.rt_picoquic, profile, "cubic", args, out, "picoquic-paced50"))
        attempt(results["strace"], "msquic-paced50", lambda: strace_summary(args.rt_msquic, profile, "cubic", args, out, "msquic-paced50"))
    finally:
        rr.clear_network()
    return 0


if __name__ == "__main__":
    sys.exit(main())

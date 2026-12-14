#!/usr/bin/env python3
"""Run the R11b same-library event-delay matrix on a GitHub-hosted Linux runner."""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import re
import shlex
import shutil
import signal
import subprocess
import sys
import threading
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
    {"name": "rtt10_loss0", "rtt_ms": 10, "jitter_ms": 1, "jitter_mode": "slot", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt10_loss1", "rtt_ms": 10, "jitter_ms": 1, "jitter_mode": "slot", "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt50_loss0", "rtt_ms": 50, "jitter_ms": 2, "jitter_mode": "slot", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt50_loss1", "rtt_ms": 50, "jitter_ms": 2, "jitter_mode": "slot", "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt150_loss0", "rtt_ms": 150, "jitter_ms": 5, "jitter_mode": "slot", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt150_loss1", "rtt_ms": 150, "jitter_ms": 5, "jitter_mode": "slot", "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "shaped50_rtt50", "rtt_ms": 50, "jitter_ms": 2, "loss_pct": 0.1, "rate_kbit": 50000, "cap_s": 60},
    {"name": "shaped50_rtt150", "rtt_ms": 150, "jitter_ms": 5, "loss_pct": 0.1, "rate_kbit": 50000, "cap_s": 60},
    {"name": "heavy_rtt150", "rtt_ms": 150, "jitter_ms": 30, "jitter_mode": "slot", "loss_pct": 5.0, "rate_kbit": None, "cap_s": 40, "bulk_bytes": 64 * 1024 * 1024},
    {"name": "reorder_rtt10", "rtt_ms": 10, "jitter_ms": 1, "jitter_mode": "plain", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorder_rtt150_loss1", "rtt_ms": 150, "jitter_ms": 5, "jitter_mode": "plain", "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorderm_rtt10", "rtt_ms": 10, "jitter_ms": 0, "jitter_mode": "mild", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorderm_rtt50", "rtt_ms": 50, "jitter_ms": 0, "jitter_mode": "mild", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorderm_rtt150", "rtt_ms": 150, "jitter_ms": 0, "jitter_mode": "mild", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorderm3_rtt50", "rtt_ms": 50, "jitter_ms": 0, "jitter_mode": "mild", "stage1": "3us", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorderm10_rtt50", "rtt_ms": 50, "jitter_ms": 0, "jitter_mode": "mild", "stage1": "10us", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorderm1_rtt50", "rtt_ms": 50, "jitter_ms": 0, "jitter_mode": "mild", "stage1": "1us", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorder1_rtt10", "rtt_ms": 10, "jitter_ms": 0, "jitter_mode": "reorder1", "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "reorder1_rtt150_loss1", "rtt_ms": 150, "jitter_ms": 0, "jitter_mode": "reorder1", "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt10_j0", "rtt_ms": 10, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt50_j0", "rtt_ms": 50, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt10_loss1_j0", "rtt_ms": 10, "jitter_ms": 0, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt50_loss1_j0", "rtt_ms": 50, "jitter_ms": 0, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt150_loss1_j0", "rtt_ms": 150, "jitter_ms": 0, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
    {"name": "rtt150_loss0_j0", "rtt_ms": 150, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "down_rtt150_loss0", "rtt_ms": 150, "jitter_ms": 5, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30, "direction": "down"},
    {"name": "down_reorder_rtt50", "rtt_ms": 50, "jitter_ms": 25, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30, "direction": "down"},
    {"name": "down_heavy_rtt150", "rtt_ms": 150, "jitter_ms": 30, "loss_pct": 5.0, "rate_kbit": None, "cap_s": 40, "bulk_bytes": 64 * 1024 * 1024, "direction": "down"},
)
SMOKE_PROFILES = ("rtt10_loss0", "rtt150_loss1", "heavy_rtt150", "down_reorder_rtt50")
APPLE_PROFILES = (
    {"name": "mac_open", "rtt_ms": 0, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": None, "cap_s": 30},
    {"name": "mac_rtt50_50mbit", "rtt_ms": 50, "jitter_ms": 0, "loss_pct": 0.0, "rate_kbit": 50000, "cap_s": 40},
    {"name": "mac_rtt50_loss1", "rtt_ms": 50, "jitter_ms": 0, "loss_pct": 1.0, "rate_kbit": None, "cap_s": 30},
)
SHAPE = {"mode": "linux", "topology": "lo"}
NS_CLIENT, NS_SERVER = "rtc", "rts"
IF_CLIENT, IF_SERVER = "vc", "vs"
IP_CLIENT, IP_SERVER = "10.77.0.1", "10.77.0.2"


def sh(command: list[str], check: bool = False) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, text=True, capture_output=True, check=check)


def clear_pf() -> None:
    sh(["sudo", "pfctl", "-d"])
    sh(["sudo", "dnctl", "-q", "flush"])


def configure_pf(profile: dict[str, Any], log_path: pathlib.Path) -> str:
    clear_pf()
    if profile["rtt_ms"] == 0 and not profile["rate_kbit"] and not profile["loss_pct"]:
        log_path.write_text("no shaping for this profile\n", encoding="utf-8")
        return "none"
    log = ""
    one_way = f"{profile['rtt_ms'] / 2:g}"
    forward = ["sudo", "dnctl", "pipe", "1", "config"]
    if profile["rate_kbit"]:
        forward += ["bw", f"{profile['rate_kbit']}Kbit/s"]
    forward += ["delay", one_way]
    if profile["loss_pct"]:
        forward += ["plr", f"{profile['loss_pct'] / 100:.6f}"]
    forward += ["queue", "100"]
    backward = ["sudo", "dnctl", "pipe", "2", "config", "delay", one_way, "queue", "100"]
    rules = (
        f"dummynet in quick on lo0 proto udp from any to any port {PORT} pipe 1\n"
        f"dummynet in quick on lo0 proto udp from any port {PORT} to any pipe 2\n"
    )
    rule_file = log_path.with_suffix(".pf")
    rule_file.write_text(rules, encoding="utf-8")
    for command in (forward, backward, ["sudo", "pfctl", "-E"], ["sudo", "pfctl", "-f", str(rule_file)]):
        done = sh(command)
        log += "$ " + " ".join(command) + "\n" + done.stdout + done.stderr
        if done.returncode != 0:
            log_path.write_text(log, encoding="utf-8")
            raise RuntimeError("pf or dummynet setup failed: " + done.stderr.strip())
    log_path.write_text(log, encoding="utf-8")
    return "pf-dummynet"


def ns_prefix(ns: str) -> list[str]:
    return ["sudo", "ip", "netns", "exec", ns]


def teardown_veth() -> None:
    for ns in (NS_CLIENT, NS_SERVER):
        sh(["sudo", "ip", "netns", "del", ns])


def setup_veth(profile: dict[str, Any], log_path: pathlib.Path) -> str:
    teardown_veth()
    log = ""
    method = "none"

    def run(command: list[str]) -> subprocess.CompletedProcess[str]:
        nonlocal log
        done = sh(command)
        log += "$ " + " ".join(command) + "\n" + done.stdout + done.stderr
        return done

    steps = [["sudo", "ip", "netns", "add", NS_CLIENT], ["sudo", "ip", "netns", "add", NS_SERVER],
             ["sudo", "ip", "link", "add", IF_CLIENT, "type", "veth", "peer", "name", IF_SERVER],
             ["sudo", "ip", "link", "set", IF_CLIENT, "netns", NS_CLIENT], ["sudo", "ip", "link", "set", IF_SERVER, "netns", NS_SERVER]]
    for step in steps:
        if run(step).returncode != 0:
            log_path.write_text(log, encoding="utf-8")
            raise RuntimeError("veth setup failed: " + log[-300:])
    delay = f"{profile['rtt_ms'] / 2:g}ms"
    limit = SHAPED_QUEUE_PACKETS if profile["rate_kbit"] else UNSHAPED_QUEUE_PACKETS
    netem = ["tc", "qdisc", "add", "dev", "IFACE", "root", "netem", "limit", str(limit), "delay", delay]
    mode = profile.get("jitter_mode", "plain")
    if profile["jitter_ms"]:
        if mode == "slot":
            netem += ["slot", f"{profile['jitter_ms'] * 500:g}us", f"{profile['jitter_ms'] * 1500:g}us"]
        else:
            netem += [f"{profile['jitter_ms']:g}ms", "distribution", "normal"]
    if profile["rate_kbit"]:
        netem += ["rate", f"{profile['rate_kbit']}kbit"]
    for ns, iface, address in ((NS_CLIENT, IF_CLIENT, IP_CLIENT), (NS_SERVER, IF_SERVER, IP_SERVER)):
        commands = [["ip", "addr", "add", f"{address}/24", "dev", iface], ["ip", "link", "set", iface, "up"], ["ip", "link", "set", "lo", "up"],
                    ["ethtool", "-K", iface, "gso", "off", "tso", "off", "gro", "off"],
                    ["sysctl", "-w", "net.core.rmem_max=33554432", "net.core.wmem_max=33554432"],
                    [part if part != "IFACE" else iface for part in netem]]
        if profile["loss_pct"] > 0:
            commands.append(["iptables", "-I", "INPUT", "1", "-i", iface, "-p", "udp", "-m", "statistic", "--mode", "random", "--probability", f"{profile['loss_pct'] / 100:.6f}", "-j", "DROP"])
            method = "iptables-per-packet"
        for command in commands:
            if run(ns_prefix(ns) + command).returncode != 0 and command[0] != "ethtool":
                log_path.write_text(log, encoding="utf-8")
                raise RuntimeError("veth namespace setup failed: " + log[-300:])
    log_path.write_text(log, encoding="utf-8")
    return method


def veth_counters() -> dict[str, int]:
    totals: dict[str, int] = {}
    for ns in (NS_CLIENT, NS_SERVER):
        text = sh(ns_prefix(ns) + ["cat", "/proc/net/snmp"]).stdout
        lines = [line.split() for line in text.splitlines() if line.startswith("Udp:")]
        if len(lines) >= 2:
            for name, value in zip(lines[0][1:], lines[1][1:]):
                totals[name] = totals.get(name, 0) + int(value)
    return totals


def veth_loss_packets() -> int:
    total = 0
    for ns in (NS_CLIENT, NS_SERVER):
        for line in sh(ns_prefix(ns) + ["iptables", "-L", "INPUT", "-v", "-n", "-x"]).stdout.splitlines():
            fields = line.split()
            if "statistic" in line and "DROP" in line and fields and fields[0].isdigit():
                total += int(fields[0])
    return total


def sample_backlog(stop_event: threading.Event, samples: list[tuple[float, int, int]]) -> None:
    started = time.monotonic()
    while not stop_event.is_set():
        text = sh(ns_prefix(NS_CLIENT) + ["tc", "-s", "qdisc", "show", "dev", IF_CLIENT]).stdout
        found = re.search(r"backlog (\d+)b (\d+)p", text)
        dropped = re.search(r"dropped (\d+)", text)
        if found:
            samples.append((time.monotonic() - started, int(found.group(1)), int(dropped.group(1)) if dropped else 0))
        stop_event.wait(0.25)


def clear_network() -> None:
    if SHAPE["mode"] == "pf":
        clear_pf()
        return
    if SHAPE["mode"] == "none":
        return
    if SHAPE["topology"] == "veth":
        teardown_veth()
        return
    sh(["sudo", "tc", "qdisc", "del", "dev", "lo", "root"])
    listing = sh(["sudo", "iptables", "-S", "INPUT"])
    for line in listing.stdout.splitlines():
        if "-m statistic" in line and "-i lo" in line and line.startswith("-A INPUT"):
            sh(["sudo", "iptables", "-D"] + line.split()[1:])


def configure_network(profile: dict[str, Any], log_path: pathlib.Path) -> str:
    if SHAPE["mode"] == "none":
        log_path.write_text("shaping disabled\n", encoding="utf-8")
        return "none"
    if SHAPE["mode"] == "pf":
        return configure_pf(profile, log_path)
    if SHAPE["topology"] == "veth":
        return setup_veth(profile, log_path)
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
    mode = profile.get("jitter_mode", "plain")
    if mode == "mild":
        first = ["sudo", "tc", "qdisc", "replace", "dev", "lo", "root", "handle", "1:", "netem", "limit", str(limit), "delay", profile.get("stage1", "30us"), "reorder", "1%", "0%"]
        second = ["sudo", "tc", "qdisc", "add", "dev", "lo", "parent", "1:1", "handle", "2:", "netem", "limit", str(limit), "delay", delay]
        for step in (first, second):
            done = sh(step)
            log += "$ " + " ".join(step) + "\n" + done.stdout + done.stderr
            if done.returncode != 0:
                log_path.write_text(log, encoding="utf-8")
                raise RuntimeError("tc netem chain setup failed: " + done.stderr.strip())
        log_path.write_text(log, encoding="utf-8")
        return method
    if profile["jitter_ms"]:
        if mode == "slot":
            command += ["slot", f"{profile['jitter_ms'] * 500:g}us", f"{profile['jitter_ms'] * 1500:g}us"]
        else:
            command += [f"{profile['jitter_ms']:g}ms", "distribution", "normal"]
    if mode == "reorder1":
        command += ["reorder", "1%", "0%"]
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
    if SHAPE["mode"] != "linux":
        return -1
    if SHAPE["topology"] == "veth":
        return veth_loss_packets()
    listing = sh(["sudo", "iptables", "-L", "INPUT", "-v", "-n", "-x"])
    for line in listing.stdout.splitlines():
        if "statistic" in line and "DROP" in line:
            fields = line.split()
            if fields and fields[0].isdigit():
                return int(fields[0])
    return -1


def udp_counters() -> dict[str, int]:
    if SHAPE["topology"] == "veth":
        return veth_counters()
    path = pathlib.Path("/proc/net/snmp")
    if not path.exists():
        return {}
    lines = [line.split() for line in path.read_text(encoding="utf-8").splitlines() if line.startswith("Udp:")]
    if len(lines) < 2:
        return {}
    return {name: int(value) for name, value in zip(lines[0][1:], lines[1][1:])}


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


def kill_group(pid: int, sig: int) -> None:
    try:
        os.killpg(pid, sig)
    except ProcessLookupError:
        pass
    except PermissionError:
        sh(["sudo", "kill", f"-{int(sig)}", "--", f"-{pid}"])


def stop(process: subprocess.Popen[str]) -> None:
    if process.poll() is None:
        kill_group(process.pid, signal.SIGTERM)
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            kill_group(process.pid, signal.SIGKILL)


def run_one(args: argparse.Namespace, config: str, profile: dict[str, Any], rep: int, out: pathlib.Path) -> dict[str, Any]:
    cc, _, cap_mode = config.partition(":")
    cap_mode = cap_mode or "off"
    capped = cap_mode == "bdp"
    pin = [int(x) for x in args.pin.split(",")] if args.pin else []
    label = f"{args.lib}-{args.arch}-{cc}{'-cap' if capped else ''}{'-pin' if pin else ''}-{profile['name']}-r{rep}"
    method = configure_network(profile, out / f"{label}-net.txt")
    bulk_bytes = args.bulk_bytes or profile.get("bulk_bytes", FULL_BULK_BYTES)
    cap_s = args.cap_s or profile["cap_s"]
    samples = out / f"{label}.csv"
    down = profile.get("direction") == "down"
    common = ["--port", str(PORT), "--cc", cc] + shlex.split(args.app_extra) + (["--cap", "bdp", "--chunk", "16384"] if capped else [])
    sender_args = ["--bulk-bytes", str(bulk_bytes), "--cap-seconds", str(cap_s), "--samples", str(samples), "--warmup", str(WARMUP_S), "--baseline", str(BASELINE_S)]
    server_bin = args.server_binary or args.binary
    client_bin = args.client_binary or args.binary
    sender_pin = ["taskset", "-c", str(pin[0])] if len(pin) == 2 else []
    receiver_pin = ["taskset", "-c", str(pin[1])] if len(pin) == 2 else []
    veth = SHAPE["topology"] == "veth"
    host = IP_SERVER if veth else "127.0.0.1"
    server_cmd = (ns_prefix(NS_SERVER) if veth else []) + (receiver_pin if not down else sender_pin) + [str(server_bin), "--role", "server", "--duty", "sender" if down else "receiver", "--cert", str(args.certificate), "--key", str(args.private_key)] + (sender_args if down else []) + common
    client_cmd = (ns_prefix(NS_CLIENT) if veth else []) + (sender_pin if not down else receiver_pin) + shlex.split(args.client_prefix) + [str(client_bin), "--role", "client", "--duty", "receiver" if down else "sender", "--host", host] + ([] if down else sender_args) + common + shlex.split(args.client_extra)
    udp_before = udp_counters()
    backlog: list[tuple[float, int, int]] = []
    sampler_stop = threading.Event()
    sampler = threading.Thread(target=sample_backlog, args=(sampler_stop, backlog), daemon=True) if veth else None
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
        "lib": args.lib, "arch": args.arch, "cc": cc, "cap": cap_mode, "pinned": bool(pin), "profile": profile["name"], "rep": rep,
        "rtt_ms": profile["rtt_ms"], "jitter_ms": profile["jitter_ms"], "jitter_mode": profile.get("jitter_mode", "plain"), "loss_pct": profile["loss_pct"],
        "rate_kbit": profile["rate_kbit"], "loss_method": method, "bulk_target_bytes": bulk_bytes, "cap_s": cap_s, "topology": SHAPE["topology"],
    }
    budget = WARMUP_S + BASELINE_S + cap_s + 25
    client_out = ""
    client_rc = None
    if sampler is not None:
        sampler.start()
    try:
        client = subprocess.run(client_cmd, text=True, capture_output=True, timeout=budget, check=False)
        client_out = client.stdout
        client_rc = client.returncode
        (out / f"{label}-client.log").write_text(client.stdout + "\n--- stderr ---\n" + client.stderr, encoding="utf-8")
        record["client_stderr_tail"] = client.stderr[-400:]
    except subprocess.TimeoutExpired as exc:
        client_out = exc.stdout.decode() if isinstance(exc.stdout, bytes) else (exc.stdout or "")
        record["client_timeout"] = True
        if veth:
            sh(["sudo", "pkill", "-KILL", "-f", str(client_bin)])
    sampler_stop.set()
    if sampler is not None:
        sampler.join(timeout=5)
        loaded = [b for t, b, _ in backlog if t > WARMUP_S + BASELINE_S + 2]
        if loaded:
            record["qdisc_backlog_p50_kb"] = sorted(loaded)[len(loaded) // 2] / 1024.0
            record["qdisc_backlog_max_kb"] = max(loaded) / 1024.0
            record["qdisc_dropped"] = backlog[-1][2]
            if profile["rate_kbit"]:
                pipe_kb = profile["rate_kbit"] * 1000 / 8 * (profile["rtt_ms"] / 2000.0) / 1024.0
                record["queue_delay_p50_ms"] = max(0.0, (record["qdisc_backlog_p50_kb"] - pipe_kb) * 1024.0 * 8 / (profile["rate_kbit"] * 1000.0) * 1000.0)
                record["queue_delay_max_ms"] = max(0.0, (record["qdisc_backlog_max_kb"] - pipe_kb) * 1024.0 * 8 / (profile["rate_kbit"] * 1000.0) * 1000.0)
    record["client_rc"] = client_rc
    record["loss_rule_packets"] = loss_rule_packets()
    try:
        server.wait(timeout=8)
    except subprocess.TimeoutExpired:
        stop(server)
    server_log.close()
    server_text = (out / f"{label}-server.log").read_text(encoding="utf-8")
    result = last_json(server_text if down else client_out, "RESULT") or {}
    receiver = last_json(client_out if down else server_text, "RECEIVER") or {}
    udp_after = udp_counters()
    record["direction"] = "down" if down else "up"
    record["udp_rcvbuf_errors"] = udp_after.get("RcvbufErrors", 0) - udp_before.get("RcvbufErrors", 0)
    record["udp_in_errors"] = udp_after.get("InErrors", 0) - udp_before.get("InErrors", 0)
    record["udp_sndbuf_errors"] = udp_after.get("SndbufErrors", 0) - udp_before.get("SndbufErrors", 0)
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
    print(f"{label}: completed={record['completed']} goodput={record['goodput_mbit_s']} Mbit/s load p50={record['load_p50_us']} p99={record['load_p99_us']} us sender_cpu={record['sender_cpu_us_per_kib']} drops={record['udp_rcvbuf_errors']} err={record['connection_error']!r}", flush=True)
    return record


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--lib", required=True)
    parser.add_argument("--arch", required=True)
    parser.add_argument("--binary", default="")
    parser.add_argument("--server-binary", default="")
    parser.add_argument("--client-binary", default="")
    parser.add_argument("--client-prefix", default="")
    parser.add_argument("--client-extra", default="")
    parser.add_argument("--app-extra", default="")
    parser.add_argument("--shape", default="linux", choices=("linux", "pf", "none"))
    parser.add_argument("--topology", default="lo", choices=("lo", "veth"))
    parser.add_argument("--profile-set", default="linux", choices=("linux", "apple"))
    parser.add_argument("--ccs", default="")
    parser.add_argument("--profiles", default="")
    parser.add_argument("--pin", default="")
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
    SHAPE["mode"] = args.shape
    SHAPE["topology"] = args.topology
    pool = APPLE_PROFILES if args.profile_set == "apple" else PROFILES
    smoke_names = tuple(p["name"] for p in APPLE_PROFILES[:2]) if args.profile_set == "apple" else SMOKE_PROFILES
    wanted = set(args.profiles.split(",")) if args.profiles else set()
    profiles = [p for p in pool if (not args.smoke or p["name"] in smoke_names) and (not args.only_profile or p["name"] == args.only_profile) and (not wanted or p["name"] in wanted)]
    ccs = tuple(args.ccs.split(",")) if args.ccs else (("cubic",) if args.smoke else CONGESTION_CONTROLLERS)
    reps = 1 if args.smoke else args.reps
    if args.smoke:
        args.bulk_bytes = args.bulk_bytes or 32 * 1024 * 1024
        args.cap_s = args.cap_s or 12
    needed = ("sudo", "tc", "ip", "ethtool") if args.shape == "linux" and args.topology == "veth" else ("sudo", "tc") if args.shape == "linux" else (("sudo", "pfctl", "dnctl") if args.shape == "pf" else ())
    if any(shutil.which(tool) is None for tool in needed):
        print("missing tools: " + " ".join(tool for tool in needed if shutil.which(tool) is None), file=sys.stderr)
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

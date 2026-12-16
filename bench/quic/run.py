#!/usr/bin/env python3
"""Runs the QUIC benchmark between two network namespaces joined by a veth pair, with a queue of its own in each direction."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import subprocess
import sys
import threading
import time

NS_CLIENT, NS_SERVER = "dvc", "dvs"
IF_CLIENT, IF_SERVER = "vc", "vs"
IP_CLIENT, IP_SERVER = "10.77.0.1", "10.77.0.2"
IP_CLIENT_SECOND = "10.77.0.3"
PORT = 4466
UNSHAPED_QUEUE = 250000
SHAPED_QUEUE = 1000
# netem counts a UDP GSO train as one packet, so its 1000-packet limit holds up to 1000 trains; "tbf" delays in netem and shapes in a token bucket that splits trains
# and holds at most 1000 full-size frames in bytes, about 240 ms at 50 Mbit/s, whatever train sizes the sender uses.
BOTTLENECK = {"kind": "netem"}
TBF_LIMIT_BYTES = 1000 * 1514
TBF_BURST_BYTES = 2 * 1514

PROFILES = {
    "plain": {"rtt": 0, "jitter": 0, "loss": 0.0, "rate": None},
    "rtt10_loss0": {"rtt": 10, "jitter": 1, "loss": 0.0, "rate": None},
    "rtt10_loss1": {"rtt": 10, "jitter": 1, "loss": 1.0, "rate": None},
    "rtt50_loss0": {"rtt": 50, "jitter": 2, "loss": 0.0, "rate": None},
    "rtt50_loss1": {"rtt": 50, "jitter": 2, "loss": 1.0, "rate": None},
    "rtt150_loss0": {"rtt": 150, "jitter": 5, "loss": 0.0, "rate": None},
    "rtt150_loss1": {"rtt": 150, "jitter": 5, "loss": 1.0, "rate": None},
    "shaped50_rtt10": {"rtt": 10, "jitter": 1, "loss": 0.0, "rate": 50000},
    "shaped50_rtt50": {"rtt": 50, "jitter": 2, "loss": 0.0, "rate": 50000},
    "shaped50_rtt150": {"rtt": 150, "jitter": 5, "loss": 0.0, "rate": 50000},
    "shaped50_rtt10_loss1": {"rtt": 10, "jitter": 1, "loss": 1.0, "rate": 50000},
    "shaped50_rtt50_loss1": {"rtt": 50, "jitter": 2, "loss": 1.0, "rate": 50000},
    "shaped50_rtt150_loss1": {"rtt": 150, "jitter": 5, "loss": 1.0, "rate": 50000},
    # Paths whose bandwidth-delay product is well over 1 MiB, each behind a token bucket holding 240 ms of bytes at its rate (tbf only).
    "fast200_rtt150": {"rtt": 150, "jitter": 5, "loss": 0.0, "rate": 200000, "tbf_limit": 6000000},
    "fast500_rtt50": {"rtt": 50, "jitter": 2, "loss": 0.0, "rate": 500000, "tbf_limit": 15000000},
}


def sh(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, text=True, capture_output=True)


def ns(name: str) -> list[str]:
    return ["sudo", "ip", "netns", "exec", name]


def teardown() -> None:
    for name in (NS_CLIENT, NS_SERVER):
        sh(["sudo", "ip", "netns", "del", name])


def delay_args(profile: dict) -> list[str]:
    args = ["delay", f"{profile['rtt'] / 2:g}ms"]
    if profile["jitter"]:
        args += ["slot", f"{profile['jitter'] * 500:g}us", f"{profile['jitter'] * 1500:g}us"]
    return args


def shape(name: str, iface: str, profile: dict, honour_dscp: bool, log: list[str]) -> None:
    def run(command: list[str]) -> None:
        done = sh(ns(name) + command)
        log.append("$ " + " ".join(command) + "\n" + done.stdout + done.stderr)
        if done.returncode != 0 and command[0] != "ethtool":
            raise RuntimeError("network setup failed: " + " ".join(command) + "\n" + done.stderr)

    limit = SHAPED_QUEUE if profile["rate"] else UNSHAPED_QUEUE
    run(["ethtool", "-K", iface, "gso", "off", "tso", "off", "gro", "off"])
    if profile["rate"] and honour_dscp:
        rate = profile["rate"]
        run(["tc", "qdisc", "add", "dev", iface, "root", "handle", "1:", "htb", "default", "20"])
        run(["tc", "class", "add", "dev", iface, "parent", "1:", "classid", "1:1", "htb", "rate", f"{rate}kbit", "ceil", f"{rate}kbit"])
        run(["tc", "class", "add", "dev", iface, "parent", "1:1", "classid", "1:10", "htb", "rate", f"{rate // 10}kbit", "ceil", f"{rate}kbit", "prio", "0"])
        run(["tc", "class", "add", "dev", iface, "parent", "1:1", "classid", "1:20", "htb", "rate", f"{rate - rate // 10}kbit", "ceil", f"{rate}kbit", "prio", "1"])
        for parent, handle in (("1:10", "10:"), ("1:20", "20:")):
            run(["tc", "qdisc", "add", "dev", iface, "parent", parent, "handle", handle, "netem", "limit", str(limit)] + delay_args(profile))
        run(["tc", "filter", "add", "dev", iface, "parent", "1:", "protocol", "ip", "prio", "1", "u32", "match", "ip", "dsfield", "0xb8", "0xfc", "flowid", "1:10"])
    elif profile["rate"] and BOTTLENECK["kind"] == "tbf":
        run(["tc", "qdisc", "add", "dev", iface, "root", "handle", "1:", "netem", "limit", str(UNSHAPED_QUEUE)] + delay_args(profile))
        run(["tc", "qdisc", "add", "dev", iface, "parent", "1:1", "handle", "10:", "tbf", "rate", f"{profile['rate']}kbit", "burst",
             str(profile.get("tbf_burst", TBF_BURST_BYTES)), "limit", str(profile.get("tbf_limit", TBF_LIMIT_BYTES))])
    elif profile["rtt"] or profile["rate"]:
        netem = ["tc", "qdisc", "add", "dev", iface, "root", "netem", "limit", str(limit)] + delay_args(profile)
        if profile["rate"]:
            netem += ["rate", f"{profile['rate']}kbit"]
        run(netem)
    if profile["loss"] > 0:
        run(["iptables", "-I", "INPUT", "1", "-i", iface, "-p", "udp", "-m", "statistic", "--mode", "random", "--probability", f"{profile['loss'] / 100:.6f}", "-j", "DROP"])


def setup(profile: dict, honour_dscp: bool, out: pathlib.Path) -> None:
    teardown()
    log: list[str] = []
    steps = [["sudo", "ip", "netns", "add", NS_CLIENT], ["sudo", "ip", "netns", "add", NS_SERVER],
             ["sudo", "ip", "link", "add", IF_CLIENT, "type", "veth", "peer", "name", IF_SERVER],
             ["sudo", "ip", "link", "set", IF_CLIENT, "netns", NS_CLIENT], ["sudo", "ip", "link", "set", IF_SERVER, "netns", NS_SERVER]]
    for step in steps:
        done = sh(step)
        if done.returncode != 0:
            raise RuntimeError("veth setup failed: " + done.stderr)
    for name, iface, address in ((NS_CLIENT, IF_CLIENT, IP_CLIENT), (NS_SERVER, IF_SERVER, IP_SERVER)):
        for command in (["ip", "addr", "add", f"{address}/24", "dev", iface], ["ip", "link", "set", iface, "up"], ["ip", "link", "set", "lo", "up"],
                        ["sysctl", "-w", "net.core.rmem_max=134217728", "net.core.wmem_max=134217728"]):
            sh(ns(name) + command)
        shape(name, iface, profile, honour_dscp, log)
    (out / "network.txt").write_text("\n".join(log), encoding="utf-8")


def backlog_samples() -> str:
    return sh(ns(NS_CLIENT) + ["tc", "-s", "qdisc", "show", "dev", IF_CLIENT]).stdout


QUEUE: list[int] = []
TBF_QUEUE: list[int] = []


def qdisc_blocks(text: str) -> dict[str, str]:
    """Each qdisc's statistics from `tc -s qdisc show`, by its kind."""
    blocks: dict[str, str] = {}
    kind = ""
    for line in text.splitlines():
        if line.startswith("qdisc "):
            kind = line.split()[1]
            blocks[kind] = line + "\n"
        elif kind:
            blocks[kind] += line + "\n"
    return blocks


def qdisc_counts(text: str) -> dict:
    """The token bucket's bytes and packets sent, its drops and its backlog, from one `tc -s qdisc show`."""
    block = qdisc_blocks(text).get("tbf", "")
    sent = re.search(r"Sent (\d+) bytes (\d+) pkt \(dropped (\d+), overlimits (\d+)", block)
    backlog = re.search(r"backlog (\d+)b", block)
    if not sent:
        return {}
    return {"tbf_sent_bytes": int(sent.group(1)), "tbf_sent_packets": int(sent.group(2)), "tbf_dropped": int(sent.group(3)), "tbf_overlimits": int(sent.group(4)),
            "tbf_backlog_bytes": int(backlog.group(1)) if backlog else 0}


def sample_queue(stop: threading.Event) -> None:
    while not stop.is_set():
        text = backlog_samples()
        values = [int(value) for value in re.findall(r"backlog (\d+)b", text)]
        QUEUE.append(max(values, default=0) if BOTTLENECK["kind"] == "tbf" else sum(values))  # netem's backlog already counts its token-bucket child's
        if BOTTLENECK["kind"] == "tbf":
            TBF_QUEUE.append(qdisc_counts(text).get("tbf_backlog_bytes", 0))
        stop.wait(0.2)


def queue_summary(rate_kbit: int | None, one_way_ms: float) -> dict:
    values = sorted(QUEUE) or [0]

    def pick(q: float) -> int:
        return values[min(len(values) - 1, int(q * len(values)))]

    summary = {"queue_bytes_p50": pick(0.5), "queue_bytes_p99": pick(0.99), "queue_bytes_max": values[-1]}
    if rate_kbit:
        for name, q in (("p50", 0.5), ("p99", 0.99), ("max", 1.0)):
            summary[f"standing_queue_ms_{name}"] = round(max(0.0, pick(q) * 8 / rate_kbit - one_way_ms), 1)
    if TBF_QUEUE:
        bucket = sorted(TBF_QUEUE)
        summary["tbf_samples"] = len(bucket)
        for name, q in (("p50", 0.5), ("p99", 0.99), ("max", 1.0)):
            value = bucket[min(len(bucket) - 1, int(q * len(bucket)))]
            summary[f"tbf_queue_bytes_{name}"] = value
            if rate_kbit:
                summary[f"tbf_queue_ms_{name}"] = round(value * 8 / rate_kbit, 2)
    return summary


def last_json(text: str) -> dict:
    for line in reversed(text.strip().splitlines()):
        line = line.strip()
        if line.startswith("{") and line.endswith("}"):
            return json.loads(line)
    return {}


def launch(name: str, cores: str, binary: str, args: list[str], wrapper: list[str] | None = None) -> subprocess.Popen[str]:
    command = ns(name) + ["taskset", "-c", cores] + (wrapper or []) + [binary] + args
    return subprocess.Popen(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)


def run_pair(binary: str, certs: dict, server_args: list[str], client_args: list[str], timeout: int, out: pathlib.Path, label: str, watcher=None,
             client_wrapper: list[str] | None = None) -> tuple[dict, dict]:
    server = launch(NS_SERVER, "2,3", binary, ["--role", "server", "--listen", f"{IP_SERVER}:{PORT}", "--cert", certs["server_cert"], "--key", certs["server_key"]] + server_args)
    time.sleep(1.0)
    QUEUE.clear()
    TBF_QUEUE.clear()
    stop = threading.Event()
    sampler = threading.Thread(target=sample_queue, args=(stop,), daemon=True)
    sampler.start()
    watching = threading.Thread(target=watcher, args=(stop,), daemon=True) if watcher else None
    if watching:
        watching.start()
    client = launch(NS_CLIENT, "0,1", binary, ["--role", "client", "--host", IP_SERVER, "--port", str(PORT), "--cert", certs["client_cert"], "--key", certs["client_key"]] + client_args,
                    client_wrapper)
    try:
        client_out, client_err = client.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
        client_out += '\n{"timeout": true}'
    stop.set()
    sampler.join()
    if watching:
        watching.join()
    time.sleep(0.5)
    server.terminate()
    try:
        server_out, server_err = server.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        server.kill()
        server_out, server_err = server.communicate()
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err, encoding="utf-8")
    (out / f"{label}.server.log").write_text(server_out + "\n--- stderr ---\n" + server_err, encoding="utf-8")
    (out / f"{label}.qdisc.txt").write_text(backlog_samples(), encoding="utf-8")
    return last_json(server_out), last_json(client_out)


def run_hub(binary: str, certs: dict, peers: int, client_args: list[str], timeout: int, out: pathlib.Path, label: str) -> tuple[list[dict], dict]:
    """One client stack serves a server process on each of the given number of ports, through the same bottleneck."""
    servers = [launch(NS_SERVER, "2,3", binary, ["--role", "server", "--listen", f"{IP_SERVER}:{PORT + i}", "--cert", certs["server_cert"], "--key", certs["server_key"]])
               for i in range(peers)]
    time.sleep(1.0)
    client = launch(NS_CLIENT, "0,1", binary, ["--role", "client", "--host", IP_SERVER, "--port", str(PORT), "--cert", certs["client_cert"], "--key", certs["client_key"],
                                               "--scenario", "hub", "--peers", str(peers)] + client_args)
    try:
        client_out, client_err = client.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
        client_out += '\n{"timeout": true}'
    time.sleep(0.5)
    results = []
    for i, server in enumerate(servers):
        server.terminate()
        try:
            server_out, server_err = server.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            server.kill()
            server_out, server_err = server.communicate()
        (out / f"{label}.server{i}.log").write_text(server_out + "\n--- stderr ---\n" + server_err, encoding="utf-8")
        results.append(last_json(server_out))
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err, encoding="utf-8")
    return results, last_json(client_out)


def run_reference(binary: str, certs: dict, out: pathlib.Path, label: str, bulk_mib: int, client_wrapper: list[str] | None = None, cap: str = "bdp") -> dict:
    """R11c's raw picoquic sender on its select loop, BBR with R11c's cap at 1.25 unless the cap is off, on the path set up now: the CPU yardstick measured on this runner."""
    common = ["--port", str(PORT), "--cc", "bbr", "--socket-buffer", "8388608", "--cap", cap, "--chunk", "16384"]
    server = launch(NS_SERVER, "2,3", binary, ["--role", "server", "--duty", "receiver", "--cert", certs["server_cert"], "--key", certs["server_key"]] + common)
    time.sleep(1.0)
    samples = out / f"{label}.samples.csv"
    client = launch(NS_CLIENT, "0,1", binary, ["--role", "client", "--duty", "sender", "--host", IP_SERVER, "--bulk-bytes", str(bulk_mib * 1024 * 1024), "--cap-seconds", "75",
                                               "--samples", str(samples), "--warmup", "0.5", "--baseline", "3"] + common, client_wrapper)
    try:
        client_out, client_err = client.communicate(timeout=150)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
    server.terminate()
    try:
        server_out, server_err = server.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        server.kill()
        server_out, server_err = server.communicate()
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
    (out / f"{label}.server.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-20000:], encoding="utf-8")
    result: dict = {}
    for line in client_out.splitlines():
        if line.startswith("RESULT {"):
            result = json.loads(line[len("RESULT "):])
    kib = result.get("bulk_bytes", 0) / 1024.0
    result["cpu_us_per_kib"] = result.get("sender_cpu_ns", 0) / 1000.0 / kib if kib else -1.0
    phases: dict[str, list[int]] = {"0": [], "1": []}
    if samples.exists():
        for line in samples.read_text(encoding="utf-8").splitlines():
            phase, _, rtt = line.partition(",")
            if phase in phases and rtt:
                phases[phase].append(int(rtt))
    for name, values in (("baseline", sorted(phases["0"])), ("loaded", sorted(phases["1"]))):
        for q in (50, 99):
            result[f"{name}_p{q}_us"] = values[min(len(values) - 1, len(values) * q // 100)] if values else -1
    return result


def make_certs(out: pathlib.Path) -> dict:
    certs = {}
    for role in ("server", "client"):
        key, cert = out / f"{role}.key", out / f"{role}.crt"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-sha256", "-days", "2", "-subj", f"/CN={role}",
                        "-keyout", str(key), "-out", str(cert)], check=True, capture_output=True)
        os.chmod(key, 0o644)
        certs[f"{role}_cert"], certs[f"{role}_key"] = str(cert), str(key)
    return certs


def record(results: list, name: str, server: dict, client: dict, profile: dict | None = None) -> None:
    shaped = profile or {"rate": None, "rtt": 0}
    entry = {"name": name, "server": server, "client": client, "bottleneck": queue_summary(shaped["rate"], shaped["rtt"] / 2)}
    results.append(entry)
    print(json.dumps(entry), flush=True)


def added_ms(entry: dict, kind: str, quantile: int) -> float:
    server = entry["server"]
    return (server.get(f"{kind}_p{quantile}_us", -1) - server.get(f"baseline_p{quantile}_us", -1)) / 1000.0


def switch_watcher(signals: pathlib.Path):
    """Takes the client's primary address away when it asks, so the system's source address for the server changes under a running transfer."""
    def watch(stop: threading.Event) -> None:
        request = signals / "switch.request"
        while not stop.is_set():
            if request.exists():
                sh(ns(NS_CLIENT) + ["ip", "addr", "del", f"{IP_CLIENT}/24", "dev", IF_CLIENT])
                (signals / "switch.done").write_text("done", encoding="utf-8")
                return
            stop.wait(0.02)
    return watch


# Events at the last seven tenths of the bulk, added over the same link idle: milliseconds at the median and the 99th percentile, and the bulk's least rate in Mbit/s; the unshaped runs are bound by the receiver's CPU, so their limits are wide.
UNSHAPED_BUDGETS = {
    "rtt10_loss0": (15, 40, 2000), "rtt10_loss1": (10, 60, 1500),
    "rtt50_loss0": (10, 70, 1400), "rtt50_loss1": (10, 200, 450),
    "rtt150_loss0": (10, 60, 650), "rtt150_loss1": (15, 500, 400),
}
# Under loss the 99th percentile is the absolute delay of events in the steady state, in milliseconds, since the idle link's own 99th percentile is a retransmission tail and says nothing to subtract.
LOSS_ROWS = {"rtt10_loss1", "rtt50_loss1", "rtt150_loss1"}
# Cap factor F = 1.25: BBR keeps the median queue near empty (0.4 to 1.7 ms measured), so the median may show only the emulated jitter, at most 1.5 x J; the 99th percentile may reach the cap's (F - 1) x round trip + 3 ms of acknowledgement slack, plus that jitter.
CAP_FACTOR = 1.25
ACK_SLACK_MS = 3.0


def shaped_budget(rtt: int, jitter: float) -> tuple[float, float, int]:
    return (1.5 * jitter, (CAP_FACTOR - 1) * rtt + ACK_SLACK_MS + 1.5 * jitter, 40)


SHAPED_BUDGETS = {"shaped50_rtt10": shaped_budget(10, 1), "shaped50_rtt50": shaped_budget(50, 2), "shaped50_rtt150": shaped_budget(150, 5)}
# Events added at the 99th percentile over a whole burst, from its first byte, in milliseconds; a second burst after a pause starts from what the first measured, so it may queue no more than the first.
WHOLE_RUN_BUDGETS = {"shaped50_rtt10": 12, "shaped50_rtt50": 30, "shaped50_rtt150": 60}
CLIENT_CPU_US_PER_KIB = {"plain": {"x64": 2.5, "arm64": 2.5}, "shaped": {"x64": 17.0, "arm64": 17.0}}
# The network thread alone at 50 Mbit/s: R11c's select loop on the same rows (x64 16.0 and 16.4; arm64's yardstick 3.2 to 3.8 at its top); R11c had no 10 ms row, which keeps the client's budget.
STACK_CPU_US_PER_KIB = {"shaped50_rtt50": {"x64": 16.0, "arm64": 3.8}, "shaped50_rtt150": {"x64": 16.4, "arm64": 3.8}}


def check_budgets(results: list, arch: str) -> list[str]:
    by_name = {entry["name"]: entry for entry in results}
    problems: list[str] = []

    def need(label: str, what: str, value: float, op: str, limit: float) -> None:
        holds = value <= limit if op == "<=" else value >= limit
        print(f"budget {label}: {what} = {value:.2f} {op} {limit} {'ok' if holds else 'OVER BUDGET'}", flush=True)
        if not holds:
            problems.append(f"{label}: {what} = {value:.2f}, needs {op} {limit}")

    def present(label: str) -> dict | None:
        entry = by_name.get(label)
        if entry is None:
            problems.append(f"{label}: no result")
        return entry

    for profile, (p50, p99, mbit) in {**UNSHAPED_BUDGETS, **SHAPED_BUDGETS}.items():
        label = f"events_{profile}_bbr"
        entry = present(label)
        if entry is None:
            continue
        if "failed" in entry["client"]:
            problems.append(f"{label}: the client did not connect, error {entry['client'].get('error')}")
            continue
        need(label, "events added at the median in the steady state, ms", added_ms(entry, "steady", 50), "<=", p50)
        if profile in LOSS_ROWS:
            need(label, "events' delay at the 99th percentile in the steady state, ms", entry["server"]["steady_p99_us"] / 1000.0, "<=", p99)
        else:
            need(label, "events added at the 99th percentile in the steady state, ms", added_ms(entry, "steady", 99), "<=", p99)
        need(label, "bulk rate, Mbit/s", entry["server"]["bulk_mbit"], ">=", mbit)
        need(label, "connections that failed before the first one held", entry["client"]["connect_errors"], "<=", 0)
        if profile in WHOLE_RUN_BUDGETS:
            need(label, "events added at the 99th percentile over the whole first burst, ms", added_ms(entry, "loaded", 99), "<=", WHOLE_RUN_BUDGETS[profile])
            need(label, "events added at the 99th percentile over the whole second burst, which starts from what the first measured, ms", added_ms(entry, "second", 99), "<=",
                 WHOLE_RUN_BUDGETS[profile])
        link = entry["client"]["link"]
        need(label, "bytes in flight over the highest cap, peak after it settled, as a fraction of the cap", link["in_flight_over_cap_peak"] / max(link["cap_bytes"], 1), "<=", 0.35)
        need(label, "data the transport took while an event waited, at most, bytes (one packet)", link["data_ahead_of_event_max"], "<=", 1500)
        if profile in SHAPED_BUDGETS:
            need(label, "client CPU, microseconds per KiB at 50 Mbit/s", entry["client"]["cpu_us_per_kib"], "<=", CLIENT_CPU_US_PER_KIB["shaped"][arch])
            need(label, "the client's network thread alone, microseconds per KiB at 50 Mbit/s", entry["client"]["stack_cpu_us_per_kib"], "<=",
                 STACK_CPU_US_PER_KIB.get(profile, CLIENT_CPU_US_PER_KIB["shaped"])[arch])
    plain = present("throughput_plain")
    if plain is not None:
        need("throughput_plain", "client CPU, microseconds per KiB at line rate", plain["client"]["cpu_us_per_kib"], "<=", CLIENT_CPU_US_PER_KIB["plain"][arch])
        need("throughput_plain", "the client's network thread alone, microseconds per KiB at line rate", plain["client"]["stack_cpu_us_per_kib"], "<=", CLIENT_CPU_US_PER_KIB["plain"][arch])
        need("throughput_plain", "bulk rate, Mbit/s", plain["server"]["bulk_mbit"], ">=", 3500 if arch == "x64" else 3000)
    # The start of a transfer, where the cap earns its place: at 150 ms BBR's start-up queues about 0.6 round trip (88 to 97 ms measured), the cap its latch rise (16 ms) plus (F - 1) x round trip + 3 ms, about 56 ms, so 1.5 times less; at 50 ms BBR's own start (17 to 39 ms) is about the cap's bound, so the cap may only not make it worse, beyond the jitter.
    capped, uncapped = present("events_shaped50_rtt150_bbr"), present("events_shaped50_rtt150_bbr_capoff")
    if capped and uncapped:
        need("events_shaped50_rtt150", "events added at the 99th percentile over the whole first burst, without the cap over with it", added_ms(uncapped, "loaded", 99) /
             max(added_ms(capped, "loaded", 99), 1.0), ">=", 1.5)
    capped, uncapped = present("events_shaped50_rtt50_bbr"), present("events_shaped50_rtt50_bbr_capoff")
    if capped and uncapped:
        need("events_shaped50_rtt50", "events added at the 99th percentile over the whole first burst, with the cap less without it, ms", added_ms(capped, "loaded", 99) -
             added_ms(uncapped, "loaded", 99), "<=", 1.5 * PROFILES["shaped50_rtt50"]["jitter"])
    for rtt in (50, 150):
        entry = by_name.get(f"events_shaped50_rtt{rtt}_dscp_bbr")
        if entry:
            need(f"events_shaped50_rtt{rtt}_dscp", "marked events added at the 99th percentile, ms", added_ms(entry, "steady", 99), "<=", 12)
    batching = present("batching")
    if batching is not None:
        sent = batching["client"]
        need("batching", "packets per event in a burst", sent["burst_packets"] / sent["burst_events"], "<=", 0.12)
        need("batching", "packets per event trickled at 20 per second, acknowledgements included", sent["trickle_packets"] / sent["trickle_events"], "<=", 2.6)
    resume = present("resume")
    if resume is not None:
        server = resume["server"]
        need("resume", "records delivered more than once", server["records_twice"], "<=", 0)
        need("resume", "records delivered", server["records_done"], ">=", 12)
        need("resume", "bytes that did not match the pattern", server["corrupt"], "<=", 0)
        need("resume", "milliseconds from the forced break to a quarter MiB of bulk again, at 50 ms", server["resume_ms"], "<=", 600)
        need("resume", "resumes the sender applied", resume["server"]["link"]["resumes_applied"], ">=", 1)
    for profile_name, p99_limit in (("rtt10_loss1", 1500), ("rtt50_loss1", 2500)):
        label = f"handshakes_{profile_name}"
        shakes = present(label)
        if shakes is None:
            continue
        client = shakes["client"]
        need(label, "connections that never came up under 1% loss", client["never_up"], "<=", 0)
        need(label, "connections whose first attempt failed under 1% loss", client["errored_first"], "<=", 0)
        need(label, "99th percentile milliseconds to a connection", client["p99_ms"], "<=", p99_limit)
        if client["errored_first"] or client["never_up"]:
            print(label + ": first failure: " + client.get("first_failure", "") + " | " + client.get("first_close", "") + " | " + client.get("never_up_detail", ""), flush=True)
    moved = present("migrate")
    if moved is not None:
        client, server = moved["client"], moved["server"]
        need("migrate", "connections the client made, with the primary address taken away under a transfer", client["link"]["connections"], "<=", 1)
        need("migrate", "times the link went down", client["downs"], "<=", 0)
        need("migrate", "times the client moved its connection to a new source address by itself", client["link"]["network_changes"], ">=", 1)
        need("migrate", "milliseconds from taking the address away to the path moving", client["moved_ms"] if client["moved_ms"] >= 0 else 1e9, "<=", 1500)
        need("migrate", "the client's path is on the new address", float(client["link"]["local_path"].startswith(IP_CLIENT_SECOND + ":")), ">=", 1)
        need("migrate", "the server sees the client on the new address", float(server["link"]["peer_path"].startswith(IP_CLIENT_SECOND + ":")), ">=", 1)
        need("migrate", "the transfer finished", float(client["bulk_done"]), ">=", 1)
        need("migrate", "bytes that did not match the pattern", server["corrupt"], "<=", 0)
    hub = present("hub_shaped50_rtt50")
    if hub is not None:
        client, servers = hub["client"], hub["servers"]
        need("hub_shaped50_rtt50", "every link's bulk finished", float(client.get("bulk_done", 0)), ">=", 1)
        worst = max((added_ms({"server": s}, "steady", 99) for s in servers if s), default=1e9) if len(servers) == 8 and all(servers) else 1e9
        need("hub_shaped50_rtt50", "events added at the 99th percentile in the steady state, worst of 8 links sharing the bottleneck, ms", worst, "<=", SHAPED_BUDGETS["shaped50_rtt50"][1])
        need("hub_shaped50_rtt50", "the eight links' bulk together, Mbit/s", client.get("bulk_mib", 0) * 8 * 1.048576 / max(client.get("seconds", 1e9), 1e-3), ">=", 40)
        need("hub_shaped50_rtt50", "data the transport took while an event waited, at most, bytes (one packet)", client.get("data_ahead_of_event_max", 1e9), "<=", 1500)
        need("hub_shaped50_rtt50", "the client's network thread for eight links, microseconds per KiB at 50 Mbit/s", client.get("stack_cpu_us_per_kib", 1e9), "<=",
             CLIENT_CPU_US_PER_KIB["shaped"][arch])
    blocked = present("unreachable")
    if blocked is not None:
        client = blocked["client"]
        need("unreachable", "connections made through a network that drops every packet", client["ups"], "<=", 0)
        need("unreachable", "the error reported is Unreachable (6), as 1", float(client["error"] == 6), ">=", 1)
        need("unreachable", "milliseconds until it said so, with a 3000 ms handshake", client["error_after_ms"], "<=", 4500)
    return problems


# The queue controllers measured against one another on one path: picoquic's CUBIC, BBR alone, BBR with the stack's in-flight cap, picoquic's delay-based C4, and BBR with
# picoquic's experimental bypass of the congestion window and pacer for priorities under 3 (the control stream and the events stream).
CONTROLLERS = {
    "cubic": ["--cc", "cubic", "--cap", "off"],
    "bbr": ["--cc", "bbr", "--cap", "off"],
    "bbr_cap1.25": ["--cc", "bbr", "--cap-factor", "1.25"],
    "c4": ["--cc", "c4", "--cap", "off"],
    "bbr_bypass": ["--cc", "bbr", "--cap", "off", "--bypass", "3"],
}
REFERENCE = "picoquic_raw_bbr"
# Payload rate counted as 90% of the 50 Mbit/s path: 0.9 x 46.7 Mbit/s, the most payload a 50 Mbit/s row carried in N1's bench (`9284f50`).
RATE_90_MBIT = 42.0


def time_to_rate(bins: list[int], mbit: float, window_ms: int) -> float | None:
    """Milliseconds from a burst's first byte until the payload over the trailing window first reached the rate, from 10 ms bins."""
    width = max(1, window_ms // 10)
    need = mbit * 1e6 / 8 * width * 10 / 1000
    total = 0
    for index, value in enumerate(bins):
        total += value
        if index >= width:
            total -= bins[index - width]
        if total >= need:
            return float((index + 1) * 10)
    return None


def summarize(path: str, controller: str, repeat: int, server: dict, client: dict) -> dict:
    """The fields the controller comparison reads, from one run of the events-behind-bulk scenario."""
    rtt = PROFILES[path]["rtt"]
    failed = (not server) or (not client) or ("failed" in client) or bool(client.get("timeout"))
    summary = {"path": path, "controller": controller, "repeat": repeat, "failed_run": failed}
    if failed:
        summary["failures"] = 1
        summary["why"] = client.get("failed", "timeout" if client.get("timeout") else "no result")
        return summary

    def added(kind: str, q: int) -> float:
        return (server.get(f"{kind}_p{q}_us", -1) - server.get(f"baseline_p{q}_us", -1)) / 1000.0

    for kind, name in (("steady", "steady"), ("loaded", "first"), ("start", "start"), ("second", "second")):
        for q in (50, 99):
            summary[f"{name}_p{q}_added_ms"] = round(added(kind, q), 2)
        summary[f"{name}_events"] = server.get(f"{kind}_events", 0)
    summary["baseline_p50_ms"] = server.get("baseline_p50_us", -1) / 1000.0
    summary["baseline_p99_ms"] = server.get("baseline_p99_us", -1) / 1000.0
    summary["steady_p99_abs_ms"] = server.get("steady_p99_us", -1) / 1000.0
    summary["first_done"] = bool(client.get("first_done")) and bool(server.get("first_done"))
    summary["bulk_mbit"] = server.get("first_record_mbit", 0.0)
    window = max(100, rtt)
    summary["t90_first_ms"] = time_to_rate(server.get("first_bins_10ms", []), RATE_90_MBIT, window)
    summary["t90_second_ms"] = time_to_rate(server.get("later_bins_10ms", []), RATE_90_MBIT, window) if summary["first_done"] else None
    summary["stack_cpu_us_per_kib"] = client.get("stack_cpu_us_per_kib") if summary["first_done"] else None
    summary["client_cpu_us_per_kib"] = client.get("cpu_us_per_kib") if summary["first_done"] else None
    link = client.get("link", {})
    summary["connections"] = link.get("connections", 0)
    summary["failures"] = int(client.get("connect_errors", 0)) + max(0, int(link.get("connections", 1)) - 1) + int(client.get("downs", 0)) + int(server.get("downs", 0))
    summary["corrupt"] = server.get("corrupt", 0)
    summary["lost_packets"] = link.get("lost", 0)
    summary["data_ahead_of_event_max"] = link.get("data_ahead_of_event_max", 0)
    return summary


def run_controllers(args, certs: dict, out: pathlib.Path) -> list[dict]:
    """Every controller and the raw picoquic reference on one path, round after round, so drift on the runner spreads over all of them alike."""
    path = args.path
    profile = PROFILES[path]
    names = list(CONTROLLERS) + ([REFERENCE] if args.reference else [])
    summaries: list[dict] = []
    machine = sh(["lscpu"]).stdout
    model = next((line.split(":", 1)[1].strip() for line in machine.splitlines() if line.startswith("Model name")), "unknown")
    for repeat in range(args.repeats):
        order = names[repeat % len(names):] + names[:repeat % len(names)]
        for name in order:
            setup(profile, False, out)
            label = f"{path}_{name}_r{repeat}"
            if name == REFERENCE:
                reference = run_reference(args.reference, certs, out, label, args.bulk_mib, cap="off")
                summary = {"path": path, "controller": name, "repeat": repeat, "failed_run": not reference.get("bulk_bytes"),
                           "completed": reference.get("completed"), "bulk_mbit": reference.get("goodput_mbit_s"),
                           "process_cpu_us_per_kib": round(reference.get("cpu_us_per_kib", -1.0), 3),
                           "rtt_baseline_p50_ms": reference.get("baseline_p50_us", -1) / 1000.0, "rtt_loaded_p50_ms": reference.get("loaded_p50_us", -1) / 1000.0,
                           "rtt_baseline_p99_ms": reference.get("baseline_p99_us", -1) / 1000.0, "rtt_loaded_p99_ms": reference.get("loaded_p99_us", -1) / 1000.0,
                           "failures": int(bool(reference.get("closed_early"))) + int(not reference.get("bulk_bytes"))}
                (out / f"{label}.json").write_text(json.dumps(reference), encoding="utf-8")
            else:
                controller = CONTROLLERS[name]
                common = ["--bulk-mib", str(args.bulk_mib), "--cap-s", "75", "--second-mib", str(args.second_mib)]
                server, client = run_pair(args.binary, certs, controller, ["--scenario", "events_behind_bulk"] + controller + common, 200, out, label)
                (out / f"{label}.json").write_text(json.dumps({"server": server, "client": client, "bottleneck": queue_summary(profile["rate"], profile["rtt"] / 2)}),
                                                   encoding="utf-8")
                summary = summarize(path, name, repeat, server, client)
            summary["arch"] = args.arch
            summary["cpu_model"] = model
            summary["bottleneck"] = args.bottleneck
            summaries.append(summary)
            print("SUMMARY " + json.dumps(summary), flush=True)
    (out / f"summary-{args.arch}-{path}-{args.bottleneck}.json").write_text(json.dumps(summaries, indent=1), encoding="utf-8")
    return summaries


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--set", default="all", choices=("all", "events", "extras", "smoke", "profile", "controllers"))
    parser.add_argument("--path", default="shaped50_rtt50", choices=tuple(PROFILES), help="the one path the controllers set runs on")
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--bottleneck", default="netem", choices=("netem", "tbf"), help="how a shaped path queues: netem's own rate, or a token bucket that holds frames in bytes")
    parser.add_argument("--bulk-mib", type=int, default=256)
    parser.add_argument("--second-mib", type=int, default=32)
    parser.add_argument("--perf", default="perf")
    parser.add_argument("--reference", default="", help="R11c's raw picoquic harness, run on the same paths as the CPU yardstick")
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    certs = make_certs(out)
    results: list = []
    failures = 0
    event_runs = [("rtt10_loss0", False, "bbr", ""), ("rtt10_loss1", False, "bbr", ""), ("rtt50_loss0", False, "bbr", ""), ("rtt50_loss1", False, "bbr", ""),
                  ("rtt150_loss0", False, "bbr", ""), ("rtt150_loss1", False, "bbr", ""), ("shaped50_rtt10", False, "bbr", ""), ("shaped50_rtt50", False, "bbr", ""),
                  ("shaped50_rtt150", False, "bbr", ""), ("shaped50_rtt150", False, "cubic", ""), ("shaped50_rtt50", True, "bbr", ""), ("shaped50_rtt150", True, "bbr", ""),
                  ("shaped50_rtt50", "queues", "bbr", ""), ("shaped50_rtt150", "queues", "bbr", ""),
                  ("rtt50_loss1", False, "cubic", ""), ("shaped50_rtt50", False, "bbr", "2.0"), ("shaped50_rtt150", False, "bbr", "2.0"),
                  ("shaped50_rtt50", False, "bbr", "off"), ("shaped50_rtt150", False, "bbr", "off")]
    if args.set == "smoke":
        event_runs = [("rtt50_loss0", False, "bbr", ""), ("shaped50_rtt150", False, "bbr", "")]
    BOTTLENECK["kind"] = args.bottleneck
    if args.set == "controllers":
        try:
            run_controllers(args, certs, out)
        finally:
            teardown()
        return 0
    try:
        if args.set == "profile":
            for profile_name in ("shaped50_rtt10", "shaped50_rtt50"):
                label = f"profile_{profile_name}_bbr"
                setup(PROFILES[profile_name], False, out)
                data = out / f"{label}.perf.data"
                wrapper = [args.perf, "record", "-F", "1999", "-g", "-o", str(data), "--"]
                server, client = run_pair(args.binary, certs, ["--cc", "bbr"], ["--scenario", "events_behind_bulk", "--cc", "bbr", "--bulk-mib", "128", "--cap-s", "75"], 150, out,
                                          label, client_wrapper=wrapper)
                record(results, label, server, client, PROFILES[profile_name])
                for sort in ("comm", "comm,dso,sym"):
                    report = sh(["sudo", args.perf, "report", "-f", "-i", str(data), "--stdio", "--no-children", "-g", "none", "--sort", sort, "--percent-limit", "0.3"])
                    print(f"== perf {label} by {sort}\n" + report.stdout[:30000] + report.stderr[-2000:], flush=True)
        if args.set in ("all", "events", "smoke"):
            for profile_name, dscp, cc, cap in event_runs:
                label = f"events_{profile_name}{'_dscp' if dscp is True else '_queues' if dscp else ''}_{cc}{'_cap' + cap if cap else ''}"
                setup(PROFILES[profile_name], bool(dscp), out)
                cap_args = ["--cap", "off"] if cap == "off" else (["--cap-factor", cap] if cap else [])
                common = ["--cc", cc, "--bulk-mib", str(args.bulk_mib), "--cap-s", "75", "--second-mib", str(args.second_mib)] + cap_args
                marks = ["--events-dscp", "46"] if dscp is True else []
                server, client = run_pair(args.binary, certs, ["--cc", cc] + marks, ["--scenario", "events_behind_bulk"] + common + marks, 150, out, label)
                record(results, label, server, client, PROFILES[profile_name])
                if not server or not client or server.get("corrupt", 1) != 0:
                    failures += 1
            if args.reference:
                for profile_name in ("shaped50_rtt10", "shaped50_rtt50", "shaped50_rtt150"):
                    setup(PROFILES[profile_name], False, out)
                    label = f"reference_{profile_name}"
                    reference = run_reference(args.reference, certs, out, label, args.bulk_mib)
                    results.append({"name": label, "client": reference})
                    print(json.dumps({"name": label, "client": reference}), flush=True)
                    ours = next((entry["client"] for entry in results if entry["name"] == f"events_{profile_name}_bbr"), {})
                    raw = reference.get("cpu_us_per_kib", -1.0)
                    print(f"reference {profile_name}: raw picoquic sender process {raw:.2f} us/KiB at {reference.get('goodput_mbit_s', 0):.1f} Mbit/s; ours on this runner: network thread "
                          f"{ours.get('stack_cpu_us_per_kib', -1):.2f} ({ours.get('stack_cpu_us_per_kib', -1) / raw if raw > 0 else -1:.2f}x), client process "
                          f"{ours.get('cpu_us_per_kib', -1):.2f} ({ours.get('cpu_us_per_kib', -1) / raw if raw > 0 else -1:.2f}x)", flush=True)
        if args.set in ("all", "extras"):
            setup(PROFILES["plain"], False, out)
            server, client = run_pair(args.binary, certs, [], ["--scenario", "events_behind_bulk", "--event-hz", "0", "--baseline-s", "0.2", "--bulk-mib", "1024", "--cap-s", "60"], 120, out, "throughput_plain")
            record(results, "throughput_plain", server, client)
            setup(PROFILES["rtt50_loss0"], False, out)
            server, client = run_pair(args.binary, certs, [], ["--scenario", "batching"], 120, out, "batching")
            record(results, "batching", server, client)
            server, client = run_pair(args.binary, certs, ["--verify", "on", "--break-at", "0.4", "--total-bytes", str(192 * 1024 * 1024)],
                                      ["--scenario", "resume", "--bulk-mib", "192", "--cap-s", "90"], 150, out, "resume")
            record(results, "resume", server, client)
            for profile_name, attempts in (("rtt10_loss1", 600), ("rtt50_loss1", 300)):
                setup(PROFILES[profile_name], False, out)
                server, client = run_pair(args.binary, certs, [], ["--scenario", "handshakes", "--attempts", str(attempts), "--handshake-ms", "4000"], 600, out, f"handshakes_{profile_name}")
                record(results, f"handshakes_{profile_name}", server, client, PROFILES[profile_name])
            setup(PROFILES["shaped50_rtt10"], False, out)
            sh(ns(NS_CLIENT) + ["ip", "addr", "add", f"{IP_CLIENT_SECOND}/24", "dev", IF_CLIENT])
            sh(ns(NS_CLIENT) + ["sysctl", "-w", "net.ipv4.conf.all.promote_secondaries=1", f"net.ipv4.conf.{IF_CLIENT}.promote_secondaries=1"])
            signals = out / "signals"
            signals.mkdir(exist_ok=True)
            for stale in signals.iterdir():
                stale.unlink()
            server, client = run_pair(args.binary, certs, ["--verify", "on"], ["--scenario", "migrate", "--bulk-mib", "48", "--cap-s", "60", "--signal-dir", str(signals)], 150, out, "migrate",
                                      switch_watcher(signals))
            record(results, "migrate", server, client, PROFILES["shaped50_rtt10"])
            setup(PROFILES["shaped50_rtt50"], False, out)
            servers, client = run_hub(args.binary, certs, 8, ["--bulk-mib", "256", "--cap-s", "90"], 150, out, "hub_shaped50_rtt50")
            entry = {"name": "hub_shaped50_rtt50", "servers": servers, "client": client, "bottleneck": queue_summary(PROFILES["shaped50_rtt50"]["rate"], 25.0)}
            results.append(entry)
            print(json.dumps(entry), flush=True)
            setup(PROFILES["rtt10_loss0"], False, out)
            sh(ns(NS_CLIENT) + ["iptables", "-A", "OUTPUT", "-p", "udp", "-j", "DROP"])
            server, client = run_pair(args.binary, certs, [], ["--scenario", "unreachable", "--handshake-ms", "3000", "--connect-s", "15"], 60, out, "unreachable")
            record(results, "unreachable", server, client)
    finally:
        teardown()
    (out / f"results-{args.arch}.json").write_text(json.dumps(results, indent=1), encoding="utf-8")
    problems = check_budgets(results, args.arch) if args.set == "all" else []
    for problem in problems:
        print("over budget: " + problem, flush=True)
    return 0 if failures == 0 and not problems else 1


if __name__ == "__main__":
    sys.exit(main())

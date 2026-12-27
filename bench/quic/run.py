#!/usr/bin/env python3
"""Runs the QUIC benchmark between two network namespaces joined by a veth pair, with a queue of its own in each direction; on macOS, over loopback through
dummynet pipes instead, for the perf gate's Wi-Fi case against the Apple build."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import signal
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import budgets  # noqa: E402

NS_CLIENT, NS_SERVER = "dvc", "dvs"
IF_CLIENT, IF_SERVER = "vc", "vs"
IP_CLIENT, IP_SERVER = "10.77.0.1", "10.77.0.2"
# macOS has no network namespaces: both ends run on loopback and pf hands the port's packets to a dummynet pipe each way.
MAC = sys.platform == "darwin"
if MAC:
    IP_CLIENT = IP_SERVER = "127.0.0.1"
DUMMYNET_QUEUE = "1024Kbytes"  # the most a pipe holds on macOS (1 MiB), against the Linux paths' token-bucket limits
IP_CLIENT_SECOND = "10.77.0.3"
PORT = 4466
# Plain picoquic with our stack's picoquic settings (loop.cpp start() and quic_bench's windows), so every comparison is like with like.
PICOQUIC_AS_OURS = ["--cc", "bbr-R", "--train", "1", "--max-ack-delay-us", "1000", "--pmtud", "required", "--socket-buffer", str(32 * 1024 * 1024),
                    "--win-stream", str(64 * 1024 * 1024), "--win-conn", str(128 * 1024 * 1024)]
if MAC:  # macOS refuses a socket buffer over kern.ipc.maxsockbuf where Linux grants less; our stack then takes the largest it accepts, so plain picoquic asks for that.
    MAC_SOCKET_BUFFER = min(32 * 1024 * 1024, int(subprocess.run(["sysctl", "-n", "kern.ipc.maxsockbuf"], capture_output=True, text=True).stdout.strip() or 0))
    PICOQUIC_AS_OURS[PICOQUIC_AS_OURS.index("--socket-buffer") + 1] = str(MAC_SOCKET_BUFFER)
UNSHAPED_QUEUE = 250000
SHAPED_QUEUE = 1000
# netem only delays and its loss rule drops; a shaped path's rate is a token bucket that splits GSO trains and holds 1000 full-size frames in bytes (240 ms at 50 Mbit/s).
BOTTLENECK = {"kind": "tbf"}
TBF_LIMIT_BYTES = 1000 * 1514
TBF_BURST_BYTES = 2 * 1514
TBF_SPLIT_BYTES = 1514  # one full frame: the largest packet passes whole, a train of two or more is split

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


def tbf_burst(rate_kbit: int) -> int:
    return max(TBF_BURST_BYTES, rate_kbit * 1000 // 8 // 1000)  # a millisecond of bytes at rate


# Normal use, each bucket splitting GSO trains before its queue as a switch or an access point does (N1-settings, wave 8).
PROFILES.update({
    "wifi100_rtt10_s": {"rtt": 10, "jitter": 2, "loss": 0.0, "rate": 100000, "tbf_limit": 3000000, "split_gso": True},
    "lan1g_rtt0.5_s": {"rtt": 0.5, "jitter": 0, "loss": 0.0, "rate": 1000000, "tbf_limit": 1500000, "tbf_burst": tbf_burst(1000000), "split_gso": True},
    "shaped50_rtt50_s": dict(PROFILES["shaped50_rtt50"], split_gso=True),
    "fast200_rtt150_s": dict(PROFILES["fast200_rtt150"], split_gso=True),
})


def sh(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, text=True, capture_output=True)


def ns(name: str) -> list[str]:
    return [] if MAC else ["sudo", "ip", "netns", "exec", name]


def teardown() -> None:
    if MAC:
        sh(["sudo", "pfctl", "-d"])
        sh(["sudo", "dnctl", "-q", "flush"])
        return
    for name in (NS_CLIENT, NS_SERVER):
        sh(["sudo", "ip", "netns", "del", name])


def setup_mac(profile: dict, out: pathlib.Path) -> None:
    """The path on loopback: the port's packets toward the server through a pipe with the rate, half the round trip and the loss, the replies through one
    with the other half; dummynet has no jitter and holds at most 1 MiB."""
    teardown()
    forward = ["sudo", "dnctl", "pipe", "1", "config", "delay", f"{profile['rtt'] / 2:g}", "queue", DUMMYNET_QUEUE]
    if profile["rate"]:
        forward += ["bw", f"{profile['rate']}Kbit/s"]
    if profile["loss"]:
        forward += ["plr", f"{profile['loss'] / 100:g}"]
    back = ["sudo", "dnctl", "pipe", "2", "config", "delay", f"{profile['rtt'] / 2:g}", "queue", DUMMYNET_QUEUE]
    rules = out / "dummynet.pf"
    rules.write_text(f"dummynet in quick on lo0 proto udp from any to any port {PORT} pipe 1\n"
                     f"dummynet in quick on lo0 proto udp from any port {PORT} to any pipe 2\n", encoding="utf-8")
    log = []
    for command in (forward, back, ["sudo", "pfctl", "-E"], ["sudo", "pfctl", "-f", str(rules)], ["sudo", "dnctl", "pipe", "show"], ["sudo", "pfctl", "-s", "dummynet"]):
        done = sh(command)
        log.append("$ " + " ".join(command) + "\n" + done.stdout + done.stderr)
        if done.returncode != 0 and command[-1] != "dummynet":
            raise RuntimeError("network setup failed: " + " ".join(command) + "\n" + done.stderr)
    (out / "network.txt").write_text("\n".join(log), encoding="utf-8")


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
    elif profile["rate"]:
        run(["tc", "qdisc", "add", "dev", iface, "root", "handle", "1:", "netem", "limit", str(UNSHAPED_QUEUE)] + delay_args(profile))
        split = ["peakrate", "10gbit", "mtu", str(TBF_SPLIT_BYTES)] if profile.get("split_gso") else []
        run(["tc", "qdisc", "add", "dev", iface, "parent", "1:1", "handle", "10:", "tbf", "rate", f"{profile['rate']}kbit", "burst",
             str(profile.get("tbf_burst", TBF_BURST_BYTES)), "limit", str(profile.get("tbf_limit", TBF_LIMIT_BYTES))] + split)
    elif profile["rtt"]:
        run(["tc", "qdisc", "add", "dev", iface, "root", "netem", "limit", str(limit)] + delay_args(profile))
    if profile["loss"] > 0:
        run(["iptables", "-I", "INPUT", "1", "-i", iface, "-p", "udp", "-m", "statistic", "--mode", "random", "--probability", f"{profile['loss'] / 100:.6f}", "-j", "DROP"])


def setup(profile: dict, honour_dscp: bool, out: pathlib.Path) -> None:
    if MAC:
        setup_mac(profile, out)
        return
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
    return "" if MAC else sh(ns(NS_CLIENT) + ["tc", "-s", "qdisc", "show", "dev", IF_CLIENT]).stdout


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
        QUEUE.append(max(values, default=0))  # a parent's backlog already counts its children's
        counts = qdisc_counts(text)
        if counts:
            TBF_QUEUE.append(counts.get("tbf_backlog_bytes", 0))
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
    command = ns(name) + ([] if MAC else ["taskset", "-c", cores]) + (wrapper or []) + [binary] + args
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


def run_reference(binary: str, certs: dict, out: pathlib.Path, label: str, bulk_mib: int, client_wrapper: list[str] | None = None) -> dict:
    """Raw picoquic's sender on its select loop with our picoquic settings, on the path set up now: the CPU yardstick measured on this runner."""
    common = ["--port", str(PORT)] + PICOQUIC_AS_OURS + ["--cap", "off", "--chunk", "16384"]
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


def json_lines(text: str, prefix: str = "{") -> list[dict]:
    rows = []
    for line in text.splitlines():
        line = line.strip()
        if line.startswith(prefix) and line.endswith("}"):
            try:
                rows.append(json.loads(line[line.index("{"):]))
            except ValueError:
                pass
    return rows


def stop(process: subprocess.Popen[str], timeout: int = 30) -> tuple[str, str]:
    process.terminate()
    try:
        return process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()
        return process.communicate()


def wait_all(processes: list[subprocess.Popen[str]], timeout: int) -> list[tuple[str, str]]:
    deadline = time.time() + timeout
    outputs = []
    for process in processes:
        try:
            outputs.append(process.communicate(timeout=max(1.0, deadline - time.time())))
        except subprocess.TimeoutExpired:
            process.kill()
            outputs.append(process.communicate())
    return outputs


def peer_certs(out: pathlib.Path, peers: int) -> list[dict]:
    """A key and certificate per peer: a stack holds one link per peer identity, as the node holds one per iPad or node."""
    certs = []
    for k in range(peers):
        key, cert = out / f"peer{k}.key", out / f"peer{k}.crt"
        if not cert.exists():
            subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-sha256", "-days", "2", "-subj",
                            f"/CN=peer{k}", "-keyout", str(key), "-out", str(cert)], check=True, capture_output=True)
            os.chmod(key, 0o644)
        certs.append({"cert": str(cert), "key": str(key)})
    return certs


def median_ms(times_us: list[float]) -> float | None:
    """None when a link has no figure: the recorded commit's program doesn't print them all."""
    return round(budgets.median(times_us) / 1000.0, 3) if min(times_us) > 0 else None


def gate_figures(links: list[dict], peers: int) -> dict:
    """One run of the perf gate, from the receiver: the links' median event p50 idle, loaded and added, the worst link's steady p99, and goodput over the whole span."""
    done = [link for link in links if link["done"] and link["steady"] and link["baseline"]]
    if len(done) < peers:
        return {"links_done": len(done), "why": f"{len(done)} of {peers} links finished with events measured"}
    added = sorted((link["steady_p50_us"] - link["baseline_p50_us"]) / 1000.0 for link in done)
    middle = len(added) // 2
    span = (max(link["end"] for link in done) - min(link["first"] for link in done)) / 1e9
    total = sum(link["bytes"] for link in done)
    return {"links_done": len(done), "event_p50_added_ms": round(added[middle] if len(added) % 2 else (added[middle - 1] + added[middle]) / 2, 3),
            "event_idle_p50_ms": median_ms([link["idle_arrival_us"] for link in done]),
            "event_loaded_p50_ms": median_ms([link["loaded_arrival_us"] for link in done]),
            "steady_p99_ms": round(max(link["steady_p99_us"] for link in done) / 1000.0, 3), "goodput_mbit": round(total * 8 / span / 1e6, 2) if span > 0 else None,
            "bytes": total}


def gate_ours(binary: str, certs: dict, out: pathlib.Path, case: dict, label: str) -> dict:
    """The product layout: each peer its own process and stack, into one receiving stack that holds every link."""
    peers = case["peers"]
    receiver = launch(NS_SERVER, "2,3", binary, ["--role", "receiver", "--listen", f"{IP_SERVER}:{PORT}", "--peers", str(peers), "--cert", certs["server_cert"],
                                                 "--key", certs["server_key"], "--stamp-events", "on"])
    time.sleep(1.0)
    clients = [launch(NS_CLIENT, "0,1", binary, ["--role", "client", "--host", IP_SERVER, "--port", str(PORT), "--cert", peer["cert"], "--key", peer["key"],
                                                 "--scenario", "events_behind_bulk", "--bulk-mib", str(case["bulk_mib"] // peers), "--cap-s", str(case["cap_s"]),
                                                 "--second-mib", "0", "--event-hz", "120", "--baseline-s", "3", "--connect-s", "40"])
               for peer in peer_certs(out, peers)]
    outputs = wait_all(clients, case["cap_s"] + 120)
    time.sleep(0.5)
    receiver_out, receiver_err = stop(receiver)
    (out / f"{label}.receiver.log").write_text(receiver_out + "\n--- stderr ---\n" + receiver_err[-20000:], encoding="utf-8")
    for k, (client_out, client_err) in enumerate(outputs[:2]):
        (out / f"{label}.client{k}.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
    rows = json_lines(receiver_out)
    links = [{"first": row.get("bulk_first_ns", 0), "end": row.get("bulk_done_ns", 0), "bytes": row.get("bulk_bytes", 0), "done": bool(row.get("bulk_done_ns")),
              "baseline": row.get("baseline_events", 0), "steady": row.get("steady_events", 0), "baseline_p50_us": row.get("baseline_p50_us", 0),
              "steady_p50_us": row.get("steady_p50_us", 0), "steady_p99_us": row.get("steady_p99_us", 0), "idle_arrival_us": row.get("idle_before_p50_us", 0),
              "loaded_arrival_us": row["before_p50_us"]} for row in rows if row.get("role") == "receiver"]
    figures = gate_figures(links, peers)
    totals = next((row for row in rows if row.get("role") == "receiver_totals"), {})
    sent = [last_json(client_out) for client_out, _ in outputs]
    tx_ns = sum(client["stack_cpu_ns"] for client in sent) if all(client.get("stack_cpu_ns") for client in sent) else 0  # Unknown when one client has no result.
    bulks = [link["bytes"] for link in links if link["done"]]
    kib = sum(bulks) / 1024.0 if len(bulks) >= peers else 0  # The CPU cost needs every link's bulk, not its events.
    receivers = [row for row in rows if row.get("role") == "receiver"]
    worst = max(receivers, key=lambda row: row.get("steady_p99_us", 0), default={})
    figures["p99_split"] = {"link_p99_ms": worst.get("steady_p99_us", 0) / 1000.0, "before_p99_ms": worst.get("before_p99_us", -1) / 1000.0,
                            "after_p99_ms": worst.get("after_p99_us", -1) / 1000.0, "tail_before_ms": round(worst.get("tail_before_us", -1) / 1000.0, 3),
                            "tail_after_ms": round(worst.get("tail_after_us", -1) / 1000.0, 3), "stamped": worst.get("stamped", 0), "slowest": worst.get("slowest", []),
                            "loop_busy_longest_ms": totals.get("loop_busy_longest_us", -1) / 1000.0, "loop_busy_ended_ms": totals.get("loop_busy_ended_ms"),
                            "loop_passes_over_5ms": totals.get("loop_passes_over_5ms")}
    figures["reader"] = {key: totals.get(key) for key in ("reader_cpu_ms", "reader_pass_longest_ms", "reader_pass_longest_at_ms", "reader_passes_over_5ms",
                                                          "receive_call_longest_ms", "receive_call_longest_at_ms", "receive_calls_over_5ms")}
    figures["rx_loop"] = {key: totals.get(key) for key in ("loop_iterations", "wakeups", "socket_receive_calls", "datagrams_received", "send_calls", "segments_sent")}
    figures["receiver_packets"] = {"sent": sum(row.get("link", {}).get("packets_sent", 0) for row in receivers),
                                   "progress_messages": sum(row.get("link", {}).get("progress_messages", 0) for row in receivers)}
    figures.update({"rx_cpu_us_per_kib": totals.get("stack_cpu_us_per_kib"), "tx_cpu_us_per_kib": round(tx_ns / 1000.0 / kib, 3) if kib and tx_ns else None,
                    "tx_settle_cpu_ms": round(sum(client.get("settle_cpu_ns", 0) for client in sent) / 1e6, 1),
                    "connect_errors": sum(client.get("connect_errors", 0) for client in sent),
                    "settings": {"receiver": next((row.get("settings") for row in rows if row.get("role") == "receiver"), None),
                                 "sender": sent[0].get("settings") if sent else None},
                    "rx_timeline": totals.get("timeline"), "tx_timeline": sent[0].get("timeline") if sent else None})
    return figures


def reference_hands_up(reference: str) -> bool:
    """Whether plain picoquic's loop hands up two packets that came together with none after them, before anything is measured against it."""
    done = sh([reference, "--role", "server", "--duty", "loop-check", "--port", str(PORT)])
    print(done.stdout.strip() or f"loop-check ended with {done.returncode}: {done.stderr[-2000:]}", flush=True)
    return done.returncode == 0


def gate_raw(reference: str, certs: dict, out: pathlib.Path, case: dict, label: str) -> dict:
    """Plain picoquic in the same layout: a sender process per peer, one receiver process holding every connection, with our picoquic settings."""
    peers = case["peers"]
    common = ["--port", str(PORT)] + PICOQUIC_AS_OURS + ["--cap", "off", "--event-hz", "120"]
    samples = out / f"{label}.samples"
    receiver = launch(NS_SERVER, "2,3", reference, ["--role", "server", "--duty", "receiver", "--peers", str(peers), "--samples", str(samples), "--cert", certs["server_cert"],
                                                    "--key", certs["server_key"]] + common)
    time.sleep(1.0)
    senders = [launch(NS_CLIENT, "0,1", reference, ["--role", "client", "--duty", "sender", "--host", IP_SERVER, "--bulk-bytes", str(case["bulk_mib"] // peers * 1024 * 1024),
                                                    "--cap-seconds", str(case["cap_s"]), "--warmup", "0.5", "--baseline", "3"] + common) for _ in range(peers)]
    outputs = wait_all(senders, case["cap_s"] + 120)
    try:
        receiver_out, receiver_err = receiver.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        receiver_out, receiver_err = stop(receiver)
    (out / f"{label}.receiver.log").write_text(receiver_out + "\n--- stderr ---\n" + receiver_err[-20000:], encoding="utf-8")
    for k, (sender_out, sender_err) in enumerate(outputs[:2]):
        (out / f"{label}.client{k}.log").write_text(sender_out + "\n--- stderr ---\n" + sender_err[-20000:], encoding="utf-8")
    links = []
    rows = json_lines(receiver_out, "RECEIVER {")
    for row in rows:
        path = pathlib.Path(f"{samples}.{row.get('conn')}")
        first, end = row.get("rx_first_ns", 0), row.get("rx_last_ns", 0)
        baseline, steady = [], []
        if path.exists() and first and end > first:
            steady_from = first + (end - first) * 3 // 10
            for line in path.read_text(encoding="utf-8").splitlines():
                phase, delay, sent = (int(value) for value in line.split(","))
                if phase == 0:
                    baseline.append(delay)
                elif phase == 1 and steady_from <= sent <= end:
                    steady.append(delay)
            path.unlink()
        baseline.sort()
        steady.sort()
        links.append({"first": first, "end": end, "bytes": row.get("bulk_bytes", 0), "done": row.get("done") is True, "baseline": len(baseline), "steady": len(steady),
                      "baseline_p50_us": baseline[len(baseline) // 2] if baseline else 0, "steady_p50_us": steady[len(steady) // 2] if steady else 0,
                      "steady_p99_us": steady[min(len(steady) - 1, len(steady) * 99 // 100)] if steady else 0})
        links[-1].update({"idle_arrival_us": links[-1]["baseline_p50_us"], "loaded_arrival_us": links[-1]["steady_p50_us"]})
    figures = gate_figures(links, peers)
    kib = figures.get("bytes", 0) / 1024.0
    started = [row["rx_cpu0_ns"] for row in rows if row.get("rx_cpu0_ns")]
    ended = [row["rx_cpu_end_ns"] for row in rows if row.get("rx_cpu_end_ns")]
    results = [json.loads(line[len("RESULT "):]) for sender_out, _ in outputs for line in sender_out.splitlines() if line.startswith("RESULT {")]
    tx_ns = sum(result.get("sender_cpu_ns", 0) for result in results)
    timeline = next((json.loads(line[len("TIMELINE "):]) for line in receiver_out.splitlines() if line.startswith("TIMELINE {")), {})
    figures.update({"rx_cpu_us_per_kib": round((max(ended) - min(started)) / 1000.0 / kib, 3) if kib and started and ended else None,
                    "tx_cpu_us_per_kib": round(tx_ns / 1000.0 / kib, 3) if kib and tx_ns else None,
                    "settings": {"receiver": rows[0].get("settings") if rows else None, "sender": results[0].get("settings") if results else None},
                    "receiver_packets": {"sent": sum(row.get("packets_sent", 0) for row in rows)},
                    "rx_timeline": timeline.get("points"), "tx_timeline": results[0].get("timeline") if results else None})
    return figures


def make_certs(out: pathlib.Path) -> dict:
    certs = {}
    for role in ("server", "client"):
        key, cert = out / f"{role}.key", out / f"{role}.crt"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-sha256", "-days", "2", "-subj", f"/CN={role}",
                        "-keyout", str(key), "-out", str(cert)], check=True, capture_output=True)
        os.chmod(key, 0o644)
        certs[f"{role}_cert"], certs[f"{role}_key"] = str(cert), str(key)
    return certs


def record(results: list, name: str, server: dict, client: dict, profile: dict | None = None) -> dict:
    shaped = profile or {"rate": None, "rtt": 0}
    entry = {"name": name, "server": server, "client": client, "bottleneck": queue_summary(shaped["rate"], shaped["rtt"] / 2)}
    results.append(entry)
    print(json.dumps(entry), flush=True)
    return entry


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


def record_cpus(perf: str, data: pathlib.Path) -> subprocess.Popen[str]:
    """perf samples every CPU with call chains until stopped: the processes pinned there and the kernel work they cause, whatever their namespace."""
    recorder = subprocess.Popen(["sudo", perf, "record", "-F", "999", "-a", "-g", "-o", str(data)], text=True, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE)
    time.sleep(1.0)
    return recorder


def stop_recording(recorder: subprocess.Popen[str]) -> str:
    recorder.send_signal(signal.SIGINT)
    try:
        _, err = recorder.communicate(timeout=60)
    except subprocess.TimeoutExpired:
        sh(["sudo", "pkill", "-INT", "-f", "perf record"])
        _, err = recorder.communicate(timeout=60)
    return err[-2000:]


def sampled(fn):
    """Runs fn with the bottleneck sampler going, as run_pair does for our stack's rows."""
    QUEUE.clear()
    TBF_QUEUE.clear()
    stop = threading.Event()
    sampler = threading.Thread(target=sample_queue, args=(stop,), daemon=True)
    sampler.start()
    try:
        return fn()
    finally:
        stop.set()
        sampler.join()


def events_row(binary: str, certs: dict, out: pathlib.Path, results: list, profile_name: str, dscp, cc: str, bulk_mib: int, second_mib: int, label: str = "") -> dict:
    """One events-behind-bulk run: events every few milliseconds behind a bulk record on the path, then a second burst after a pause."""
    label = label or f"events_{profile_name}{'_dscp' if dscp is True else '_queues' if dscp else ''}_{cc}"
    setup(PROFILES[profile_name], bool(dscp), out)
    common = ["--cc", cc, "--bulk-mib", str(bulk_mib), "--cap-s", "75", "--second-mib", str(second_mib)]
    marks = ["--events-dscp", "46" if dscp is True else "0"] if dscp else []  # the queues row stays unmarked, as the control
    server, client = run_pair(binary, certs, ["--cc", cc] + marks, ["--scenario", "events_behind_bulk"] + common + marks, 150, out, label)
    return record(results, label, server, client, PROFILES[profile_name])


def reference_row(binary: str, certs: dict, out: pathlib.Path, results: list, profile_name: str, bulk_mib: int, label: str = "") -> dict:
    """Raw picoquic on its select loop with BBR and no cap, on the same path: the denominator of the latency ratios."""
    label = label or f"reference_{profile_name}"
    setup(PROFILES[profile_name], False, out)
    reference = sampled(lambda: run_reference(binary, certs, out, label, bulk_mib))
    profile = PROFILES[profile_name]
    entry = {"name": label, "client": reference, "bottleneck": queue_summary(profile["rate"], profile["rtt"] / 2)}
    entry["bottleneck"].update(qdisc_counts(backlog_samples()))
    results.append(entry)
    print(json.dumps(entry), flush=True)
    return entry


def throughput_row(binary: str, certs: dict, out: pathlib.Path, results: list, label: str = "throughput_plain") -> dict:
    setup(PROFILES["plain"], False, out)
    server, client = run_pair(binary, certs, [], ["--scenario", "events_behind_bulk", "--event-hz", "0", "--baseline-s", "0.2", "--bulk-mib", "1024", "--cap-s", "60"], 120, out,
                              label)
    return record(results, label, server, client)


def batching_row(binary: str, certs: dict, out: pathlib.Path, results: list, label: str = "batching") -> dict:
    setup(PROFILES["rtt50_loss0"], False, out)
    server, client = run_pair(binary, certs, [], ["--scenario", "batching"], 120, out, label)
    return record(results, label, server, client)


def resume_row(binary: str, certs: dict, out: pathlib.Path, results: list, label: str = "resume") -> dict:
    setup(PROFILES["rtt50_loss0"], False, out)
    server, client = run_pair(binary, certs, ["--verify", "on", "--break-at", "0.4", "--total-bytes", str(192 * 1024 * 1024)],
                              ["--scenario", "resume", "--bulk-mib", "192", "--cap-s", "90"], 150, out, label)
    return record(results, label, server, client)


def handshakes_row(binary: str, certs: dict, out: pathlib.Path, results: list, profile_name: str, attempts: int, label: str = "") -> dict:
    label = label or f"handshakes_{profile_name}"
    setup(PROFILES[profile_name], False, out)
    server, client = run_pair(binary, certs, [], ["--scenario", "handshakes", "--attempts", str(attempts), "--handshake-ms", "4000"], 600, out, label)
    entry = record(results, label, server, client, PROFILES[profile_name])
    if client.get("errored_first") or client.get("never_up"):
        print(label + ": first failure: " + client.get("first_failure", "") + " | " + client.get("first_close", "") + " | " + client.get("never_up_detail", ""), flush=True)
    return entry


def migrate_row(binary: str, certs: dict, out: pathlib.Path, results: list, label: str = "migrate") -> dict:
    setup(PROFILES["shaped50_rtt10"], False, out)
    sh(ns(NS_CLIENT) + ["ip", "addr", "add", f"{IP_CLIENT_SECOND}/24", "dev", IF_CLIENT])
    sh(ns(NS_CLIENT) + ["sysctl", "-w", "net.ipv4.conf.all.promote_secondaries=1", f"net.ipv4.conf.{IF_CLIENT}.promote_secondaries=1"])
    signals = out / "signals"
    signals.mkdir(exist_ok=True)
    for stale in signals.iterdir():
        stale.unlink()
    server, client = run_pair(binary, certs, ["--verify", "on"], ["--scenario", "migrate", "--bulk-mib", "48", "--cap-s", "60", "--signal-dir", str(signals)], 150, out, label,
                              switch_watcher(signals))
    return record(results, label, server, client, PROFILES["shaped50_rtt10"])


def hub_row(binary: str, certs: dict, out: pathlib.Path, results: list, label: str = "hub_shaped50_rtt50") -> dict:
    setup(PROFILES["shaped50_rtt50"], False, out)
    servers, client = run_hub(binary, certs, 8, ["--bulk-mib", "256", "--cap-s", "90"], 150, out, label)
    entry = {"name": label, "servers": servers, "client": client, "bottleneck": queue_summary(PROFILES["shaped50_rtt50"]["rate"], 25.0)}
    results.append(entry)
    print(json.dumps(entry), flush=True)
    return entry


def unreachable_row(binary: str, certs: dict, out: pathlib.Path, results: list, label: str = "unreachable") -> dict:
    setup(PROFILES["rtt10_loss0"], False, out)
    sh(ns(NS_CLIENT) + ["iptables", "-A", "OUTPUT", "-p", "udp", "-j", "DROP"])
    server, client = run_pair(binary, certs, [], ["--scenario", "unreachable", "--handshake-ms", "3000", "--connect-s", "15"], 60, out, label)
    return record(results, label, server, client)


def worlds_row(binary: str, certs: dict, out: pathlib.Path, results: list, label: str) -> dict:
    """An iPad's world and the main node's in one process over loopback: "wires" for taps over a wire and a step without one, "streams" for records that skip the step."""
    program = str(pathlib.Path(binary).with_name(f"bench_{label}"))
    done = subprocess.run([program, certs["server_cert"], certs["server_key"], certs["client_cert"], certs["client_key"]],
                          text=True, capture_output=True, timeout=300)
    (out / f"{label}.log").write_text(done.stdout + "\n--- stderr ---\n" + done.stderr, encoding="utf-8")
    entry = {"name": label, label: last_json(done.stdout)}
    results.append(entry)
    print(json.dumps(entry), flush=True)
    done.check_returncode()
    return entry


def bulk_arrived(server: dict, client: dict) -> bool:
    """Whether the first bulk arrived whole; the client divides its CPU time by all of it, so a cut transfer would read as a cheap one."""
    return bool(client.get("first_done")) and bool(server.get("first_done"))


def event_metrics(entry: dict | None) -> dict:
    """The figures of one events-behind-bulk run that the budgets name; empty when the run failed."""
    if not entry:
        return {}
    server, client = entry.get("server") or {}, entry.get("client") or {}
    if not server or not client or "failed" in client or client.get("timeout"):
        return {}
    link = client.get("link", {})
    neck = entry.get("bottleneck", {})
    arrived = bulk_arrived(server, client)
    return {"steady_p50_added_ms": added_ms(entry, "steady", 50), "steady_p99_added_ms": added_ms(entry, "steady", 99),
            "steady_p99_abs_ms": server.get("steady_p99_us", -1) / 1000.0, "first_p99_added_ms": added_ms(entry, "loaded", 99),
            "second_p99_added_ms": added_ms(entry, "second", 99), "bulk_mbit": server.get("bulk_mbit"), "connect_errors": client.get("connect_errors"),
            "data_ahead_bytes": link.get("data_ahead_of_event_max"),
            "client_cpu_us_per_kib": client.get("cpu_us_per_kib") if arrived else None,
            "stack_cpu_us_per_kib": client.get("stack_cpu_us_per_kib") if arrived else None, "corrupt": server.get("corrupt"),
            "tbf_queue_ms_p50": neck.get("tbf_queue_ms_p50"), "tbf_queue_ms_p99": neck.get("tbf_queue_ms_p99")}


def reference_metrics(entry: dict | None) -> dict:
    reference = (entry or {}).get("client") or {}
    if not reference.get("bulk_bytes"):
        return {}
    neck = (entry or {}).get("bottleneck", {})
    return {"cpu_us_per_kib": reference.get("cpu_us_per_kib"), "bulk_mbit": reference.get("goodput_mbit_s"),
            "rtt_added_p50_ms": (reference.get("loaded_p50_us", -1) - reference.get("baseline_p50_us", -1)) / 1000.0,
            "rtt_added_p99_ms": (reference.get("loaded_p99_us", -1) - reference.get("baseline_p99_us", -1)) / 1000.0,
            "tbf_queue_ms_p50": neck.get("tbf_queue_ms_p50"), "tbf_queue_ms_p99": neck.get("tbf_queue_ms_p99")}


def extra_metrics(entry: dict | None) -> dict:
    """The figures of the bench's other rows that the budgets name, by the row's kind."""
    if not entry:
        return {}
    name = entry["name"]
    server, client = entry.get("server") or {}, entry.get("client") or {}
    if name.startswith("throughput"):
        return {"client_cpu_us_per_kib": client.get("cpu_us_per_kib"), "stack_cpu_us_per_kib": client.get("stack_cpu_us_per_kib"), "bulk_mbit": server.get("bulk_mbit")}
    if name.startswith("batching") and client.get("burst_events") and client.get("trickle_events"):
        return {"burst_packets_per_event": client["burst_packets"] / client["burst_events"], "trickle_packets_per_event": client["trickle_packets"] / client["trickle_events"]}
    if name.startswith("resume") and server:
        return {"records_twice": server.get("records_twice"), "records_done": server.get("records_done"), "corrupt": server.get("corrupt"),
                "resume_ms": server.get("resume_ms"), "resumes_applied": server.get("link", {}).get("resumes_applied")}
    if name.startswith("handshakes") and client:
        return {"never_up": client.get("never_up"), "errored_first": client.get("errored_first"), "p99_ms": client.get("p99_ms")}
    if name.startswith("migrate") and client and server:
        link = client.get("link", {})
        return {"connections": link.get("connections"), "downs": client.get("downs"), "network_changes": link.get("network_changes"),
                "moved_ms": client["moved_ms"] if client.get("moved_ms", -1) >= 0 else 1e9, "local_new": float(link.get("local_path", "").startswith(IP_CLIENT_SECOND + ":")),
                # The server's own path history: once the client's process ends, the closed port's ICMP moves the server back to the old address.
                "server_new": float("> " + IP_CLIENT_SECOND + ":" in server.get("link", {}).get("path_history", "")), "bulk_done": float(bool(client.get("bulk_done"))),
                "corrupt": server.get("corrupt")}
    if name.startswith("hub"):
        servers = entry.get("servers") or []
        complete = len(servers) == 8 and all(servers)
        return {"bulk_done": float(bool(client.get("bulk_done"))),
                "worst_p99_added_ms": max(added_ms({"server": s}, "steady", 99) for s in servers) if complete else None,
                "bulk_mbit": client.get("bulk_mib", 0) * 8 * 1.048576 / max(client.get("seconds", 1e9), 1e-3) if client else None,
                "data_ahead_bytes": client.get("data_ahead_of_event_max"), "stack_cpu_us_per_kib": client.get("stack_cpu_us_per_kib")}
    if name.startswith("unreachable") and client:
        return {"ups": client.get("ups"), "error_is_unreachable": float(client.get("error") == 6), "error_after_ms": client.get("error_after_ms")}
    return {}


def scoped_metrics(results: list) -> dict[str, dict]:
    """Every row's figures under the scope names the budget table uses."""
    by_name = {entry["name"]: entry for entry in results}
    scopes: dict[str, dict] = {}
    for name, entry in by_name.items():
        if name.startswith("events_") and name.endswith("_bbr"):
            scope = name[len("events_"):-len("_bbr")]
            scopes[scope] = event_metrics(entry)
            if scope.endswith("_dscp") and "steady_p99_added_ms" in scopes[scope]:
                scopes[scope]["marked_p99_added_ms"] = scopes[scope]["steady_p99_added_ms"]
        elif name.startswith("reference_"):
            scopes[name] = reference_metrics(entry)
        else:
            scopes[name] = extra_metrics(entry)
    for profile_name in ("shaped50_rtt10", "shaped50_rtt50", "shaped50_rtt150"):
        ours, raw = scopes.get(profile_name, {}), scopes.get(f"reference_{profile_name}", {})
        if ours.get("stack_cpu_us_per_kib") and raw.get("cpu_us_per_kib", -1) > 0:
            ours["cpu_ratio"] = ours["stack_cpu_us_per_kib"] / raw["cpu_us_per_kib"]
    return scopes


def evaluate(results: list, arch: str, tier: str) -> list[str]:
    """Judges every bench row of the table in the given tier on this run; a tracked figure prints beside its old bound and never fails."""
    scopes = scoped_metrics(results)
    problems: list[str] = []
    for row in budgets.rows_for("bench", tier):
        if row.scope not in scopes:
            print(f"budget {row.id}: not run here", flush=True)
            continue
        verdict = budgets.judge(row, [scopes[row.scope].get(row.metric)], arch)
        value = verdict.get("median")
        shown = "missing" if value is None else f"{value:.2f}"
        state = ("ok" if verdict["holds"] else "OVER BUDGET") if tier != "tracked" else ("within the old bound" if verdict["holds"] else "past the old bound")
        print(f"budget {row.id}: {row.metric} = {shown} {row.op} {verdict['bound']} {state}", flush=True)
        if tier != "tracked" and not verdict["holds"]:
            problems.append(f"{row.id}: {row.metric} = {shown}, needs {row.op} {verdict['bound']}")
    return problems


def cpu_model() -> str:
    if MAC:
        return sh(["sysctl", "-n", "machdep.cpu.brand_string"]).stdout.strip() or "unknown"
    machine = sh(["lscpu"]).stdout
    return next((line.split(":", 1)[1].strip() for line in machine.splitlines() if line.startswith("Model name")), "unknown")


EVENT_RUNS = [("rtt10_loss0", False, "bbr"), ("rtt10_loss1", False, "bbr"), ("rtt50_loss0", False, "bbr"), ("rtt50_loss1", False, "bbr"),
              ("rtt150_loss0", False, "bbr"), ("rtt150_loss1", False, "bbr"), ("shaped50_rtt10", False, "bbr"), ("shaped50_rtt50", False, "bbr"),
              ("shaped50_rtt150", False, "bbr"), ("shaped50_rtt150", False, "cubic"), ("shaped50_rtt50", True, "bbr"), ("shaped50_rtt150", True, "bbr"),
              ("shaped50_rtt50", "queues", "bbr"), ("shaped50_rtt150", "queues", "bbr"), ("rtt50_loss1", False, "cubic")]


# The queue controllers measured against one another on one path: picoquic's CUBIC, BBR, picoquic's delay-based C4, and BBR with picoquic's experimental bypass of the congestion window and pacer for priorities under 3 (the control stream and the events stream).
CONTROLLERS = {
    "cubic": ["--cc", "cubic"],
    "bbr": ["--cc", "bbr"],
    "c4": ["--cc", "c4"],
    "bbr_bypass": ["--cc", "bbr", "--bypass", "3"],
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
    summary["first_done"] = bulk_arrived(server, client)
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
                reference = run_reference(args.reference, certs, out, label, args.bulk_mib)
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
    parser.add_argument("--set", default="all", choices=("all", "events", "extras", "smoke", "profile", "controllers", "correctness"),
                        help="correctness: the structural rows every push gates on; the rest are the tracked matrix and never fail")
    parser.add_argument("--path", default="shaped50_rtt50", choices=tuple(PROFILES), help="the one path the controllers set runs on")
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--bottleneck", default="tbf", choices=("tbf",), help="a shaped path's rate is a token bucket that holds frames in bytes")
    parser.add_argument("--bulk-mib", type=int, default=256)
    parser.add_argument("--second-mib", type=int, default=32)
    parser.add_argument("--perf", default="perf")
    parser.add_argument("--reference", default="", help="raw picoquic (rt_picoquic_select), run on the shaped paths as the yardstick")
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    certs = make_certs(out)
    results: list = []
    failures = 0
    if args.set == "controllers":
        try:
            run_controllers(args, certs, out)
        finally:
            teardown()
        return 0
    event_runs = [("rtt50_loss0", False, "bbr"), ("shaped50_rtt150", False, "bbr")] if args.set == "smoke" else EVENT_RUNS
    try:
        if args.set == "correctness":
            batching_row(args.binary, certs, out, results)
            resume_row(args.binary, certs, out, results)
            unreachable_row(args.binary, certs, out, results)
            worlds_row(args.binary, certs, out, results, "wires")
            worlds_row(args.binary, certs, out, results, "streams")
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
            for profile_name, dscp, cc in event_runs:
                entry = events_row(args.binary, certs, out, results, profile_name, dscp, cc, args.bulk_mib, args.second_mib)
                if not entry["server"] or not entry["client"] or entry["server"].get("corrupt", 1) != 0:
                    failures += 1
            if args.reference:
                for profile_name in ("shaped50_rtt10", "shaped50_rtt50", "shaped50_rtt150"):
                    reference_row(args.reference, certs, out, results, profile_name, args.bulk_mib)
        if args.set in ("all", "extras"):
            throughput_row(args.binary, certs, out, results)
            batching_row(args.binary, certs, out, results)
            resume_row(args.binary, certs, out, results)
            for profile_name, attempts in (("rtt10_loss1", 600), ("rtt50_loss1", 300)):
                handshakes_row(args.binary, certs, out, results, profile_name, attempts)
            migrate_row(args.binary, certs, out, results)
            hub_row(args.binary, certs, out, results)
            unreachable_row(args.binary, certs, out, results)
    finally:
        teardown()
    (out / f"results-{args.arch}.json").write_text(json.dumps({"arch": args.arch, "cpu_model": cpu_model(), "set": args.set, "results": results}, indent=1),
                                                  encoding="utf-8")
    if args.set == "correctness":
        problems = evaluate(results, args.arch, "correctness")
        for problem in problems:
            print("over budget: " + problem, flush=True)
        return 0 if not problems else 1
    if args.set in ("all", "events", "extras"):
        evaluate(results, args.arch, "tracked")
    if failures:
        print(f"{failures} runs gave no result or corrupt bytes; tracked, not failing", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

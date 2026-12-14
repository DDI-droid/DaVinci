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
PORT = 4466
UNSHAPED_QUEUE = 250000
SHAPED_QUEUE = 1000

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


def sample_queue(stop: threading.Event) -> None:
    while not stop.is_set():
        QUEUE.append(sum(int(value) for value in re.findall(r"backlog (\d+)b", backlog_samples())))
        stop.wait(0.2)


def queue_summary(rate_kbit: int | None, one_way_ms: float) -> dict:
    values = sorted(QUEUE) or [0]

    def pick(q: float) -> int:
        return values[min(len(values) - 1, int(q * len(values)))]

    summary = {"queue_bytes_p50": pick(0.5), "queue_bytes_p99": pick(0.99), "queue_bytes_max": values[-1]}
    if rate_kbit:
        for name, q in (("p50", 0.5), ("p99", 0.99), ("max", 1.0)):
            summary[f"standing_queue_ms_{name}"] = round(max(0.0, pick(q) * 8 / rate_kbit - one_way_ms), 1)
    return summary


def last_json(text: str) -> dict:
    for line in reversed(text.strip().splitlines()):
        line = line.strip()
        if line.startswith("{") and line.endswith("}"):
            return json.loads(line)
    return {}


def launch(name: str, cores: str, binary: str, args: list[str]) -> subprocess.Popen[str]:
    command = ns(name) + ["taskset", "-c", cores, binary] + args
    return subprocess.Popen(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True)


def run_pair(binary: str, certs: dict, server_args: list[str], client_args: list[str], timeout: int, out: pathlib.Path, label: str) -> tuple[dict, dict]:
    server = launch(NS_SERVER, "2,3", binary, ["--role", "server", "--listen", f"{IP_SERVER}:{PORT}", "--cert", certs["server_cert"], "--key", certs["server_key"]] + server_args)
    time.sleep(1.0)
    QUEUE.clear()
    stop = threading.Event()
    sampler = threading.Thread(target=sample_queue, args=(stop,), daemon=True)
    sampler.start()
    client = launch(NS_CLIENT, "0,1", binary, ["--role", "client", "--host", IP_SERVER, "--port", str(PORT), "--cert", certs["client_cert"], "--key", certs["client_key"]] + client_args)
    try:
        client_out, client_err = client.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
        client_out += '\n{"timeout": true}'
    stop.set()
    sampler.join()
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


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--set", default="all", choices=("all", "events", "extras", "smoke"))
    parser.add_argument("--bulk-mib", type=int, default=256)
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
                  ("rtt50_loss1", False, "cubic", ""), ("shaped50_rtt50", False, "bbr", "1.25"), ("shaped50_rtt150", False, "bbr", "1.25"),
                  ("shaped50_rtt50", False, "bbr", "off"), ("shaped50_rtt150", False, "bbr", "off")]
    if args.set == "smoke":
        event_runs = [("rtt50_loss0", False, "bbr", ""), ("shaped50_rtt150", False, "bbr", "")]
    try:
        if args.set in ("all", "events", "smoke"):
            for profile_name, dscp, cc, cap in event_runs:
                label = f"events_{profile_name}{'_dscp' if dscp is True else '_queues' if dscp else ''}_{cc}{'_cap' + cap if cap else ''}"
                setup(PROFILES[profile_name], bool(dscp), out)
                cap_args = ["--cap", "off"] if cap == "off" else (["--cap-factor", cap] if cap else [])
                common = ["--cc", cc, "--bulk-mib", str(args.bulk_mib), "--cap-s", "75"] + cap_args
                marks = ["--events-dscp", "46"] if dscp is True else []
                server, client = run_pair(args.binary, certs, ["--cc", cc] + marks, ["--scenario", "events_behind_bulk"] + common + marks, 150, out, label)
                record(results, label, server, client, PROFILES[profile_name])
                if not server or not client or server.get("corrupt", 1) != 0:
                    failures += 1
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
            setup(PROFILES["rtt10_loss0"], False, out)
            sh(ns(NS_CLIENT) + ["iptables", "-A", "OUTPUT", "-p", "udp", "-j", "DROP"])
            server, client = run_pair(args.binary, certs, [], ["--scenario", "unreachable", "--handshake-ms", "3000", "--connect-s", "15"], 60, out, "unreachable")
            record(results, "unreachable", server, client)
    finally:
        teardown()
    (out / f"results-{args.arch}.json").write_text(json.dumps(results, indent=1), encoding="utf-8")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

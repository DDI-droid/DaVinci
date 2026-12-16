#!/usr/bin/env python3
"""N1 settings audit, fifth wave: where the many-peer delay comes from. Plain picoquic beside our stack, few receiver processes beside one per peer, and fq_codel beside the FIFO bucket."""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings as s  # noqa: E402
import settings2  # noqa: E402,F401  (its rows)
import settings3  # noqa: E402,F401  (its rows)
import settings4  # noqa: E402,F401  (its rows)

bench = s.bench
MIB = s.MIB

# The hub's link with Linux's default queue discipline in place of the 240 ms byte FIFO, without and then with ECN marking.
bench.PROFILES.update({
    "fast500_rtt50_fqc": dict(bench.PROFILES["fast500_rtt50"], aqm=["fq_codel", "noecn"]),
    "fast500_rtt50_fqce": dict(bench.PROFILES["fast500_rtt50"], aqm=["fq_codel", "ecn"]),
})

D3 = s.D3
D3CAP = s.ROWS["d3cap"]["args"]
Q4 = s.ROWS["q4"]["args"]
ECN = ["--ecn", "on"]
RAW_CC = "bbr-R"  # plain picoquic BBR without its quick probes after startup, as D3


def ours(peers: int, rx: int, args: list[str]) -> dict:
    return {"stack": "ours", "peers": peers, "rx": rx, "args": args}


def raw(peers: int, rx: int) -> dict:
    return {"stack": "raw", "peers": peers, "rx": rx, "args": []}


Q1 = {"ours32_rx32": ours(32, 32, D3), "raw32_rx32": raw(32, 32), "ours32_rx2": ours(32, 2, D3), "raw32_rx2": raw(32, 2)}
GROWTH = {}
for _n in (8, 16, 32):
    GROWTH[f"ours{_n}_rx{_n}"] = ours(_n, _n, D3)
    GROWTH[f"ours{_n}_rx2"] = ours(_n, 2, D3)
    GROWTH[f"raw{_n}_rx2"] = raw(_n, 2)
FQ = {"ours32_rx32": ours(32, 32, D3), "ours32_rx2": ours(32, 2, D3), "raw32_rx32": raw(32, 32), "cap32_rx32": ours(32, 32, D3CAP),
      "q4_32_rx32": ours(32, 32, Q4)}
FQE = {"ours32_rx32": ours(32, 32, D3), "ecn32_rx32": ours(32, 32, D3 + ECN), "raw32_rx32": raw(32, 32), "ecncap32_rx32": ours(32, 32, D3CAP + ECN),
       "ecnq4_32_rx32": ours(32, 32, Q4 + ECN)}
GROUPS = {
    "w5_q1fifo": {"path": "fast500_rtt50", "bulk": 256, "cap": 90, "cases": Q1},
    "w5_q1lan": {"path": "lan1g_rtt0.5", "bulk": 1024, "cap": 90, "cases": Q1},
    "w5_q2growth": {"path": "fast500_rtt50", "bulk": 256, "cap": 90, "cases": GROWTH},
    "w5_q3fq": {"path": "fast500_rtt50_fqc", "bulk": 256, "cap": 90, "cases": FQ},
    "w5_q3fqe": {"path": "fast500_rtt50_fqce", "bulk": 256, "cap": 90, "cases": FQE},
}
RX_CORES, TX_CORES = (2, 3), (0, 1)


class Sampler:
    """Every 100 ms: each core's busy ticks and run-queue wait; every 200 ms: the bottleneck's backlog. All against the monotonic clock the benches stamp with."""

    def __init__(self) -> None:
        self.cores: list[tuple[int, dict]] = []
        self.backlog: list[tuple[int, int]] = []
        self.stop = threading.Event()
        self.thread = threading.Thread(target=self.loop, daemon=True)

    @staticmethod
    def read_cores() -> dict:
        cores: dict = {}
        with open("/proc/stat", encoding="ascii") as handle:
            for line in handle:
                parts = line.split()
                if parts and parts[0].startswith("cpu") and parts[0] != "cpu":
                    values = [int(value) for value in parts[1:9]]
                    cores[int(parts[0][3:])] = {"total": sum(values), "busy": sum(values) - values[3] - values[4]}
        try:
            with open("/proc/schedstat", encoding="ascii") as handle:
                for line in handle:
                    parts = line.split()
                    if parts and parts[0].startswith("cpu") and len(parts) >= 9 and int(parts[0][3:]) in cores:
                        cores[int(parts[0][3:])]["wait_ns"] = int(parts[8])
        except OSError:
            pass
        return cores

    def loop(self) -> None:
        tick = 0
        while not self.stop.is_set():
            self.cores.append((time.monotonic_ns(), self.read_cores()))
            if tick % 2 == 0:
                counts = bench.qdisc_counts(bench.backlog_samples())
                if counts:
                    self.backlog.append((time.monotonic_ns(), counts.get("tbf_backlog_bytes", 0)))
            tick += 1
            self.stop.wait(0.1)

    def __enter__(self):
        self.thread.start()
        return self

    def __exit__(self, *exc) -> None:
        self.stop.set()
        self.thread.join()

    def cores_between(self, start: int, end: int, cores: tuple[int, ...]) -> dict:
        if not self.cores or end <= start:
            return {}
        before = [entry for entry in self.cores if entry[0] <= start] or self.cores[:1]
        after = [entry for entry in self.cores if entry[0] >= end] or self.cores[-1:]
        (t0, a), (t1, b) = before[-1], after[0]
        if t1 <= t0:
            return {}
        busy = sum(b[c]["busy"] - a[c]["busy"] for c in cores if c in a and c in b)
        total = sum(b[c]["total"] - a[c]["total"] for c in cores if c in a and c in b)
        out = {"busy_pct": round(100.0 * busy / total, 1) if total else None}
        if all("wait_ns" in a.get(c, {}) and "wait_ns" in b.get(c, {}) for c in cores):
            out["runq_ms_per_s"] = round(sum(b[c]["wait_ns"] - a[c]["wait_ns"] for c in cores) / 1e6 / ((t1 - t0) / 1e9), 1)
        return out

    def queue_between(self, start: int, end: int, rate_kbit: int) -> dict:
        values = sorted(value for t, value in self.backlog if start <= t <= end)
        everything = sorted(value for _, value in self.backlog)
        out: dict = {"queue_samples_bulk": len(values)}
        for name, group in (("bulk", values), ("run", everything)):
            if group:
                for label, quant in (("p50", 0.5), ("p99", 0.99)):
                    value = group[min(len(group) - 1, int(quant * len(group)))]
                    out[f"q_{label}_ms_{name}"] = round(value * 8 / rate_kbit, 2)
        return out


def fq_codel_counts(text: str) -> dict:
    block = bench.qdisc_blocks(text).get("fq_codel", "")
    if not block:
        return {}
    out = {}
    sent = re.search(r"Sent (\d+) bytes (\d+) pkt \(dropped (\d+)", block)
    if sent:
        out["fq_dropped"] = int(sent.group(3))
    for key in ("ecn_mark", "drop_overlimit", "new_flow_count", "maxpacket"):
        found = re.search(rf"{key} (\d+)", block)
        if found:
            out[f"fq_{key}"] = int(found.group(1))
    return out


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


def stop(process: subprocess.Popen, timeout: int = 30) -> tuple[str, str]:
    process.terminate()
    try:
        return process.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        process.kill()
        return process.communicate()


def assignment(peers: int, rx: int) -> list[list[int]]:
    """The ports each receiver process listens on: peer i is PORT + i, dealt round the processes."""
    return [list(range(j, peers, rx)) for j in range(rx)]


def run_ours(certs: dict, out: pathlib.Path, group: dict, name: str, case: dict, repeat: int, sampler: Sampler) -> dict:
    peers, rx = case["peers"], case["rx"]
    label = f"{name}_r{repeat}"
    extra = case["args"] + ["--max-links", s.HUB_LINKS]
    servers = []
    for ports in assignment(peers, rx):
        listen = ",".join(f"{bench.IP_SERVER}:{bench.PORT + i}" for i in ports)
        servers.append(bench.launch(bench.NS_SERVER, "2,3", s_binary(), ["--role", "server", "--listen", listen, "--cert", certs["server_cert"],
                                                                            "--key", certs["server_key"]] + extra))
    time.sleep(1.5)
    client = bench.launch(bench.NS_CLIENT, "0,1", s_binary(), ["--role", "client", "--host", bench.IP_SERVER, "--port", str(bench.PORT), "--cert", certs["client_cert"],
                                                               "--key", certs["client_key"], "--scenario", "hub", "--peers", str(peers), "--bulk-mib", str(group["bulk"]),
                                                               "--cap-s", str(group["cap"]), "--connect-s", "40"] + extra)
    try:
        client_out, client_err = client.communicate(timeout=int(group["cap"]) + 120)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
    time.sleep(0.5)
    links: list[dict] = []
    per_process: list[tuple[float, float]] = []  # (bulk cpu us per KiB, bytes) for each receiver process
    for j, server in enumerate(servers):
        server_out, server_err = stop(server)
        if j < 2:
            (out / f"{label}.server{j}.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-5000:], encoding="utf-8")
        rows = [row for row in json_lines(server_out) if row.get("role") == "server"]
        links += rows
        if rows:
            cpu = rows[0].get("process_bulk_cpu_us_per_kib", rows[0].get("bulk_cpu_us_per_kib"))
            per_process.append((cpu or 0.0, sum(row.get("bulk_bytes", 0) for row in rows)))
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
    result = bench.last_json(client_out)
    firsts = [row["bulk_first_ns"] for row in links if row.get("bulk_first_ns")]
    ends = [row.get("bulk_done_ns") or row.get("bulk_last_ns") or 0 for row in links if row.get("bulk_first_ns")]
    complete = [row for row in links if row.get("steady_events")]
    seconds = result.get("seconds") or 0
    summary = {"stack": "ours", "failed_run": not result.get("bulk_done"), "why": result.get("failed", ""), "links_reporting": len(complete),
               "links_done": sum(1 for row in links if row.get("bulk_done_ns")),
               "goodput_mbit": round(result.get("bulk_mib", 0) * 8 * 1.048576 / seconds, 1) if seconds else None,
               "tx_stack_cpu_us_per_kib": result.get("stack_cpu_us_per_kib"), "tx_packets": result.get("links_packets_sent"),
               "bytes_per_packet": s.q.ratio(result.get("links_bytes_sent"), result.get("links_packets_sent")), "lost_packets": result.get("links_lost"),
               "spurious": result.get("links_spurious"), "ack_packets": sum(row.get("link", {}).get("packets_sent", 0) for row in links),
               "rx_ce_received": sum(row.get("ce_received", 0) for row in links), "rx_ect_received": sum(row.get("ect_received", 0) for row in links)}
    summary.update(events(complete))
    total = sum(bytes_ for _, bytes_ in per_process)
    summary["rx_cpu_us_per_kib"] = round(sum(cpu * bytes_ for cpu, bytes_ in per_process) / total, 2) if total else None
    return finish(summary, out, label, group, sampler, min(firsts) if firsts else 0, max(ends) if ends else 0)


def events(rows: list[dict]) -> dict:
    """Each link's steady p99 and p50 over its own baseline, as run_hub reports them."""
    added99 = [(row["steady_p99_us"] - row["baseline_p99_us"]) / 1000.0 for row in rows]
    added50 = [(row["steady_p50_us"] - row["baseline_p50_us"]) / 1000.0 for row in rows]
    return {"ev_p99_worst_ms": round(max(added99), 2) if added99 else None, "ev_p50_median_ms": round(s.q.quantile(added50, 0.5), 2) if added50 else None,
            "ev_p50_worst_ms": round(max(added50), 2) if added50 else None}


def run_raw(certs: dict, out: pathlib.Path, group: dict, name: str, case: dict, repeat: int, sampler: Sampler) -> dict:
    peers, rx = case["peers"], case["rx"]
    label = f"{name}_r{repeat}"
    common = ["--cc", RAW_CC, "--socket-buffer", str(32 * MIB), "--cap", "off", "--win-stream", str(64 * MIB), "--win-conn", str(128 * MIB), "--event-hz", "120"]
    servers = []
    for j, ports in enumerate(assignment(peers, rx)):
        servers.append(bench.launch(bench.NS_SERVER, "2,3", s_reference(), ["--role", "server", "--duty", "receiver", "--port", str(bench.PORT + j), "--peers", str(len(ports)),
                                                                             "--cert", certs["server_cert"], "--key", certs["server_key"]] + common))
    time.sleep(1.5)
    samples = out / f"{label}.samples.csv"
    client = bench.launch(bench.NS_CLIENT, "0,1", s_reference(), ["--role", "client", "--duty", "sender", "--host", bench.IP_SERVER, "--port", str(bench.PORT),
                                                                  "--peers", str(peers), "--ports", str(rx), "--bulk-bytes", str(group["bulk"] * MIB // peers),
                                                                  "--cap-seconds", str(group["cap"]), "--samples", str(samples), "--warmup", "0.5", "--baseline", "3"] + common)
    try:
        client_out, client_err = client.communicate(timeout=int(group["cap"]) * 2 + 60)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
    time.sleep(0.5)
    for j, server in enumerate(servers):
        server_out, server_err = stop(server)
        if j < 2:
            (out / f"{label}.server{j}.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-5000:], encoding="utf-8")
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
    results = json_lines(client_out, "RESULT {")
    rows = []
    for result in results:
        first, end = result.get("bulk_first_ns", 0), result.get("bulk_end_ns", 0)
        path = pathlib.Path(f"{samples}.{result.get('peer')}")
        if not first or end <= first or not path.exists():
            continue
        steady_from = first + (end - first) * 3 // 10
        baseline, steady = [], []
        for line in path.read_text(encoding="utf-8").splitlines():
            phase, rtt, sent = (int(value) for value in line.split(","))
            if phase == 0:
                baseline.append(rtt)
            elif phase == 1 and steady_from <= sent <= end:
                steady.append(rtt)
        if baseline and steady:
            rows.append({"baseline_p50_us": s.q.quantile(baseline, 0.5), "baseline_p99_us": s.q.quantile(baseline, 0.99),
                         "steady_p50_us": s.q.quantile(steady, 0.5), "steady_p99_us": s.q.quantile(steady, 0.99), "first": first, "end": end})
        path.unlink()
    complete = [result for result in results if result.get("completed")]
    firsts = [row["first"] for row in rows]
    ends = [row["end"] for row in rows]
    total_bytes = sum(result.get("bulk_bytes", 0) for result in results)
    span = (max(ends) - min(firsts)) / 1e9 if rows else 0
    cpu_ns = max((result.get("sender_cpu_ns", 0) for result in results), default=0)
    summary = {"stack": "raw", "failed_run": len(complete) < peers, "why": "" if len(complete) == peers else f"{len(complete)} of {peers} completed",
               "links_reporting": len(rows), "goodput_mbit": round(total_bytes * 8 / span / 1e6, 1) if span else None,
               "tx_cpu_us_per_kib": round(cpu_ns / 1000 / (total_bytes / 1024), 2) if total_bytes else None}
    summary.update(events(rows))
    return finish(summary, out, label, group, sampler, min(firsts) if firsts else 0, max(ends) if ends else 0)


def finish(summary: dict, out: pathlib.Path, label: str, group: dict, sampler: Sampler, start: int, end: int) -> dict:
    profile = bench.PROFILES[group["path"]]
    text = bench.backlog_samples()
    (out / f"{label}.qdisc.txt").write_text(text, encoding="utf-8")
    summary.update(bench.qdisc_counts(text))
    summary.update(fq_codel_counts(text))
    summary.update(sampler.queue_between(start, end, profile["rate"]))
    rx = sampler.cores_between(start, end, RX_CORES)
    tx = sampler.cores_between(start, end, TX_CORES)
    summary.update({"rx_busy_pct": rx.get("busy_pct"), "rx_runq_ms_per_s": rx.get("runq_ms_per_s"), "tx_busy_pct": tx.get("busy_pct"),
                    "tx_runq_ms_per_s": tx.get("runq_ms_per_s"), "bulk_window_s": round((end - start) / 1e9, 3) if end > start else None})
    s.drops(summary)
    return summary


_ARGS: dict = {}


def s_binary() -> str:
    return _ARGS["binary"]


def s_reference() -> str:
    return _ARGS["reference"]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, help="quic_bench")
    parser.add_argument("--reference", required=True, help="rt_picoquic_select")
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--group", required=True, choices=tuple(GROUPS))
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--cases", default="", help="comma-separated subset of the group's cases")
    parser.add_argument("--bulk-mib", type=int, default=0, help="overrides the group's bulk record (smoke runs)")
    args = parser.parse_args()
    _ARGS.update({"binary": args.binary, "reference": args.reference})
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    group = dict(GROUPS[args.group])
    if args.bulk_mib:
        group["bulk"] = args.bulk_mib
    names = [name for name in group["cases"] if not args.cases or name in args.cases.split(",")]
    certs = bench.make_certs(out)
    model = bench.cpu_model()
    summaries: list[dict] = []
    try:
        for repeat in range(args.repeats):
            order = names[repeat % len(names):] + names[:repeat % len(names)]
            for name in order:
                case = group["cases"][name]
                bench.setup(bench.PROFILES[group["path"]], False, out)
                with Sampler() as sampler:
                    runner = run_raw if case["stack"] == "raw" else run_ours
                    summary = runner(certs, out, group, name, case, repeat, sampler)
                summary.update({"group": args.group, "arch": args.arch, "cpu_model": model, "case": name, "path": group["path"], "peers": case["peers"],
                                "rx": case["rx"], "repeat": repeat, "args": " ".join(case["args"]) or RAW_CC})
                summaries.append(summary)
                print("SUMMARY " + json.dumps(summary), flush=True)
                if repeat == 0 and summary.get("failed_run") and case["stack"] == "ours" and case["rx"] < case["peers"]:
                    print(f"abort: {name} failed on its first round, so the receivers that hold several links do not work", flush=True)
                    return 3
    finally:
        bench.teardown()
    (out / f"summary-{args.group}-{args.arch}.json").write_text(json.dumps(summaries, indent=1), encoding="utf-8")
    for entry in summaries:
        if entry.get("failed_run"):
            print(f"failed run: {entry.get('case')} repeat {entry.get('repeat')}: {entry.get('why', '')}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

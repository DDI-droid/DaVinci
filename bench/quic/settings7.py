#!/usr/bin/env python3
"""N1 settings audit, seventh wave: our stack beside plain picoquic with many peers, both timed one way at the receiver with the same receiver processes;
our picoquic settings flipped toward plain picoquic's one at a time; and the packets each stack counts lost beside the bottleneck's drops."""

from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings5 as w5  # noqa: E402  (its profiles, sampler and helpers)

s = w5.s
bench = w5.bench
MIB = w5.MIB

# The long link with fq_codel dropping (not marking), so plain picoquic's ECT(0) packets are dropped as ours are.
bench.PROFILES.update({"net500_rtt300_fqc": dict(bench.PROFILES["net500_rtt300"], aqm=["fq_codel", "noecn"])})

D3 = w5.D3
ECN = w5.ECN
RAW_CC = w5.RAW_CC
# Our settings that differ from plain picoquic's, each set to plain picoquic's value.
NOTRAIN = ["--train", "off"]  # picoquic's default: pacing releases one packet at a time
TRAIN10 = ["--max-train", "10"]  # picoquic's own loop coalesces at most 10 packets per send (PICOQUIC_PACKET_LOOP_SEND_MAX)
NOGSO = ["--gso", "off"]
FW64 = ["--first-window-mib", "64"]  # the harness grants its whole 64 MiB stream window at once
MTU = ["--mtu-max", "1468"]  # 1440-byte packets, picoquic's PICOQUIC_PRACTICAL_MAX_MTU
TOWARD = NOTRAIN + TRAIN10 + FW64 + MTU


def ours(peers: int, rx: int, args: list[str]) -> dict:
    return {"stack": "ours", "peers": peers, "rx": rx, "args": args}


def raw(peers: int, rx: int, args: list[str] | None = None) -> dict:
    return {"stack": "raw", "peers": peers, "rx": rx, "args": args or []}


def growth(rx_of, ecn: bool) -> dict:
    cases = {}
    for n in (8, 16, 32):
        cases[f"ours{n}"] = ours(n, rx_of(n), D3 + (ECN if ecn else []))
        cases[f"raw{n}"] = raw(n, rx_of(n))
    return cases


def flips(ecn: bool) -> dict:
    base = D3 + (ECN if ecn else [])
    return {"d3": ours(32, 2, base), "notrain": ours(32, 2, base + NOTRAIN), "train10": ours(32, 2, base + TRAIN10), "nogso": ours(32, 2, base + NOGSO),
            "fw64": ours(32, 2, base + FW64), "mtu1468": ours(32, 2, base + MTU), "toward": ours(32, 2, base + TOWARD), "raw": raw(32, 2)}


LOSSES = {"ours": ours(1, 1, D3), "ours_nogso": ours(1, 1, D3 + NOGSO), "raw": raw(1, 1), "raw_nogso": raw(1, 1, ["--no-gso", "1"])}
GROUPS = {
    "w7_q1fifo_rx2": {"path": "fast500_rtt50", "bulk": 256, "cap": 90, "cases": growth(lambda n: 2, False)},
    "w7_q1fifo_rxn": {"path": "fast500_rtt50", "bulk": 256, "cap": 90, "cases": growth(lambda n: n, False)},
    "w7_q1fqe_rx2": {"path": "fast500_rtt50_fqce", "bulk": 256, "cap": 90, "cases": growth(lambda n: 2, True)},
    "w7_q1fqe_rxn": {"path": "fast500_rtt50_fqce", "bulk": 256, "cap": 90, "cases": growth(lambda n: n, True)},
    "w7_q2fifo": {"path": "fast500_rtt50", "bulk": 256, "cap": 90, "cases": flips(False)},
    "w7_q2fqe": {"path": "fast500_rtt50_fqce", "bulk": 256, "cap": 90, "cases": flips(True)},
    "w7_q3fifo": {"path": "net500_rtt300", "bulk": 1024, "cap": 120, "cases": LOSSES},
    "w7_q3fqc": {"path": "net500_rtt300_fqc", "bulk": 1024, "cap": 120, "cases": LOSSES},
}
_ARGS: dict = {}


def quantile(values: list, q: float):
    return s.q.quantile(values, q) if values else None


def window_rows(path: pathlib.Path, first: int, end: int) -> dict | None:
    """One connection's event delays: its baseline, and its steady part (from 30% into its own bulk to the bulk's end), as run_hub cuts them."""
    if not first or end <= first or not path.exists():
        return None
    steady_from = first + (end - first) * 3 // 10
    baseline, steady = [], []
    for line in path.read_text(encoding="utf-8").splitlines():
        phase, delay, sent = (int(value) for value in line.split(","))
        if phase == 0:
            baseline.append(delay)
        elif phase == 1 and steady_from <= sent <= end:
            steady.append(delay)
    path.unlink()
    if not baseline or not steady:
        return None
    return {"baseline_p50_us": quantile(baseline, 0.5), "baseline_p99_us": quantile(baseline, 0.99), "steady_p50_us": quantile(steady, 0.5),
            "steady_p99_us": quantile(steady, 0.99), "first": first, "end": end}


def series_stats(path: pathlib.Path, windows: dict, rate_kbit: int) -> dict:
    """The sender's summed bytes in flight and congestion windows, as milliseconds of the bottleneck, in each window."""
    out: dict = {}
    if not path.exists():
        return out
    rows = []
    for line in path.read_text(encoding="utf-8").splitlines():
        parts = line.split(",")
        if len(parts) == 4:
            rows.append(tuple(int(part) for part in parts))
    for name, (start, end) in windows.items():
        flight = [row[1] for row in rows if start <= row[0] <= end]
        cwin = [row[2] for row in rows if start <= row[0] <= end]
        if flight:
            out[f"if_p50_ms_{name}"] = round(quantile(flight, 0.5) * 8 / rate_kbit, 2)
            out[f"if_p99_ms_{name}"] = round(quantile(flight, 0.99) * 8 / rate_kbit, 2)
            out[f"cwin_p50_ms_{name}"] = round(quantile(cwin, 0.5) * 8 / rate_kbit, 2)
            out[f"if_samples_{name}"] = len(flight)
    return out


def close(summary: dict, out: pathlib.Path, label: str, group: dict, sampler: w5.Sampler, firsts: list[int], ends: list[int], inflight: pathlib.Path) -> dict:
    """The bottleneck over the bulk (first link starts to last link ends) and over the part when every link is sending."""
    profile = bench.PROFILES[group["path"]]
    start, end = (min(firsts), max(ends)) if firsts else (0, 0)
    summary = w5.finish(summary, out, label, group, sampler, start, end)
    windows = {"bulk": (start, end)}
    if firsts and min(ends) > max(firsts):
        windows["all"] = (max(firsts), min(ends))
        queue = sampler.queue_between(max(firsts), min(ends), profile["rate"])
        summary.update({"q_p50_ms_all": queue.get("q_p50_ms_bulk"), "q_p99_ms_all": queue.get("q_p99_ms_bulk"), "queue_samples_all": queue.get("queue_samples_bulk"),
                        "all_window_s": round((min(ends) - max(firsts)) / 1e9, 3)})
    summary.update(series_stats(inflight, windows, profile["rate"]))
    summary["link_windows"] = [[first, last] for first, last in zip(firsts, ends)]
    (out / f"{label}.backlog.txt").write_text("".join(f"{t},{value}\n" for t, value in sampler.backlog), encoding="utf-8")
    tx, sent, dropped = summary.get("tx_packets"), summary.get("tbf_sent_packets"), summary.get("tbf_dropped")
    if tx is not None and sent is not None and dropped is not None:
        summary["missing_packets"] = tx - sent - dropped  # passed to the kernel, but neither sent nor counted dropped by the bottleneck
    if summary.get("lost_packets") is not None and dropped is not None:
        summary["excess_lost"] = summary["lost_packets"] - (summary.get("spurious") or 0) - dropped
    return summary


def run_ours(certs: dict, out: pathlib.Path, group: dict, name: str, case: dict, repeat: int, sampler: w5.Sampler) -> dict:
    peers, rx = case["peers"], case["rx"]
    label = f"{name}_r{repeat}"
    extra = case["args"] + ["--max-links", s.HUB_LINKS]
    servers = []
    for ports in w5.assignment(peers, rx):
        listen = ",".join(f"{bench.IP_SERVER}:{bench.PORT + i}" for i in ports)
        servers.append(bench.launch(bench.NS_SERVER, "2,3", _ARGS["binary"], ["--role", "server", "--listen", listen, "--cert", certs["server_cert"],
                                                                               "--key", certs["server_key"]] + extra))
    time.sleep(1.5)
    inflight = out / f"{label}.inflight.txt"
    client = bench.launch(bench.NS_CLIENT, "0,1", _ARGS["binary"], ["--role", "client", "--host", bench.IP_SERVER, "--port", str(bench.PORT), "--cert", certs["client_cert"],
                                                                  "--key", certs["client_key"], "--scenario", "hub", "--peers", str(peers), "--bulk-mib", str(group["bulk"]),
                                                                  "--cap-s", str(group["cap"]), "--connect-s", "40", "--inflight-series", str(inflight)] + extra)
    try:
        client_out, client_err = client.communicate(timeout=int(group["cap"]) + 120)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
    time.sleep(0.5)
    links: list[dict] = []
    per_process: list[tuple[float, float]] = []
    for j, server in enumerate(servers):
        server_out, server_err = w5.stop(server)
        if j < 2:
            (out / f"{label}.server{j}.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-5000:], encoding="utf-8")
        rows = [row for row in w5.json_lines(server_out) if row.get("role") == "server"]
        links += rows
        if rows:
            cpu = rows[0].get("process_bulk_cpu_us_per_kib", rows[0].get("bulk_cpu_us_per_kib"))
            per_process.append((cpu or 0.0, sum(row.get("bulk_bytes", 0) for row in rows)))
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
    result = bench.last_json(client_out)
    timed = [row for row in links if row.get("bulk_first_ns")]
    firsts = [row["bulk_first_ns"] for row in timed]
    ends = [row.get("bulk_done_ns") or row.get("bulk_last_ns") or 0 for row in timed]
    complete = [row for row in links if row.get("steady_events")]
    seconds = result.get("seconds") or 0
    summary = {"stack": "ours", "failed_run": not result.get("bulk_done"), "why": result.get("failed", ""), "links_reporting": len(complete),
               "links_done": sum(1 for row in links if row.get("bulk_done_ns")),
               "goodput_mbit": round(result.get("bulk_mib", 0) * 8 * 1.048576 / seconds, 1) if seconds else None,
               "tx_stack_cpu_us_per_kib": result.get("stack_cpu_us_per_kib"), "tx_packets": result.get("links_packets_sent"), "send_calls": result.get("send_calls"),
               "segments_sent": result.get("segments_sent"), "bytes_per_packet": s.q.ratio(result.get("links_bytes_sent"), result.get("links_packets_sent")),
               "lost_packets": result.get("links_lost"), "spurious": result.get("links_spurious"),
               "ack_packets": sum(row.get("link", {}).get("packets_sent", 0) for row in links),
               "rx_ce_received": sum(row.get("ce_received", 0) for row in links), "rx_ect_received": sum(row.get("ect_received", 0) for row in links)}
    summary.update(w5.events(complete))
    total = sum(bytes_ for _, bytes_ in per_process)
    summary["rx_cpu_us_per_kib"] = round(sum(cpu * bytes_ for cpu, bytes_ in per_process) / total, 2) if total else None
    return close(summary, out, label, group, sampler, firsts, ends, inflight)


def run_raw(certs: dict, out: pathlib.Path, group: dict, name: str, case: dict, repeat: int, sampler: w5.Sampler) -> dict:
    peers, rx = case["peers"], case["rx"]
    label = f"{name}_r{repeat}"
    common = ["--cc", RAW_CC, "--socket-buffer", str(32 * MIB), "--cap", "off", "--win-stream", str(64 * MIB), "--win-conn", str(128 * MIB), "--event-hz", "120",
              "--multi", "1"] + case["args"]
    servers, prefixes = [], []
    for j, ports in enumerate(w5.assignment(peers, rx)):
        prefix = out / f"{label}.rx{j}.oneway"
        prefixes.append(prefix)
        servers.append(bench.launch(bench.NS_SERVER, "2,3", _ARGS["reference"], ["--role", "server", "--duty", "receiver", "--port", str(bench.PORT + j), "--peers",
                                                                                 str(len(ports)), "--samples", str(prefix), "--cert", certs["server_cert"],
                                                                                 "--key", certs["server_key"]] + common))
    time.sleep(1.5)
    samples = out / f"{label}.samples.csv"
    inflight = out / f"{label}.inflight.txt"
    client = bench.launch(bench.NS_CLIENT, "0,1", _ARGS["reference"], ["--role", "client", "--duty", "sender", "--host", bench.IP_SERVER, "--port", str(bench.PORT),
                                                                     "--peers", str(peers), "--ports", str(rx), "--bulk-bytes", str(group["bulk"] * MIB // peers),
                                                                     "--cap-seconds", str(group["cap"]), "--samples", str(samples), "--warmup", "0.5", "--baseline", "3",
                                                                     "--inflight-series", str(inflight)] + common)
    try:
        client_out, client_err = client.communicate(timeout=int(group["cap"]) * 2 + 60)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
    time.sleep(0.5)
    oneway: list[dict] = []
    for j, server in enumerate(servers):
        server_out, server_err = w5.stop(server)
        if j < 2:
            (out / f"{label}.server{j}.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-5000:], encoding="utf-8")
        for receiver in w5.json_lines(server_out, "RECEIVER {"):
            row = window_rows(pathlib.Path(f"{prefixes[j]}.{receiver.get('conn')}"), receiver.get("rx_first_ns", 0), receiver.get("rx_last_ns", 0))
            if row:
                oneway.append(row)
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
    results = w5.json_lines(client_out, "RESULT {")
    round_trip = [row for row in (window_rows(pathlib.Path(f"{samples}.{result.get('peer')}"), result.get("bulk_first_ns", 0), result.get("bulk_end_ns", 0))
                                  for result in results) if row]
    complete = [result for result in results if result.get("completed")]
    timed = [result for result in results if result.get("bulk_first_ns") and result.get("bulk_end_ns", 0) > result.get("bulk_first_ns", 0)]
    firsts = [result["bulk_first_ns"] for result in timed]
    ends = [result["bulk_end_ns"] for result in timed]
    total_bytes = sum(result.get("bulk_bytes", 0) for result in results)
    span = (max(ends) - min(firsts)) / 1e9 if timed else 0
    cpu_ns = max((result.get("sender_cpu_ns", 0) for result in results), default=0)
    summary = {"stack": "raw", "failed_run": len(complete) < peers, "why": "" if len(complete) == peers else f"{len(complete)} of {peers} completed",
               "links_reporting": len(oneway), "links_done": len(complete), "goodput_mbit": round(total_bytes * 8 / span / 1e6, 1) if span else None,
               "tx_cpu_us_per_kib": round(cpu_ns / 1000 / (total_bytes / 1024), 2) if total_bytes else None,
               "raw_packets": sum(result.get("packets", 0) for result in results), "lost_packets": sum(result.get("lost", 0) for result in results),
               "timer_losses": sum(result.get("timer_losses", 0) for result in results), "spurious": sum(result.get("spurious", 0) for result in results)}
    summary.update(w5.events(oneway))
    summary.update({f"rt_{key}": value for key, value in w5.events(round_trip).items()})
    return close(summary, out, label, group, sampler, firsts, ends, inflight)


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
                with w5.Sampler() as sampler:
                    runner = run_raw if case["stack"] == "raw" else run_ours
                    summary = runner(certs, out, group, name, case, repeat, sampler)
                summary.update({"group": args.group, "arch": args.arch, "cpu_model": model, "case": name, "path": group["path"], "peers": case["peers"],
                                "rx": case["rx"], "repeat": repeat, "args": " ".join(case["args"]) or RAW_CC})
                summaries.append(summary)
                print("SUMMARY " + json.dumps(summary), flush=True)
                if repeat == 0 and not summary.get("links_reporting"):
                    print(f"abort: {name} reported no link on its first round, so the harness is broken", flush=True)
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

#!/usr/bin/env python3
"""N1 settings audit, eighth wave: why our sends overfill a link shared by many peers, on a bench whose bottleneck sees single packets.
Both stacks with one receiver process; each connection's packets per send, ACK spacing, and BBR's bandwidth, pacing rate and window every 10 ms."""

from __future__ import annotations

import argparse
import gzip
import json
import pathlib
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings7 as w7  # noqa: E402  (its profiles, windows and close)

w5 = w7.w5
s = w7.s
bench = w7.bench
MIB = w7.MIB

# The fixed bench: the same links, each bucket splitting GSO trains before its queue (run.py TBF_SPLIT_BYTES).
for _name in ("fast500_rtt50", "fast500_rtt50_fqce", "net500_rtt300", "net500_rtt300_fqc", "lan1g_rtt0.5", "wifi100_rtt10", "shaped50_rtt50", "fast200_rtt150"):
    bench.PROFILES[f"{_name}_s"] = dict(bench.PROFILES[_name], split_gso=True)

D3 = w7.D3
ECN = w7.ECN
RAW_CC = w7.RAW_CC
NOGSO = ["--gso", "off"]
NOTRAIN = ["--train", "off"]
TRAIN1 = ["--max-train", "1"]  # one packet per call into picoquic, GSO still on
PASS10 = ["--send-pass", "10"]  # a send pass ends after 10 packets, as plain picoquic's loop (PICOQUIC_PACKET_LOOP_SEND_MAX)
PASSTIME = ["--send-time", "pass"]  # one time for every send of a pass, as plain picoquic's loop
BBR_STATES = ["startup", "drain", "down", "cruise", "refill", "up", "probe_rtt", "startup_long_rtt", "startup_resume"]


def ours(peers: int, args: list[str], tx: list[str] | None = None, rx: list[str] | None = None, procs: int = 1, path: str | None = None) -> dict:
    return {"stack": "ours", "peers": peers, "rx": procs, "args": args, "tx": tx or [], "rxonly": rx or [], "path": path}


def raw(peers: int, tx: list[str] | None = None, rx: list[str] | None = None, procs: int = 1, path: str | None = None) -> dict:
    return {"stack": "raw", "peers": peers, "rx": procs, "args": [], "tx": tx or [], "rxonly": rx or [], "path": path}


def mechanism(ecn: bool) -> dict:
    base = D3 + (ECN if ecn else [])
    return {"d3": ours(32, base), "raw": raw(32), "nogso": ours(32, base + NOGSO), "nogso_tx": ours(32, base, tx=NOGSO), "nogso_rx": ours(32, base, rx=NOGSO),
            "train1": ours(32, base, tx=TRAIN1), "notrain": ours(32, base + NOTRAIN), "pass10": ours(32, base, tx=PASS10),
            "pass10_notrain": ours(32, base + NOTRAIN, tx=PASS10), "passtime": ours(32, base, tx=PASSTIME), "sockloop": ours(32, base, tx=PASS10 + PASSTIME),
            "raw_nogso_tx": raw(32, tx=["--no-gso", "1"])}


def fixes(ecn: bool) -> dict:
    """Today, the candidate send rules from plain picoquic's loop, and plain picoquic, at 8, 16 and 32 peers."""
    base = D3 + (ECN if ecn else [])
    cases = {}
    for n in (8, 16, 32):
        cases.update({f"d3_{n}": ours(n, base), f"passtime_{n}": ours(n, base, tx=PASSTIME), f"sockloop_{n}": ours(n, base, tx=PASS10 + PASSTIME),
                      f"raw_{n}": raw(n)})
    return cases


SINGLE = {"d3": ours(1, D3), "passtime": ours(1, D3, tx=PASSTIME), "sockloop": ours(1, D3, tx=PASS10 + PASSTIME), "raw": raw(1)}
# R7's gap at 32 peers: the bottleneck splitting GSO trains or not, with one receiver process, and R7's own two.
CONTROL = {"d3_split": ours(32, D3), "d3_whole": ours(32, D3, path="fast500_rtt50"), "d3_whole_rx2": ours(32, D3, procs=2, path="fast500_rtt50"),
           "raw_split": raw(32), "raw_whole": raw(32, path="fast500_rtt50")}
LOSSES = {"ours": ours(1, D3), "ours_nogso": ours(1, D3 + NOGSO), "raw": raw(1), "raw_nogso": raw(1, tx=["--no-gso", "1"], rx=["--no-gso", "1"])}
GROUPS = {
    "w8_fixfifo": {"path": "net500_rtt300_s", "bulk": 1024, "cap": 120, "cases": LOSSES},
    "w8_fixfqc": {"path": "net500_rtt300_fqc_s", "bulk": 1024, "cap": 120, "cases": LOSSES},
    "w8_mfifo": {"path": "fast500_rtt50_s", "bulk": 256, "cap": 90, "cases": mechanism(False)},
    "w8_mfqe": {"path": "fast500_rtt50_fqce_s", "bulk": 256, "cap": 90, "cases": mechanism(True)},
    "w8b_fifo": {"path": "fast500_rtt50_s", "bulk": 256, "cap": 90, "cases": fixes(False)},
    "w8b_fqe": {"path": "fast500_rtt50_fqce_s", "bulk": 256, "cap": 90, "cases": fixes(True)},
    "w8b_control": {"path": "fast500_rtt50_s", "bulk": 256, "cap": 90, "cases": CONTROL},
    "w8b_lanmax": {"path": "lanmax_rtt0.5", "bulk": 4096, "cap": 60, "cases": SINGLE},
    "w8b_lan1g": {"path": "lan1g_rtt0.5_s", "bulk": 1024, "cap": 90, "cases": SINGLE},
    "w8b_wifi": {"path": "wifi100_rtt10_s", "bulk": 512, "cap": 75, "cases": SINGLE},
    "w8b_net50": {"path": "shaped50_rtt50_s", "bulk": 128, "cap": 90, "cases": SINGLE},
    "w8b_f200": {"path": "fast200_rtt150_s", "bulk": 1024, "cap": 90, "cases": SINGLE},
    "w8b_n500": {"path": "net500_rtt300_s", "bulk": 2048, "cap": 120, "cases": SINGLE},
}
_ARGS: dict = {}


def quantile(values: list, q: float):
    return s.q.quantile(values, q) if values else None


def bucket_floor_us(bucket: int) -> int:
    return 0 if bucket == 0 else 2 ** (bucket - 1)


def hist_quantile(hist: list[int], q: float) -> int | None:
    total = sum(hist)
    if not total:
        return None
    seen = 0
    for bucket, count in enumerate(hist):
        seen += count
        if seen >= q * total:
            return bucket_floor_us(bucket)
    return bucket_floor_us(len(hist) - 1)


def hist_below(hist: list[int], limit_us: int) -> float | None:
    """Percent of gaps shorter than limit_us (a power of two)."""
    total = sum(hist)
    if not total:
        return None
    below = sum(count for bucket, count in enumerate(hist) if bucket == 0 or 2 ** bucket <= limit_us)
    return round(100.0 * below / total, 2)


def summed(entries: list[dict], key: str, size: int) -> list[int]:
    return [sum(entry[key][k] for entry in entries) for k in range(size)]


def read_watch(out: pathlib.Path, prefix: str) -> list[dict]:
    entries = []
    for path in sorted(out.glob(prefix + ".*")):
        for line in path.read_text(encoding="utf-8").splitlines():
            try:
                entries.append(json.loads(line))
            except ValueError:
                pass
    return entries


def watch_figures(tx: list[dict], rx: list[dict]) -> dict:
    """Packets per send and the spacing of what arrived, per connection, where each loop called picoquic (sendwatch.c)."""
    out: dict = {}
    data = [entry for entry in tx if entry.get("packets", 0) > 100]
    if data:
        sizes = summed(data, "sizes", 65)
        sends, packets = sum(sizes), sum(k * n for k, n in enumerate(sizes))
        out.update({"tx_sends": sends, "tx_pkts_per_send": round(packets / sends, 3) if sends else None, "tx_sizes": sizes[:max(k for k, n in enumerate(sizes) if n) + 1]})
        for k in (2, 4, 8, 16, 32):
            out[f"tx_pkt_share_ge{k}"] = round(100.0 * sum(i * n for i, n in enumerate(sizes) if i >= k) / packets, 2) if packets else None
        per_link = [entry["packets"] / entry["sends"] for entry in data if entry["sends"]]
        out.update({"tx_pps_link_p10": round(quantile(per_link, 0.1), 3), "tx_pps_link_p50": round(quantile(per_link, 0.5), 3),
                    "tx_pps_link_p90": round(quantile(per_link, 0.9), 3)})
        gaps = summed(data, "arrival_gaps", 26)
        out.update({"tx_arrivals": sum(entry["arrivals"] for entry in data), "tx_ack_gaps": gaps, "tx_ack_gap_p10_us": hist_quantile(gaps, 0.1),
                    "tx_ack_gap_p50_us": hist_quantile(gaps, 0.5), "tx_ack_gap_lt16us_pct": hist_below(gaps, 16), "tx_ack_gap_lt128us_pct": hist_below(gaps, 128),
                    "tx_ack_gap_lt1ms_pct": hist_below(gaps, 1024)})
        sgaps = summed(data, "send_gaps", 26)
        out.update({"tx_send_gaps": sgaps, "tx_send_gap_p50_us": hist_quantile(sgaps, 0.5), "tx_send_gap_lt16us_pct": hist_below(sgaps, 16)})
    peers = [entry for entry in rx if entry.get("arrivals", 0) > 100]
    if peers:
        sends, arrivals = sum(entry["sends"] for entry in peers), sum(entry["arrivals"] for entry in peers)
        sgaps, agaps = summed(peers, "send_gaps", 26), summed(peers, "arrival_gaps", 26)
        out.update({"rx_sends": sends, "rx_arrivals": arrivals, "rx_sends_per_arrival": round(sends / arrivals, 3) if arrivals else None, "rx_send_gaps": sgaps,
                    "rx_send_gap_p50_us": hist_quantile(sgaps, 0.5), "rx_send_gap_lt16us_pct": hist_below(sgaps, 16), "rx_send_gap_lt128us_pct": hist_below(sgaps, 128),
                    "rx_arrival_gaps": agaps, "rx_arrival_gap_p50_us": hist_quantile(agaps, 0.5), "rx_arrival_gap_lt16us_pct": hist_below(agaps, 16)})
    return out


def link_figures(path: pathlib.Path, window: tuple[int, int] | None, rate_kbit: int, peers: int, keep: bool) -> dict:
    """BBR's bandwidth, the pacing rate, the window and the bytes in flight of every link every 10 ms: their sums against the bottleneck while every link sends."""
    out: dict = {}
    if not path.exists():
        return out
    text = path.read_text(encoding="utf-8")
    if keep:
        with gzip.open(str(path) + ".gz", "wt", encoding="utf-8") as handle:
            handle.write(text)
    path.unlink()
    if window is None or not rate_kbit:
        return out
    start, end = window
    by_time: dict[int, list[tuple[int, ...]]] = {}
    per_link: dict[int, list[float]] = {}
    states = [0] * len(BBR_STATES)
    fair_kbit = rate_kbit / peers
    for line in text.splitlines():
        parts = line.split(",")
        if len(parts) != 7:
            continue
        t, k, bw, pacing, cwin, flight, state = (int(part) for part in parts)
        if not start <= t <= end:
            continue
        by_time.setdefault(t, []).append((bw, pacing, cwin, flight))
        per_link.setdefault(k, []).append(bw * 8 / 1000 / fair_kbit)
        if state < len(states):
            states[state] += 1
    if not by_time:
        return out
    sums = [tuple(sum(row[i] for row in rows) for i in range(4)) for rows in by_time.values()]
    bw_x = [row[0] * 8 / 1000 / rate_kbit for row in sums]
    pacing_x = [row[1] * 8 / 1000 / rate_kbit for row in sums]
    cwin_ms = [row[2] * 8 / rate_kbit for row in sums]
    flight_ms = [row[3] * 8 / rate_kbit for row in sums]
    for name, values in (("bw_sum_x", bw_x), ("pacing_sum_x", pacing_x), ("cwin_sum_ms", cwin_ms), ("flight_sum_ms", flight_ms)):
        out[f"{name}_p50"] = round(quantile(values, 0.5), 3)
        out[f"{name}_p90"] = round(quantile(values, 0.9), 3)
    medians = [quantile(values, 0.5) for values in per_link.values() if values]
    out.update({"bw_link_x_p10": round(quantile(medians, 0.1), 3), "bw_link_x_p50": round(quantile(medians, 0.5), 3), "bw_link_x_p90": round(quantile(medians, 0.9), 3),
                "series_samples": len(by_time)})
    total = sum(states)
    if total:
        out["state_pct"] = {name: round(100.0 * count / total, 1) for name, count in zip(BBR_STATES, states) if count}
    return out


def train_figures(rows: list[dict], packets_key: str) -> dict:
    trains = sum(row.get("trains", 0) for row in rows)
    if not trains:
        return {}
    out = {"trains": trains, "train_pkts": round(sum(row.get(packets_key, 0) for row in rows) / trains, 3)}
    for key in ("trains_short", "trains_cwin", "trains_pacing", "trains_other"):
        out[f"{key}_pct"] = round(100.0 * sum(row.get(key, 0) for row in rows) / trains, 2)
    return out


def probe_figures(rows: list[dict]) -> dict:
    out = train_figures(rows, "packets_sent")
    acks = sum(row.get("acks", 0) for row in rows)
    if acks:
        out["acks_app_limited_pct"] = round(100.0 * sum(row.get("acks_app_limited", 0) for row in rows) / acks, 2)
    held = {key: sum(row.get(key, 0) for row in rows) for key in ("cwin_us", "open_us", "credit_us", "connection_credit_us", "idle_us")}
    total = sum(held.values())
    if total:
        out.update({f"held_{key[:-3]}_pct": round(100.0 * value / total, 2) for key, value in held.items()})
    gaps = [row.get("ack_gap", 0) for row in rows]
    out["sender_ack_gap_p50"] = quantile(gaps, 0.5)
    return out


def window_of(firsts: list[int], ends: list[int]) -> tuple[int, int] | None:
    return (max(firsts), min(ends)) if firsts and ends and min(ends) > max(firsts) else None


def watch_env(out: pathlib.Path, label: str, side: str) -> list[str]:
    return ["env", f"DV_SENDWATCH={out / f'{label}.sw{side}'}"]


def run_ours(certs: dict, out: pathlib.Path, group: dict, name: str, case: dict, repeat: int, sampler: w5.Sampler) -> dict:
    peers = case["peers"]
    label = f"{name}_r{repeat}"
    common = case["args"] + ["--max-links", s.HUB_LINKS]
    servers = []
    for ports in w5.assignment(peers, case["rx"]):
        listen = ",".join(f"{bench.IP_SERVER}:{bench.PORT + i}" for i in ports)
        servers.append(bench.launch(bench.NS_SERVER, "2,3", _ARGS["binary"], ["--role", "server", "--listen", listen, "--cert", certs["server_cert"],
                                                                               "--key", certs["server_key"]] + common + case["rxonly"], wrapper=watch_env(out, label, "rx")))
    time.sleep(1.5)
    inflight, series = out / f"{label}.inflight.txt", out / f"{label}.links.txt"
    shaped = ["--inflight-series", str(inflight), "--link-series", str(series)] if bench.PROFILES[group["path"]]["rate"] else []
    client = bench.launch(bench.NS_CLIENT, "0,1", _ARGS["binary"], ["--role", "client", "--host", bench.IP_SERVER, "--port", str(bench.PORT), "--cert", certs["client_cert"],
                                                                  "--key", certs["client_key"], "--scenario", "hub", "--peers", str(peers), "--bulk-mib", str(group["bulk"]),
                                                                  "--cap-s", str(group["cap"]), "--connect-s", "40"] + shaped + common + case["tx"],
                          wrapper=watch_env(out, label, "tx"))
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
               "segments_sent": result.get("segments_sent"), "send_would_block": result.get("send_would_block"), "loop_iterations": result.get("loop_iterations"),
               "receive_calls": result.get("receive_calls"), "datagrams_received": result.get("datagrams_received"),
               "bytes_per_packet": s.q.ratio(result.get("links_bytes_sent"), result.get("links_packets_sent")),
               "lost_packets": result.get("links_lost"), "spurious": result.get("links_spurious"),
               "ack_packets": sum(row.get("link", {}).get("packets_sent", 0) for row in links),
               "rx_ce_received": sum(row.get("ce_received", 0) for row in links), "rx_ect_received": sum(row.get("ect_received", 0) for row in links)}
    summary.update(w5.events(complete))
    total = sum(bytes_ for _, bytes_ in per_process)
    summary["rx_cpu_us_per_kib"] = round(sum(cpu * bytes_ for cpu, bytes_ in per_process) / total, 2) if total else None
    summary.update(probe_figures(w5.json_lines(client_out, "LINKPROBE {")))
    summary = w7.close(summary, out, label, group, sampler, firsts, ends, inflight)
    return finish(summary, out, label, group, peers, window_of(firsts, ends), series, repeat)


def run_raw(certs: dict, out: pathlib.Path, group: dict, name: str, case: dict, repeat: int, sampler: w5.Sampler) -> dict:
    peers = case["peers"]
    label = f"{name}_r{repeat}"
    common = ["--cc", RAW_CC, "--socket-buffer", str(32 * MIB), "--cap", "off", "--win-stream", str(64 * MIB), "--win-conn", str(128 * MIB), "--event-hz", "120",
              "--multi", "1"]
    servers, prefixes = [], []
    for j, ports in enumerate(w5.assignment(peers, case["rx"])):
        prefix = out / f"{label}.rx{j}.oneway"
        prefixes.append(prefix)
        servers.append(bench.launch(bench.NS_SERVER, "2,3", _ARGS["reference"], ["--role", "server", "--duty", "receiver", "--port", str(bench.PORT + j), "--peers",
                                                                                 str(len(ports)), "--samples", str(prefix), "--cert", certs["server_cert"],
                                                                                 "--key", certs["server_key"]] + common + case["rxonly"], wrapper=watch_env(out, label, "rx")))
    time.sleep(1.5)
    samples, inflight, series = out / f"{label}.samples.csv", out / f"{label}.inflight.txt", out / f"{label}.links.txt"
    shaped = ["--inflight-series", str(inflight), "--link-series", str(series)] if bench.PROFILES[group["path"]]["rate"] else []
    client = bench.launch(bench.NS_CLIENT, "0,1", _ARGS["reference"], ["--role", "client", "--duty", "sender", "--host", bench.IP_SERVER, "--port", str(bench.PORT),
                                                                     "--peers", str(peers), "--ports", str(case["rx"]), "--bulk-bytes", str(group["bulk"] * MIB // peers),
                                                                     "--cap-seconds", str(group["cap"]), "--samples", str(samples), "--warmup", "0.5", "--baseline", "3"]
                          + shaped + common + case["tx"], wrapper=watch_env(out, label, "tx"))
    try:
        client_out, client_err = client.communicate(timeout=int(group["cap"]) * 2 + 60)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
    time.sleep(0.5)
    receivers, oneway = [], []
    for j, server in enumerate(servers):
        server_out, server_err = w5.stop(server)
        (out / f"{label}.server{j}.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-5000:], encoding="utf-8")
        for receiver in w5.json_lines(server_out, "RECEIVER {"):
            receivers.append(receiver)
            row = w7.window_rows(pathlib.Path(f"{prefixes[j]}.{receiver.get('conn')}"), receiver.get("rx_first_ns", 0), receiver.get("rx_last_ns", 0))
            if row:
                oneway.append(row)
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
    results = w5.json_lines(client_out, "RESULT {")
    round_trip = [row for row in (w7.window_rows(pathlib.Path(f"{samples}.{result.get('peer')}"), result.get("bulk_first_ns", 0), result.get("bulk_end_ns", 0))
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
               "timer_losses": sum(result.get("timer_losses", 0) for result in results), "spurious": sum(result.get("spurious", 0) for result in results),
               "ack_packets": sum(receiver.get("packets_sent", 0) for receiver in receivers)}
    summary.update(w5.events(oneway))
    summary.update({f"rt_{key}": value for key, value in w5.events(round_trip).items()})
    summary.update(train_figures(results, "cnx_packets"))
    summary = w7.close(summary, out, label, group, sampler, firsts, ends, inflight)
    return finish(summary, out, label, group, peers, window_of(firsts, ends), series, repeat)


def finish(summary: dict, out: pathlib.Path, label: str, group: dict, peers: int, window, series: pathlib.Path, repeat: int) -> dict:
    rate = bench.PROFILES[group["path"]]["rate"]
    summary.update(watch_figures(read_watch(out, f"{label}.swtx"), read_watch(out, f"{label}.swrx")))
    summary.update(link_figures(series, window, rate, peers, keep=repeat == 0))
    tx = summary.get("tx_packets") or summary.get("raw_packets")
    if summary.get("missing_packets") is None and tx is not None and summary.get("tbf_sent_packets") is not None and summary.get("tbf_dropped") is not None:
        summary["missing_packets"] = tx - summary["tbf_sent_packets"] - summary["tbf_dropped"]
    if tx and summary.get("ack_packets"):
        summary["data_per_ack"] = round(tx / summary["ack_packets"], 3)
    return summary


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
    w7._ARGS.update(_ARGS)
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
                run_group = dict(group, path=case.get("path") or group["path"])
                bench.setup(bench.PROFILES[run_group["path"]], False, out)
                with w5.Sampler() as sampler:
                    runner = run_raw if case["stack"] == "raw" else run_ours
                    summary = runner(certs, out, run_group, name, case, repeat, sampler)
                summary.update({"group": args.group, "arch": args.arch, "cpu_model": model, "case": name, "path": run_group["path"], "peers": case["peers"],
                                "rx": case["rx"], "repeat": repeat, "args": " ".join(case["args"]) or RAW_CC, "tx_args": " ".join(case["tx"]),
                                "rx_args": " ".join(case["rxonly"])})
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

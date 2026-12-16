#!/usr/bin/env python3
"""N1 queue: why our stack kept the router queue small where plain picoquic did not, and whether the same thing costs throughput on long fast paths."""

from __future__ import annotations

import argparse
import csv
import json
import pathlib
import sys
import threading

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import d1check  # noqa: E402
import run as bench  # noqa: E402

PACKET = 1500
FIRST_WINDOW_MIB = 64
# E1 and E2: BBR alone as in pass 2 of the controllers, then with the probe, then with every channel stream's credit open from the first byte.
OURS = {
    "today": ["--cc", "bbr"],  # the stack as it ships: BBR with the in-flight cap at 1.25
    "bbr": ["--cc", "bbr", "--cap", "off"],
    "bbr_probe": ["--cc", "bbr", "--cap", "off", "--probe", "on"],
    "bbr_open": ["--cc", "bbr", "--cap", "off", "--probe", "on", "--first-window-mib", str(FIRST_WINDOW_MIB)],
    # H3: picoquic paces packet by packet, as the plain harnesses do; or BBR without its quick probes after startup.
    "bbr_notrain": ["--cc", "bbr", "--cap", "off", "--probe", "on", "--train", "off"],
    "bbr_norapid": ["--cc", "bbr", "--cap", "off", "--probe", "on", "--cc-options", "R"],
}
FAST = ("today", "bbr_probe", "bbr_open", "bbr_notrain", "bbr_norapid")
REFERENCE = "picoquic_raw_bbr"
# E3: the D1 harness's mode A on the loss scenario's clean path, the receiver changed one way at a time.
PLAIN = {
    "A": [],
    "A_fixed": ["fixed"],
    "A_noackfreq": ["--rx-min-ack-delay", "0"],
    "A_fixed_noackfreq": ["fixed", "--rx-min-ack-delay", "0"],
    "A_ack2": ["--rx-ack-gap", "2"],
    "A_fixed_ack2": ["fixed", "--rx-ack-gap", "2"],
    # H3: packet trains as our stack paces, or BBR without its quick probes after startup.
    "A_train": ["--train", "1"],
    "A_norapid": ["--cc-options", "R"],
}
HELD = ("credit_us", "connection_credit_us", "cwin_us", "open_us", "idle_us")


def read_series(path: pathlib.Path) -> list[dict]:
    if not path.exists():
        return []
    with path.open(encoding="utf-8") as handle:
        return [{key: int(value) for key, value in row.items() if value not in (None, "")} for row in csv.DictReader(handle)]


def between(rows: list[dict], start_ns: int, end_ns: int) -> list[dict]:
    return [row for row in rows if start_ns <= row["t_ns"] <= end_ns]


def delta(rows: list[dict], key: str) -> int | None:
    return rows[-1][key] - rows[0][key] if len(rows) >= 2 and key in rows[0] else None


def ratio(num, den) -> float | None:
    return None if num is None or not den else num / den


def quantile(values: list[float], q: float) -> float | None:
    if not values:
        return None
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(q * len(ordered)))]


def held_figures(rows: list[dict], keys: tuple[str, ...]) -> dict:
    """Each state's share of the time the sender's states were charged over the rows, and that time over the wall clock."""
    out: dict = {}
    if len(rows) < 2:
        return out
    held = {key: delta(rows, key) or 0 for key in keys}
    total = sum(held.values())
    for key, value in held.items():
        out[key.replace("_us", "_fraction")] = ratio(value, total)
    out["held_over_elapsed"] = ratio(total, (rows[-1]["t_ns"] - rows[0]["t_ns"]) / 1000)
    return out


def sender_figures(rows: list[dict], prefix: str = "") -> dict:
    out: dict = {f"{prefix}rows": len(rows)}
    if len(rows) < 2:
        return out
    out[f"{prefix}acks_per_packet_sent"] = ratio(delta(rows, "acks"), delta(rows, "packets_sent"))
    out[f"{prefix}packets_sent_per_ack"] = ratio(delta(rows, "packets_sent"), delta(rows, "acks"))
    out[f"{prefix}acks_app_limited_share"] = ratio(delta(rows, "acks_app_limited"), delta(rows, "acks"))
    out[f"{prefix}acked_bytes_per_ack"] = ratio(delta(rows, "acked_bytes"), delta(rows, "acks"))
    out[f"{prefix}acks_per_s"] = ratio(delta(rows, "acks"), (rows[-1]["t_ns"] - rows[0]["t_ns"]) / 1e9)
    for key in ("in_transit", "cwin"):
        values = [row[key] for row in rows]
        out[f"{prefix}{key}_p50"] = quantile(values, 0.5)
        out[f"{prefix}{key}_p90"] = quantile(values, 0.9)
        out[f"{prefix}{key}_max"] = max(values)
    out[f"{prefix}pacing_mbit_p50"] = quantile([row["pacing_rate"] * 8 / 1e6 for row in rows], 0.5)
    out[f"{prefix}cc_bw_mbit_p50"] = quantile([row["cc_bw"] * 8 / 1e6 for row in rows], 0.5)
    out[f"{prefix}rtt_ms_p50"] = quantile([row["rtt_us"] / 1000 for row in rows], 0.5)
    states: dict[str, int] = {}
    for row in rows:
        state = str(row["cc_state"] & 0xFF)
        states[state] = states.get(state, 0) + 1
    out[f"{prefix}cc_states"] = {state: count / len(rows) for state, count in sorted(states.items())}
    headroom = [row["stream_limit"] - row["stream_sent"] for row in rows if row.get("stream_limit")]
    out[f"{prefix}stream_headroom_p50"] = quantile(headroom, 0.5)
    out[f"{prefix}stream_headroom_p10"] = quantile(headroom, 0.1)
    if "stream_headroom_min" in rows[0]:
        lows = [row["stream_headroom_min"] for row in rows]
        out[f"{prefix}headroom_min_p50"] = quantile(lows, 0.5)
        out[f"{prefix}headroom_min_below_packet_share"] = sum(1 for value in lows if value < PACKET) / len(lows)
    connection = [row["connection_limit"] - row["connection_sent"] for row in rows if "connection_limit" in row] or \
                 [row["data_limit"] - row["data_sent"] for row in rows if "data_limit" in row]
    out[f"{prefix}connection_headroom_min"] = min(connection) if connection else None
    return out


def receiver_figures(rows: list[dict], ours: bool) -> dict:
    out: dict = {"rx_rows": len(rows)}
    if len(rows) < 2:
        return out
    seconds = (rows[-1]["t_ns"] - rows[0]["t_ns"]) / 1e9
    out["rx_packets_sent_per_received"] = ratio(delta(rows, "packets_sent"), delta(rows, "packets_received"))
    out["rx_received_per_packet_sent"] = ratio(delta(rows, "packets_received"), delta(rows, "packets_sent"))
    out["rx_grants_per_s"] = ratio(delta(rows, "grants"), seconds)
    out["rx_ack_gap_last"] = rows[-1]["ack_gap"]
    out["rx_ack_delay_us_last"] = rows[-1]["ack_delay_us"]
    out["rx_ack_frequency"] = rows[-1]["ack_frequency"]
    if ours:
        opened = [row["rx_granted"] - row["rx_consumed"] for row in rows]
        out["rx_window_first"] = rows[0]["rx_window"]
        out["rx_window_last"] = rows[-1]["rx_window"]
        out["rx_window_max"] = max(row["rx_window"] for row in rows)
        out["rx_granted_minus_consumed_p50"] = quantile(opened, 0.5)
        out["rx_granted_minus_consumed_max"] = max(opened)
        out["rx_sharing_share"] = sum(row["rx_sharing"] for row in rows) / len(rows)
        out["rx_doublings_held"] = rows[-1]["doublings_held"]
        out["rx_doublings_quick"] = rows[-1]["doublings_quick"]
    else:
        opened = [row["rx_limit"] - row["rx_consumed"] for row in rows if row["rx_limit"]]
        out["rx_window_p50"] = quantile(opened, 0.5)
        out["rx_window_max"] = max(opened) if opened else None
    return out


def sampled(fn):
    """Runs fn with the bottleneck sampler going, as run_pair does for our stack's rows."""
    bench.QUEUE.clear()
    bench.TBF_QUEUE.clear()
    stop = threading.Event()
    sampler = threading.Thread(target=bench.sample_queue, args=(stop,), daemon=True)
    sampler.start()
    try:
        return fn()
    finally:
        stop.set()
        sampler.join()


def bottleneck(profile: dict, out: pathlib.Path, label: str) -> dict:
    figures = bench.queue_summary(profile["rate"], profile["rtt"] / 2)
    text = bench.backlog_samples()
    (out / f"{label}.qdisc.txt").write_text(text, encoding="utf-8")
    figures.update(bench.qdisc_counts(text))
    return figures


def run_ours(args, certs: dict, out: pathlib.Path, path: str, name: str, repeat: int) -> dict:
    profile = bench.PROFILES[path]
    label = f"{path}_{name}_r{repeat}"
    controller = OURS[name]
    series = ["--series", str(out / f"{label}.client.csv")]
    common = ["--bulk-mib", str(args.bulk_mib), "--cap-s", str(args.cap_s), "--second-mib", str(args.second_mib)]
    server, client = bench.run_pair(args.binary, certs, controller + ["--series", str(out / f"{label}.server.csv")],
                                    ["--scenario", "events_behind_bulk"] + controller + common + series, int(args.cap_s) * 2 + 60, out, label)
    neck = bench.queue_summary(profile["rate"], profile["rtt"] / 2)
    neck.update(bench.qdisc_counts((out / f"{label}.qdisc.txt").read_text(encoding="utf-8")))
    (out / f"{label}.json").write_text(json.dumps({"server": server, "client": client, "bottleneck": neck}), encoding="utf-8")
    summary = bench.summarize(path, name, repeat, server, client)
    summary.update(neck)
    if summary.get("failed_run"):
        return summary
    link = client.get("link", {})
    summary["client_packets_sent"] = link.get("packets_sent")
    summary["client_packets_received"] = link.get("packets_received")
    summary["receiver_packets_per_received"] = ratio(link.get("packets_received"), link.get("packets_sent"))
    summary["bulk_seconds"] = client.get("seconds")
    start, end = server.get("steady_from_ns", 0), server.get("window_end_ns", 0)
    client_rows = between(read_series(out / f"{label}.client.csv"), start, end)
    server_rows = between(read_series(out / f"{label}.server.csv"), start, end)
    summary["steady_s"] = (end - start) / 1e9 if end > start else None
    if len(client_rows) >= 2:
        summary.update(held_figures(client_rows, HELD))
        summary["stalled_share"] = ratio(delta(client_rows, "stalled_us"), (client_rows[-1]["t_ns"] - client_rows[0]["t_ns"]) / 1000)
        summary.update(sender_figures(client_rows))
    if server_rows:
        summary.update(receiver_figures(server_rows, True))
    return summary


def run_reference(args, certs: dict, out: pathlib.Path, path: str, repeat: int) -> dict:
    profile = bench.PROFILES[path]
    label = f"{path}_{REFERENCE}_r{repeat}"
    reference = sampled(lambda: bench.run_reference(args.reference, certs, out, label, args.bulk_mib, cap="off"))
    neck = bottleneck(profile, out, label)
    (out / f"{label}.json").write_text(json.dumps({"reference": reference, "bottleneck": neck}), encoding="utf-8")
    summary = {"path": path, "controller": REFERENCE, "repeat": repeat, "failed_run": not reference.get("bulk_bytes"), "completed": reference.get("completed"),
               "bulk_mbit": reference.get("goodput_mbit_s"), "process_cpu_us_per_kib": reference.get("cpu_us_per_kib"),
               "rtt_baseline_p50_ms": reference.get("baseline_p50_us", -1) / 1000.0, "rtt_loaded_p50_ms": reference.get("loaded_p50_us", -1) / 1000.0,
               "rtt_baseline_p99_ms": reference.get("baseline_p99_us", -1) / 1000.0, "rtt_loaded_p99_ms": reference.get("loaded_p99_us", -1) / 1000.0,
               "events_added_p50_ms": (reference.get("loaded_p50_us", -1) - reference.get("baseline_p50_us", -1)) / 1000.0,
               "events_added_p99_ms": (reference.get("loaded_p99_us", -1) - reference.get("baseline_p99_us", -1)) / 1000.0}
    summary.update(neck)
    return summary


def run_plain(args, certs: dict, out: pathlib.Path, path: str, name: str, repeat: int) -> dict:
    profile = bench.PROFILES[path]
    label = f"plain_{path}_{name}_r{repeat}"
    extra: list[str] = []
    for token in PLAIN[name]:
        extra += ["--rx-fixed-window", str(args.fixed_window)] if token == "fixed" else [token]
    row = {"mode": "A", "name": name, "kind": "loss"}
    scenario = ["--scenario", "loss", "--idle", "3", "--bulk", str(args.bulk_s), "--settle", "1", "--drain", "5", "--x-size", "4096", "--x-period-ms", "10",
                "--y-size", "65536", "--samples", str(out / f"{label}.x.csv"), "--series-prefix", str(out / label)]
    sender, receiver = d1check.run_pair(args.d1, certs, d1check.LOSS_MODES["A"] + scenario + extra, int(args.bulk_s) + 60, out, label)
    neck = bench.queue_summary(profile["rate"], profile["rtt"] / 2)
    neck.update(bench.qdisc_counts((out / f"{label}.qdisc.txt").read_text(encoding="utf-8")))
    (out / f"{label}.json").write_text(json.dumps({"row": row, "args": extra, "sender": sender, "receiver": receiver, "bottleneck": neck}), encoding="utf-8")
    try:
        summary = d1check.summarize_loss(row, sender, receiver, args.bulk_s)
    except (KeyError, IndexError, TypeError) as error:
        summary = {"name": name, "mode": "A", "kind": "loss", "failed_run": True, "why": f"incomplete result: {error!r}"}
    summary.update({"path": path, "repeat": repeat, "fixed_window": args.fixed_window if "fixed" in PLAIN[name] else 0})
    summary.update(neck)
    if summary.get("failed_run"):
        return summary
    t0 = sender.get("t0_ns", 0)
    start = t0 + int((3 + 0.3 * args.bulk_s) * 1e9)
    end = t0 + int((3 + args.bulk_s) * 1e9)
    sender_rows = between(read_series(out / f"{label}.sender.csv"), start, end)
    receiver_rows = between(read_series(out / f"{label}.receiver.csv"), start, end)
    if sender_rows:
        summary.update(held_figures(sender_rows, ("credit_us", "cwin_us", "open_us")))
        summary.update(sender_figures(sender_rows))
    if receiver_rows:
        summary.update(receiver_figures(receiver_rows, False))
    summary["acks_total"] = sender.get("acks")
    summary["receiver_packets_per_received_total"] = ratio(receiver.get("packets_sent_total"), receiver.get("packets_received_total"))
    summary["receiver_ack_gap_end"] = receiver.get("ack_gap")
    summary["receiver_ack_delay_us_end"] = receiver.get("ack_delay_us")
    summary["ack_frequency"] = receiver.get("ack_frequency")
    summary["rx_grants"] = receiver.get("rx_grants")
    return summary


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", default="", help="quic_bench")
    parser.add_argument("--d1", default="", help="d1_streams")
    parser.add_argument("--reference", default="", help="rt_picoquic_select")
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--set", required=True, choices=("ours", "plain", "fast"))
    parser.add_argument("--path", required=True, choices=tuple(bench.PROFILES))
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--rows", default="", help="comma-separated subset of the set's rows")
    parser.add_argument("--bulk-mib", type=int, default=256)
    parser.add_argument("--second-mib", type=int, default=32)
    parser.add_argument("--cap-s", type=float, default=75)
    parser.add_argument("--bulk-s", type=float, default=20.0)
    parser.add_argument("--fixed-window", type=int, default=1 << 20, help="E3's fixed receiver window in bytes")
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    bench.BOTTLENECK["kind"] = "tbf"
    certs = bench.make_certs(out)
    if args.set == "plain":
        names = list(PLAIN)
    elif args.set == "fast":
        names = list(FAST) + ([REFERENCE] if args.reference else [])
    else:
        names = list(OURS) + ([REFERENCE] if args.reference else [])
    if args.rows:
        names = [name for name in names if name in args.rows.split(",")]
    machine = bench.sh(["lscpu"]).stdout
    model = next((line.split(":", 1)[1].strip() for line in machine.splitlines() if line.startswith("Model name")), "unknown")
    summaries: list[dict] = []
    try:
        for repeat in range(args.repeats):
            order = names[repeat % len(names):] + names[:repeat % len(names)]
            for name in order:
                bench.setup(bench.PROFILES[args.path], False, out)
                if name == REFERENCE:
                    summary = run_reference(args, certs, out, args.path, repeat)
                elif args.set == "plain":
                    summary = run_plain(args, certs, out, args.path, name, repeat)
                else:
                    summary = run_ours(args, certs, out, args.path, name, repeat)
                summary.update({"set": args.set, "arch": args.arch, "cpu_model": model, "row": name})
                summaries.append(summary)
                print("SUMMARY " + json.dumps(summary), flush=True)
    finally:
        bench.teardown()
    (out / f"summary-{args.set}-{args.arch}-{args.path}.json").write_text(json.dumps(summaries, indent=1), encoding="utf-8")
    failures = [entry for entry in summaries if entry.get("failed_run")]
    for entry in failures:
        print(f"failed run: {entry.get('row')} repeat {entry.get('repeat')}: {entry.get('why', '')}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

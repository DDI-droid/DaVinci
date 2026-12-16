#!/usr/bin/env python3
"""The D1 check: plain picoquic records on one shared stream (A) or a stream per record (B), between the bench's two network namespaces, in rotating rounds."""

from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import run as bench  # noqa: E402

# B's raised limit: 50k records/s, the highest rate here, over a credit loop of up to 650 ms (the 150 ms path, its 240 ms bottleneck queue and loss recovery),
# since picoquic grants another full window only once half of the current one has closed.
RAISED_STREAMS = 65536
MAX_OFFERED_MBIT = 400
SIZES = (64, 512, 4096, 65536)
RATES = (1000, 10000, 50000)
FASTEST_SIZES = (65536, 1048576)
LIMIT_ROWS = ((64, 10000), (64, 50000))
RATE_MODES = {
    "A": ["--mode", "shared"],
    "B": ["--mode", "per-record", "--max-streams-uni", str(RAISED_STREAMS)],
    "B_default": ["--mode", "per-record"],
}
LOSS_MODES = {
    "A": ["--mode", "shared"],
    "B": ["--mode", "per-record", "--max-streams-uni", str(RAISED_STREAMS)],
    "B_rr": ["--mode", "per-record", "--level", "rr", "--max-streams-uni", str(RAISED_STREAMS)],
}
REFERENCE = "picoquic_raw_bbr"
WINDOW_S = 4.0
BULK_S = 20.0
REFERENCE_MIB = {"rate": 256, "loss": 64}


def offered_mbit(size: int, rate: int) -> float:
    return size * rate * 8 / 1e6


def rate_rows() -> tuple[list[dict], list[dict]]:
    rows, skipped = [], []
    for size in SIZES:
        for rate in RATES:
            entry = {"size": size, "rate": rate, "offered_mbit": offered_mbit(size, rate)}
            if entry["offered_mbit"] > MAX_OFFERED_MBIT:
                skipped.append(entry)
                continue
            for mode in RATE_MODES:
                rows.append(dict(entry, mode=mode, name=f"{mode}_{size}B_{rate}"))
    for size in FASTEST_SIZES:
        for mode in RATE_MODES:
            rows.append({"size": size, "rate": 0, "offered_mbit": None, "mode": mode, "name": f"{mode}_{size}B_fastest"})
    return rows, skipped


def loss_rows(path: str) -> list[dict]:
    rows = [{"mode": mode, "name": f"loss_{mode}", "kind": "loss"} for mode in LOSS_MODES]
    if bench.PROFILES[path]["loss"] == 0:
        for size, rate in LIMIT_ROWS:
            for mode in RATE_MODES:
                rows.append({"mode": mode, "size": size, "rate": rate, "offered_mbit": offered_mbit(size, rate), "name": f"limit_{mode}_{size}B_{rate}", "kind": "limit"})
    return rows


def last_prefixed(text: str, prefix: str) -> dict:
    for line in reversed(text.splitlines()):
        if line.startswith(prefix + " {"):
            try:
                return json.loads(line[len(prefix) + 1:])
            except json.JSONDecodeError:
                return {"failed": "unparsable " + prefix.lower() + " line"}
    return {}


def run_pair(binary: str, certs: dict, args: list[str], timeout: int, out: pathlib.Path, label: str) -> tuple[dict, dict]:
    server = bench.launch(bench.NS_SERVER, "2,3", binary, ["--role", "server", "--port", str(bench.PORT), "--cert", certs["server_cert"], "--key", certs["server_key"]] + args)
    time.sleep(1.0)
    bench.QUEUE.clear()
    bench.TBF_QUEUE.clear()
    stop = threading.Event()
    sampler = threading.Thread(target=bench.sample_queue, args=(stop,), daemon=True)
    sampler.start()
    client = bench.launch(bench.NS_CLIENT, "0,1", binary, ["--role", "client", "--host", bench.IP_SERVER, "--port", str(bench.PORT)] + args)
    try:
        client_out, client_err = client.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        client.kill()
        client_out, client_err = client.communicate()
        client_out += '\nSENDER {"failed": "timeout"}'
    stop.set()
    sampler.join()
    try:
        server_out, server_err = server.communicate(timeout=15)
    except subprocess.TimeoutExpired:
        server.terminate()
        try:
            server_out, server_err = server.communicate(timeout=15)
        except subprocess.TimeoutExpired:
            server.kill()
            server_out, server_err = server.communicate()
    (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
    (out / f"{label}.server.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-20000:], encoding="utf-8")
    (out / f"{label}.qdisc.txt").write_text(bench.backlog_samples(), encoding="utf-8")
    return last_prefixed(client_out, "SENDER"), last_prefixed(server_out, "RECEIVER")


def ratio(num: float | None, den: float | None) -> float | None:
    if num is None or den is None or den == 0:
        return None
    return num / den


def window_figures(prefix: str, window: dict) -> dict:
    """CPU per record and per KiB over one end's window, and the bytes its packets carried per payload byte."""
    records, payload, cpu_us = window.get("records", 0), window.get("payload", 0), window.get("cpu_ns", 0) / 1000.0
    return {
        f"{prefix}_window_s": window.get("s"),
        f"{prefix}_window_records": records,
        f"{prefix}_window_payload": payload,
        f"{prefix}_cpu_us_per_record": ratio(cpu_us, records),
        f"{prefix}_cpu_us_per_kib": ratio(cpu_us, payload / 1024.0),
        f"{prefix}_packet_bytes_per_payload_byte": ratio(window.get("bytes_sent", 0), payload),
        f"{prefix}_ip_bytes_per_payload_byte": ratio(window.get("bytes_sent", 0) + 28 * window.get("packets_sent", 0), payload),
        f"{prefix}_packets_per_record": ratio(window.get("packets_sent", 0), records),
        f"{prefix}_window_closed_at_end": window.get("closed_at_end"),
    }


def failed(sender: dict, receiver: dict) -> str | None:
    if not sender:
        return "no sender result"
    if "failed" in sender:
        return str(sender["failed"])
    if not receiver:
        return "no receiver result"
    if sender.get("closed_early"):
        return "connection closed early"
    if receiver.get("errors") or receiver.get("overflow"):
        return f"receiver errors {receiver.get('errors')} overflow {receiver.get('overflow')}"
    return None


def stall_figures(sender: dict) -> dict:
    return {key: sender.get(key) for key in ("streams_opened", "streams_blocked_signals", "blocked_episodes", "blocked_ms", "max_streams_unidir_remote", "drained", "drops",
                                            "stream_errors")}


def summarize_rate(row: dict, sender: dict, receiver: dict) -> dict:
    summary = {key: row.get(key) for key in ("name", "mode", "size", "rate", "offered_mbit", "kind")}
    why = failed(sender, receiver)
    summary["failed_run"] = why is not None
    if why:
        summary["why"] = why
        return summary
    sw, rw = sender["window"], receiver["window"]
    summary.update(window_figures("sender", sw))
    summary.update(window_figures("receiver", rw))
    summary["achieved_records_per_s"] = ratio(rw.get("records", 0), rw.get("s"))
    summary["achieved_mbit"] = ratio(rw.get("payload", 0) * 8 / 1e6, rw.get("s"))
    channel = receiver["ch"][0]
    summary["produced_window"] = sender["produced"][0][1]
    summary["delivered_window"] = channel["records"][1]
    summary["undelivered_window"] = sender["produced"][0][1] - channel["records"][1]
    summary["delivery_p50_ms"] = channel["delivery_1"]["p50_us"] / 1000.0
    summary["delivery_p99_ms"] = channel["delivery_1"]["p99_us"] / 1000.0
    summary["out_of_order"] = channel["out_of_order"]
    summary["sender_lost_packets"] = sender["path"]["lost"]
    summary.update(stall_figures(sender))
    return summary


def summarize_loss(row: dict, sender: dict, receiver: dict, bulk_s: float) -> dict:
    summary = {key: row.get(key) for key in ("name", "mode", "kind")}
    why = failed(sender, receiver)
    summary["failed_run"] = why is not None
    if why:
        summary["why"] = why
        return summary
    x, y = receiver["ch"][0], receiver["ch"][1]
    idle_ms = x["delivery_0"]["p50_us"] / 1000.0
    summary["idle_p50_ms"] = idle_ms
    summary["idle_p99_ms"] = x["delivery_0"]["p99_us"] / 1000.0
    for kind in ("delivery", "completion"):
        for phase, name in (("2", "steady"), ("bulk", "bulk")):
            stats = x[f"{kind}_{phase}"]
            summary[f"x_{kind}_{name}_p50_added_ms"] = stats["p50_us"] / 1000.0 - idle_ms
            summary[f"x_{kind}_{name}_p99_added_ms"] = stats["p99_us"] / 1000.0 - idle_ms
            summary[f"x_{kind}_{name}_n"] = stats["n"]
    summary["x_produced_bulk"] = sender["produced"][0][1] + sender["produced"][0][2]
    summary["x_delivered_bulk"] = x["records"][1] + x["records"][2]
    summary["x_out_of_order"] = x["out_of_order"]
    summary["y_out_of_order"] = y["out_of_order"]
    summary["y_goodput_mbit"] = (y["payload"][1] + y["payload"][2]) * 8 / 1e6 / bulk_s
    summary.update(window_figures("sender", sender["window"]))
    summary.update(window_figures("receiver", receiver["window"]))
    summary["sender_lost_packets"] = sender["path"]["lost"]
    summary["sender_spurious_losses"] = sender["path"]["spurious"]
    summary["sender_packets"] = sender["path"]["sent"]
    summary.update(stall_figures(sender))
    return summary


def rate_args(size: int, rate: int) -> list[str]:
    return ["--scenario", "rate", "--size", str(size), "--rate", str(rate), "--warmup", "1", "--window", str(WINDOW_S), "--tail", "0.5", "--drain", "5"]


def run_reference_row(args, certs: dict, out: pathlib.Path, label: str, which: str) -> dict:
    reference = bench.run_reference(args.reference, certs, out, label, REFERENCE_MIB[which], cap="off")
    (out / f"{label}.json").write_text(json.dumps(reference), encoding="utf-8")
    return {"name": REFERENCE, "mode": REFERENCE, "failed_run": not reference.get("completed"), "completed": reference.get("completed"),
            "bulk_mbit": reference.get("goodput_mbit_s"), "process_cpu_us_per_kib": reference.get("cpu_us_per_kib"),
            "failures": int(bool(reference.get("closed_early"))) + int(not reference.get("bulk_bytes"))}


def run_set(args, certs: dict, out: pathlib.Path) -> list[dict]:
    if args.set == "rate":
        path = "plain"
        rows, skipped = rate_rows()
    else:
        path = args.path
        rows, skipped = loss_rows(path), []
    profile = bench.PROFILES[path]
    names = [row["name"] for row in rows] + ([REFERENCE] if args.reference else [])
    by_name = {row["name"]: row for row in rows}
    machine = bench.sh(["lscpu"]).stdout
    model = next((line.split(":", 1)[1].strip() for line in machine.splitlines() if line.startswith("Model name")), "unknown")
    summaries: list[dict] = []
    for repeat in range(args.repeats):
        order = names[repeat % len(names):] + names[:repeat % len(names)]
        for name in order:
            bench.setup(profile, False, out)
            label = f"{args.set}_{path}_{name}_r{repeat}"
            if name == REFERENCE:
                summary = run_reference_row(args, certs, out, label, args.set)
            else:
                row = by_name[name]
                if row.get("kind") == "loss":
                    scenario = ["--scenario", "loss", "--idle", "3", "--bulk", str(args.bulk_s), "--settle", "1", "--drain", "5", "--x-size", "4096", "--x-period-ms", "10",
                                "--y-size", "65536", "--samples", str(out / f"{label}.x.csv")]
                    timeout = int(args.bulk_s) + 60
                else:
                    scenario = rate_args(row["size"], row["rate"])
                    timeout = 60
                mode_args = (LOSS_MODES if row.get("kind") == "loss" else RATE_MODES)[row["mode"]]
                sender, receiver = run_pair(args.binary, certs, mode_args + scenario, timeout, out, label)
                (out / f"{label}.json").write_text(json.dumps({"row": row, "sender": sender, "receiver": receiver,
                                                               "bottleneck": bench.queue_summary(profile["rate"], profile["rtt"] / 2)}), encoding="utf-8")
                try:
                    summary = summarize_loss(row, sender, receiver, args.bulk_s) if row.get("kind") == "loss" else summarize_rate(row, sender, receiver)
                except (KeyError, IndexError, TypeError) as error:
                    summary = {key: row.get(key) for key in ("name", "mode", "size", "rate", "kind")}
                    summary.update({"failed_run": True, "why": f"incomplete result: {error!r}"})
            summary.update({"set": args.set, "path": path, "repeat": repeat, "arch": args.arch, "cpu_model": model, "bottleneck": bench.BOTTLENECK["kind"]})
            summaries.append(summary)
            print("SUMMARY " + json.dumps(summary), flush=True)
    result = {"set": args.set, "path": path, "arch": args.arch, "cpu_model": model, "raised_streams": RAISED_STREAMS, "skipped": skipped, "runs": summaries}
    (out / f"summary-{args.set}-{args.arch}-{path}.json").write_text(json.dumps(result, indent=1), encoding="utf-8")
    return summaries


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--reference", default="")
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--set", required=True, choices=("rate", "loss"))
    parser.add_argument("--path", default="shaped50_rtt50", choices=tuple(bench.PROFILES))
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--bulk-s", type=float, default=BULK_S)
    parser.add_argument("--bottleneck", default="tbf", choices=("netem", "tbf"))
    parser.add_argument("--strict", action="store_true", help="exit non-zero when any run failed")
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    bench.BOTTLENECK["kind"] = args.bottleneck
    certs = bench.make_certs(out)
    try:
        summaries = run_set(args, certs, out)
    finally:
        bench.teardown()
    failures = [entry for entry in summaries if entry.get("failed_run")]
    for entry in failures:
        print(f"failed run: {entry.get('name')} repeat {entry.get('repeat')}: {entry.get('why', '')}", flush=True)
    return 1 if args.strict and failures else 0


if __name__ == "__main__":
    sys.exit(main())

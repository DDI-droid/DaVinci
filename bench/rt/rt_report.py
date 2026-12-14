#!/usr/bin/env python3
"""Turn the R11b per-run JSON files into markdown tables with medians and run-to-run spread."""

from __future__ import annotations

import argparse
import json
import math
import pathlib
import statistics
from collections import defaultdict
from typing import Any

PROFILE_ORDER = ["rtt10_loss1_j0", "rtt50_loss1_j0", "reorderm1_rtt50", "reorderm3_rtt50", "reorderm10_rtt50", "reorderm_rtt10", "reorderm_rtt50", "reorderm_rtt150", "reorder_rtt10", "reorder1_rtt10", "reorder_rtt150_loss1", "reorder1_rtt150_loss1", "rtt10_j0", "rtt50_j0", "rtt150_loss0_j0", "rtt150_loss1_j0", "rtt10_loss0", "rtt10_loss1", "rtt50_loss0", "rtt50_loss1", "rtt150_loss0", "rtt150_loss1", "shaped50_rtt50", "shaped50_rtt150", "heavy_rtt150", "down_rtt150_loss0", "down_reorder_rtt50", "down_heavy_rtt150", "mac_open", "mac_rtt50_50mbit", "mac_rtt50_loss1"]


def quantile(values: list[int], q: float) -> float:
    if not values:
        return -1.0
    ordered = sorted(values)
    return float(ordered[max(1, min(len(ordered), math.ceil(q * len(ordered)))) - 1])


def read_csv(path: pathlib.Path) -> tuple[list[int], list[int]]:
    base: list[int] = []
    load: list[int] = []
    if path.exists():
        for line in path.read_text(encoding="utf-8").splitlines():
            parts = line.split(",")
            if len(parts) == 2:
                (base if parts[0] == "0" else load).append(int(parts[1]))
    return base, load


def spread(values: list[float], scale: float = 1.0, digits: int = 1) -> str:
    clean = [v / scale for v in values if v is not None]
    if not clean:
        return "-"
    median = statistics.median(clean)
    if len(clean) == 1:
        return f"{median:.{digits}f}"
    return f"{median:.{digits}f} ({min(clean):.{digits}f}-{max(clean):.{digits}f})"


def load_records(root: pathlib.Path) -> list[dict[str, Any]]:
    records = []
    for path in sorted(root.rglob("*.json")):
        try:
            data = json.loads(path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            continue
        if isinstance(data, dict) and "lib" in data and "profile" in data and "rep" in data:
            data["_csv"] = str(path.with_suffix(".csv"))
            records.append(data)
    return records


ROW_LABELS: dict[tuple[str, str], str] = {}


def table(title: str, arch: str, columns: list[tuple[str, str]], groups: dict, cell) -> list[str]:
    lines = [f"### {title} ({arch})", "", "| profile | " + " | ".join(f"{lib} {cc}" for lib, cc in columns) + " |", "|---|" + "---|" * len(columns)]
    for profile in PROFILE_ORDER:
        if not any((arch, lib, cc, profile) in groups for lib, cc in columns):
            continue
        cells = []
        for lib, cc in columns:
            runs = groups.get((arch, lib, cc, profile), [])
            cells.append(cell(runs) if runs else "-")
        lines.append(f"| {ROW_LABELS.get((arch, profile), profile)} | " + " | ".join(cells) + " |")
    lines.append("")
    return lines


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--input", required=True)
    parser.add_argument("--output", required=True)
    args = parser.parse_args()
    records = load_records(pathlib.Path(args.input))
    groups: dict[tuple[str, str, str, str], list[dict[str, Any]]] = defaultdict(list)
    for record in records:
        record["cc"] = record["cc"] + (" capped" if record.get("cap") == "bdp" else "") + (" pinned" if record.get("pinned") else "")
        groups[(record["arch"], record["lib"], record["cc"], record["profile"])].append(record)
    for key in {(r["arch"], r["profile"]) for r in records}:
        bases = [r["base_p50_us"] for r in records if (r["arch"], r["profile"]) == key and r.get("base_p50_us", -1) >= 0]
        if bases:
            ROW_LABELS[key] = f"{key[1]} [no-load RTT {statistics.median(bases) / 1000:.1f} ms]"
    archs = sorted({r["arch"] for r in records})
    columns = sorted({(r["lib"], r["cc"]) for r in records})
    out = [f"# R11 same-library results ({len(records)} runs)", "", "Cells: median (min-max) over the repeats. Delays are the echo round trip of a 64-byte event on the highest-priority stream, loaded minus baseline.", ""]
    methods = sorted({r.get("loss_method", "") for r in records})
    out += [f"Loss method per run: {', '.join(methods)}", ""]

    def p50(runs):
        return spread([r["added_p50_us"] for r in runs if r.get("added_p50_us") is not None], 1000.0, 1)

    def p99(runs):
        return spread([r["added_p99_us"] for r in runs if r.get("added_p99_us") is not None], 1000.0, 1)

    def pooled(runs):
        base: list[int] = []
        load: list[int] = []
        for r in runs:
            b, l = read_csv(pathlib.Path(r["_csv"]))
            base += b
            load += l
        if not base or not load:
            return "-"
        return f"{(quantile(load, 0.5) - quantile(base, 0.5)) / 1000:.1f} / {(quantile(load, 0.99) - quantile(base, 0.99)) / 1000:.1f}"

    def goodput(runs):
        done = sum(1 for r in runs if r.get("completed"))
        return spread([r["goodput_mbit_s"] for r in runs if r.get("goodput_mbit_s") is not None], 1.0, 0) + f" [{done}/{len(runs)} done]"

    def loaded_abs(runs):
        a = spread([r["load_p50_us"] for r in runs if r.get("load_p50_us", -1) >= 0], 1000.0, 1)
        b = spread([r["load_p99_us"] for r in runs if r.get("load_p99_us", -1) >= 0], 1000.0, 1)
        return f"{a} / {b}"

    def base_delay(runs):
        return spread([r["base_p50_us"] for r in runs if r.get("base_p50_us", -1) >= 0], 1000.0, 1)

    def rx_cpu(runs):
        return spread([r["receiver_cpu_us_per_kib"] for r in runs if r.get("receiver_cpu_us_per_kib") is not None], 1.0, 2)

    def tx_cpu(runs):
        return spread([r["sender_cpu_us_per_kib"] for r in runs if r.get("sender_cpu_us_per_kib") is not None], 1.0, 2)

    def paired(runs):
        def med(key):
            vals = [r[key] for r in runs if r.get(key) is not None and r[key] >= 0]
            return statistics.median(vals) if vals else None

        p50v, p99v, gp, cpu = med("load_p50_us"), med("load_p99_us"), med("goodput_mbit_s"), med("sender_cpu_us_per_kib")
        done = sum(1 for r in runs if r.get("completed"))
        fmt = lambda v, s, d: "-" if v is None else f"{v / s:.{d}f}"
        return f"{fmt(p50v, 1000, 1)} / {fmt(p99v, 1000, 1)} ms, {fmt(gp, 1, 0)} Mbit/s, {fmt(cpu, 1, 1)} us/KiB [{done}/{len(runs)}]"

    def queue(runs):
        p50s = [r["queue_delay_p50_ms"] for r in runs if r.get("queue_delay_p50_ms") is not None]
        maxes = [r["queue_delay_max_ms"] for r in runs if r.get("queue_delay_max_ms") is not None]
        drops = [r.get("qdisc_dropped", 0) for r in runs if r.get("qdisc_dropped") is not None]
        if not p50s:
            return "-"
        return f"{statistics.median(p50s):.0f} / {max(maxes):.0f} ms, {statistics.median(drops):.0f} tail drops"

    def udp_drops(runs):
        return spread([r.get("udp_rcvbuf_errors") for r in runs if r.get("udp_rcvbuf_errors") is not None], 1.0, 0)

    def errors(runs):
        closed = sum(1 for r in runs if r.get("connection_error"))
        internal = sum(1 for r in runs if r.get("internal_error"))
        missing = sum(1 for r in runs if r.get("completed") is None)
        return f"{closed} closed, {internal} INTERNAL_ERROR, {missing} no result / {len(runs)}"

    for arch in archs:
        out += table("PAIRED: event round trip p50 / p99 while bulk runs, goodput, sender CPU per KiB [runs finished/runs]", arch, columns, groups, paired)
        out += table("Bottleneck queue from tc backlog, median / max in ms, shaped profiles only", arch, columns, groups, queue)
        out += table("Added event delay p50 in ms", arch, columns, groups, p50)
        out += table("Added event delay p99 in ms", arch, columns, groups, p99)
        out += table("Added event delay pooled over repeats, p50 / p99 in ms", arch, columns, groups, pooled)
        out += table("Baseline event round trip p50 in ms (no bulk running)", arch, columns, groups, base_delay)
        out += table("Event round trip while bulk runs, p50 / p99 in ms (absolute)", arch, columns, groups, loaded_abs)
        out += table("Bulk goodput in Mbit/s (256 MiB transfer, capped by time on slow profiles)", arch, columns, groups, goodput)
        out += table("Receiver CPU in microseconds per KiB of bulk", arch, columns, groups, rx_cpu)
        out += table("Sender CPU in microseconds per KiB of bulk", arch, columns, groups, tx_cpu)
        out += table("UDP receive-buffer drops during the run (packets, whole host)", arch, columns, groups, udp_drops)
        out += table("Connection closes before the end of the run", arch, columns, groups, errors)
    pathlib.Path(args.output).write_text("\n".join(out) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

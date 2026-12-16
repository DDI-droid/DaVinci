#!/usr/bin/env python3
"""Performance gates on a ready head: our stack and raw picoquic on one shaped path in rotating rounds, or the bench's other rows repeated, judged by the budget table."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import budgets  # noqa: E402
import run as bench  # noqa: E402

EXTRAS = ("resume", "unreachable", "migrate", "handshakes_rtt10_loss1", "handshakes_rtt50_loss1")


def rotated(names: list, repeat: int) -> list:
    return names[repeat % len(names):] + names[:repeat % len(names)]


def median_of(rounds: list[dict], key: str) -> float | None:
    values = [entry.get(key) for entry in rounds if entry.get(key) is not None]
    return round(budgets.median(values), 4) if values else None


def shaped(args, certs: dict, out: pathlib.Path) -> tuple[list[dict], dict]:
    """Our stack and raw picoquic in turn on one path, the order flipped each round so drift on the runner falls on both alike."""
    path = args.path
    results: list = []
    ours: list[dict] = []
    raw: list[dict] = []
    for repeat in range(args.repeats):
        for name in rotated(["ours", "raw"], repeat):
            if name == "ours":
                entry = bench.events_row(args.binary, certs, out, results, path, False, "bbr", "", args.bulk_mib, args.second_mib, label=f"events_{path}_bbr_r{repeat}")
                ours.append(bench.event_metrics(entry))
            else:
                entry = bench.reference_row(args.reference, certs, out, results, path, args.bulk_mib, label=f"reference_{path}_r{repeat}")
                raw.append(bench.reference_metrics(entry))
    verdicts = []
    for row in budgets.rows_for("perf", "performance"):
        if row.scope != path:
            continue
        if row.metric != "cpu_ratio":
            verdicts.append(budgets.judge(row, [entry.get(row.metric) for entry in ours], args.arch))
            continue
        mine = [entry.get("stack_cpu_us_per_kib") for entry in ours]
        theirs = [entry.get("cpu_us_per_kib") for entry in raw]
        per_round = [m / t if m is not None and t else None for m, t in zip(mine, theirs)]
        verdict = budgets.judge(row, per_round, args.arch)
        if "why" not in verdict:
            ratio = budgets.median(mine) / budgets.median(theirs)
            verdict.update({"median": round(ratio, 4), "figure": round(ratio, 4), "holds": budgets.holds(row.op, ratio, verdict["bound"]),
                            "margin": round(verdict["bound"] - ratio, 4),
                            "ours_median_us_per_kib": round(budgets.median(mine), 3), "raw_median_us_per_kib": round(budgets.median(theirs), 3)})
            verdict["decisive"] = verdict["margin"] >= 3 * verdict["spread"]
        verdicts.append(verdict)
    recorded = {"ours": {key: median_of(ours, key) for key in ("stack_cpu_us_per_kib", "client_cpu_us_per_kib", "steady_p50_added_ms", "steady_p99_added_ms",
                                                                "first_p99_added_ms", "second_p99_added_ms", "bulk_mbit", "tbf_queue_ms_p50", "tbf_queue_ms_p99")},
                "raw": {key: median_of(raw, key) for key in ("cpu_us_per_kib", "bulk_mbit", "rtt_added_p50_ms", "rtt_added_p99_ms", "tbf_queue_ms_p50", "tbf_queue_ms_p99")}}
    raw_p99 = recorded["raw"].get("rtt_added_p99_ms")
    for key in ("steady_p99_added_ms", "first_p99_added_ms"):
        mine = recorded["ours"].get(key)
        recorded[f"{key}_over_raw_rtt_added_p99"] = round(mine / raw_p99, 3) if mine is not None and raw_p99 and raw_p99 > 0 else None
    return verdicts, {"recorded": recorded, "ours_rounds": ours, "raw_rounds": raw, "results": results}


def extras(args, certs: dict, out: pathlib.Path) -> tuple[list[dict], dict]:
    """The bench's other rows the table gates on ready heads, each repeated in rotation."""
    rows = {"resume": lambda results, label: bench.resume_row(args.binary, certs, out, results, label),
            "unreachable": lambda results, label: bench.unreachable_row(args.binary, certs, out, results, label),
            "migrate": lambda results, label: bench.migrate_row(args.binary, certs, out, results, label),
            "handshakes_rtt10_loss1": lambda results, label: bench.handshakes_row(args.binary, certs, out, results, "rtt10_loss1", 600, label),
            "handshakes_rtt50_loss1": lambda results, label: bench.handshakes_row(args.binary, certs, out, results, "rtt50_loss1", 300, label)}
    results: list = []
    figures: dict[str, list[dict]] = {scope: [] for scope in EXTRAS}
    for repeat in range(args.repeats):
        for scope in rotated(list(EXTRAS), repeat):
            figures[scope].append(bench.extra_metrics(rows[scope](results, f"{scope}_r{repeat}")))
    verdicts = [budgets.judge(row, [entry.get(row.metric) for entry in figures[row.scope]], args.arch)
                for row in budgets.rows_for("perf", "performance") if row.scope in figures]
    return verdicts, {"rounds": figures, "results": results}


def show(value) -> str:
    return "missing" if value is None else f"{value:g}" if isinstance(value, (int, float)) else str(value)


def table(verdicts: list[dict]) -> str:
    lines = ["| Gate | Bound | Repeats | Values | Median (worst for every) | Spread | Margin | Margin at least 3 spreads | Result | Derivation |",
             "|---|---|---|---|---|---|---|---|---|---|"]
    for verdict in verdicts:
        row = budgets.by_id(verdict["id"])
        values = ", ".join(show(value) for value in verdict["values"])
        result = ("tracked, within" if verdict["holds"] else "tracked, past") if row.tier == "tracked" else ("pass" if verdict["holds"] else "FAIL")
        lines.append(f"| `{row.id}` | {row.op} {show(verdict['bound'])} | {row.aggregate} | {values} | {show(verdict.get('figure'))} | {show(verdict.get('spread'))} | "
                     f"{show(verdict.get('margin'))} | {'yes' if verdict.get('decisive') else 'no'} | {result} | "
                     f"{budgets.escape(row.derivation)} |")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--reference", default="", help="raw picoquic (rt_picoquic_select), the denominator of D4")
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--set", required=True, choices=("shaped", "extras"))
    parser.add_argument("--path", default="shaped50_rtt50", choices=tuple(budgets.SHAPED))
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--bulk-mib", type=int, default=256)
    parser.add_argument("--second-mib", type=int, default=32)
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    if args.set == "shaped" and not args.reference:
        parser.error("the shaped set needs --reference: every performance job runs raw picoquic beside our stack")
    certs = bench.make_certs(out)
    try:
        verdicts, detail = shaped(args, certs, out) if args.set == "shaped" else extras(args, certs, out)
    finally:
        bench.teardown()
    name = f"perf-{args.arch}-{args.path if args.set == 'shaped' else 'extras'}"
    (out / f"{name}.json").write_text(json.dumps({"arch": args.arch, "cpu_model": bench.cpu_model(), "set": args.set, "path": args.path, "verdicts": verdicts, **detail},
                                                 indent=1), encoding="utf-8")
    title = f"## Performance gates, {args.arch}, {args.path if args.set == 'shaped' else 'other rows'} ({bench.cpu_model()})"
    report = title + "\n\n" + table(verdicts) + "\n"
    if args.set == "shaped":
        report += "\nRecorded beside the gates (never failing): " + json.dumps(detail["recorded"]) + "\n"
    print(report, flush=True)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as handle:
            handle.write(report + "\n")
    gates = [verdict for verdict in verdicts if verdict["tier"] == "performance"]
    failed = [verdict["id"] for verdict in gates if not verdict["holds"]]
    print(f"performance gates: {len(gates) - len(failed)} of {len(gates)} hold" + (f"; failing: {', '.join(failed)}" if failed else ""), flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())

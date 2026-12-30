#!/usr/bin/env python3
"""Performance gates on a ready head: our stack and raw picoquic on one shaped path in rotating rounds, the perf gate's normal-use links against plain picoquic, or
the bench's other rows repeated, judged by the budget table."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import shutil
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import budgets  # noqa: E402
import run as bench  # noqa: E402

EXTRAS = ("resume", "unreachable", "migrate", "handshakes_rtt10_loss1", "handshakes_rtt50_loss1")


def rotated(names: list, repeat: int) -> list:
    return names[repeat % len(names):] + names[:repeat % len(names)]


def own_copy(program: str, out: pathlib.Path, label: str) -> str:
    """The program for one round: the memory a file lands in shifts its CPU cost by about 2% for as long as it stays, so each round gets a new file."""
    copy = out / "programs" / label
    copy.parent.mkdir(exist_ok=True)
    return str(shutil.copy2(program, copy))


def median_of(rounds: list[dict], key: str) -> float | None:
    values = [entry.get(key) for entry in rounds if entry.get(key) is not None]
    return round(budgets.median(values), 4) if values else None


def cpu_cost(entry: dict, key: str) -> float | None:
    """None when the program had no figure, for which it prints -1."""
    cost = entry.get(key)
    return cost if cost is not None and cost > 0 else None


def cpu_verdict(row, ours: list[dict], recorded: list[dict], raw: list[dict], keys: tuple[str, str], model: str) -> dict:
    """D4: our network thread's CPU per KiB over the recorded commit's on this machine, as the ratio of the two medians, at most CPU_MARGIN over 1."""
    mine, earlier = [cpu_cost(entry, keys[0]) for entry in ours], [cpu_cost(entry, keys[0]) for entry in recorded]
    verdict = {"id": row.id, "tier": row.tier, "op": row.op, "bound": row.bound, "aggregate": row.aggregate, "scope": row.scope, "model": model,
               "values": [round(m / e, 4) if m and e else None for m, e in zip(mine, earlier)], "ours_us_per_kib": median_of(ours, keys[0]),
               "recorded_us_per_kib": median_of(recorded, keys[0]), "raw_us_per_kib": median_of(raw, keys[1])}
    if None in mine or None in earlier or not mine or not earlier:
        verdict.update({"holds": False, "why": "missing value"})
        return verdict
    ratio = round(budgets.median(mine) / budgets.median(earlier), 4)
    verdict.update({"median": ratio, "figure": ratio, "holds": ratio <= 1 + budgets.CPU_MARGIN})
    return verdict


def cpu_table(verdicts: list[dict]) -> str:
    """Every D4 check: this commit beside the recorded one, and plain picoquic for comparison."""
    lines = ["| D4 check | CPU model | Ours, us/KiB | The recorded commit, us/KiB | Change | Plain picoquic, us/KiB | Result |", "|---|---|---|---|---|---|---|"]
    for verdict in verdicts:
        if verdict.get("aggregate") != "baseline":
            continue
        result = f"FAIL ({verdict['why']})" if "why" in verdict else "pass" if verdict["holds"] else f"FAIL (over +{100 * budgets.CPU_MARGIN:g}%)"
        change = "missing" if "why" in verdict else f"{100 * (verdict['figure'] - 1):+.1f}%"
        lines.append(f"| `{verdict['id']}` | {verdict['model']} | {show(verdict['ours_us_per_kib'])} | {show(verdict['recorded_us_per_kib'])} | {change} | "
                     f"{show(verdict['raw_us_per_kib'])} | {result} |")
    return "\n".join(lines)


def shaped(args, certs: dict, out: pathlib.Path) -> tuple[list[dict], dict]:
    """Our stack, the recorded commit's and raw picoquic in turn on one path, the order moved on each round so drift on the runner falls on all alike;
    the CPU comparison goes on alone for its extra rounds."""
    path = args.path
    results: list = []
    rounds: dict[str, list[dict]] = {"ours": [], "recorded": [], "raw": []}
    for repeat in range(args.repeats + budgets.EXTRA_CPU_ROUNDS.get(path, 0)):
        for name in rotated(list(rounds) if repeat < args.repeats else ["ours", "recorded"], repeat):
            if name == "raw":
                entry = bench.reference_row(args.reference, certs, out, results, path, args.bulk_mib, label=f"reference_{path}_r{repeat}")
                rounds[name].append(bench.reference_metrics(entry))
            else:
                binary, label = (args.binary, "events") if name == "ours" else (args.recorded, "recorded")
                label = f"{label}_{path}_bbr_r{repeat}"
                entry = bench.events_row(own_copy(binary, out, label), certs, out, results, path, False, "bbr", args.bulk_mib, args.second_mib, label=label)
                rounds[name].append(bench.event_metrics(entry))
    ours, raw = rounds["ours"][:args.repeats], rounds["raw"]
    verdicts = []
    for row in budgets.rows_for("perf"):
        if row.scope != path:
            continue
        if row.aggregate != "baseline":
            verdicts.append(budgets.judge(row, [entry.get(row.metric) for entry in ours], args.arch))
            continue
        verdicts.append(cpu_verdict(row, rounds["ours"], rounds["recorded"], raw, ("stack_cpu_us_per_kib", "cpu_us_per_kib"), args.cpu_model))
    recorded = {"ours": {key: median_of(ours, key) for key in ("stack_cpu_us_per_kib", "client_cpu_us_per_kib", "steady_p50_added_ms", "steady_p99_added_ms",
                                                                "first_p99_added_ms", "second_p99_added_ms", "bulk_mbit", "tbf_queue_ms_p50", "tbf_queue_ms_p99")},
                "raw": {key: median_of(raw, key) for key in ("cpu_us_per_kib", "bulk_mbit", "rtt_added_p50_ms", "rtt_added_p99_ms", "tbf_queue_ms_p50", "tbf_queue_ms_p99")}}
    raw_p99 = recorded["raw"].get("rtt_added_p99_ms")
    for key in ("steady_p99_added_ms", "first_p99_added_ms"):
        mine = recorded["ours"].get(key)
        recorded[f"{key}_over_raw_rtt_added_p99"] = round(mine / raw_p99, 3) if mine is not None and raw_p99 and raw_p99 > 0 else None
    return verdicts, {"recorded": recorded, "ours_rounds": rounds["ours"], "recorded_rounds": rounds["recorded"], "raw_rounds": raw, "results": results}


def gate(args, certs: dict, out: pathlib.Path) -> tuple[list[dict], dict]:
    """The perf gate: our product layout, the recorded commit's and plain picoquic's on one normal-use link, in turn, the order moved on each round; the CPU
    comparison goes on alone for its extra rounds."""
    case = budgets.GATE_CASES[args.case]
    rounds: dict[str, list[dict]] = {"ours": [], "recorded": [], "raw": []} if args.recorded else {"ours": [], "raw": []}
    extra = budgets.EXTRA_CPU_ROUNDS.get(args.case, 0) if args.recorded else 0
    for repeat in range(args.repeats + extra):
        for name in rotated(list(rounds) if repeat < args.repeats else ["ours", "recorded"], repeat):
            bench.setup(bench.PROFILES[case["path"]], False, out)
            label = f"gate_{args.case}_{name}_r{repeat}"
            figures = (bench.gate_raw(args.reference, certs, out, case, label) if name == "raw" else
                       bench.gate_ours(own_copy(args.binary if name == "ours" else args.recorded, out, label), certs, out, case, label))
            print(name.upper() + " " + json.dumps(figures), flush=True)
            rounds[name].append(figures)
    ours, raw = rounds["ours"][:args.repeats], rounds["raw"]
    verdicts = []
    for row in budgets.rows_for("gate"):
        if row.scope != args.case:
            continue
        if row.aggregate == "ranges":
            verdict = budgets.judge_against(row, [entry.get(row.metric) for entry in ours], [entry.get(row.metric) for entry in raw])
            verdict["recorded"] = [entry.get(row.metric) for entry in rounds.get("recorded", [])[:args.repeats]]
            verdicts.append(verdict)
        elif row.aggregate == "baseline":
            key = row.metric.replace("_ratio", "_us_per_kib")
            if args.recorded:
                verdicts.append(cpu_verdict(row, rounds["ours"], rounds["recorded"], raw, (key, key), args.cpu_model))
        else:
            verdicts.append(budgets.judge(row, [entry.get(row.metric) for entry in ours], args.arch))
    return verdicts, {"case": args.case, "setup": case, **{f"{name}_rounds": figures for name, figures in rounds.items()}}


def interrupt_share(perf: str, data: pathlib.Path, cpus: str, comm: str) -> dict:
    """The thread's samples, and those in softirq work an interrupt ran on its time, which its CPU clock counts too: on the bench's veths that is the emulated
    network's queues and the far end's receive path."""
    report = bench.sh(["sudo", perf, "report", "-f", "-i", str(data), "--stdio", "--cpu", cpus, "--comms", comm, "--no-children", "-n", "--sort", "parent",
                       "--parent", "handle_softirqs", "-g", "none"])
    counts = {}
    for line in report.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[0].endswith("%") and parts[1].isdigit():
            counts[parts[2]] = counts.get(parts[2], 0) + int(parts[1])
    total = sum(counts.values())
    interrupt = counts.get("handle_softirqs", 0)
    return {"samples": total, "interrupt_samples": interrupt, "interrupt_share": round(interrupt / total, 4) if total else None}


def gate_profile(args, certs: dict, out: pathlib.Path) -> tuple[list[dict], dict]:
    """One gate round a side with perf sampling every CPU from launch to exit: where each side's time goes, ours beside plain picoquic's (D4)."""
    case = budgets.GATE_CASES[args.case]
    rounds = {}
    shares: dict[str, dict] = {}
    for name in ("ours", "raw"):
        bench.setup(bench.PROFILES[case["path"]], False, out)
        label = f"profile_{args.case}_{name}"
        data = out / f"{label}.perf.data"
        recorder = bench.record_cpus(args.perf, data)
        try:
            rounds[name] = bench.gate_ours(args.binary, certs, out, case, label) if name == "ours" else bench.gate_raw(args.reference, certs, out, case, label)
        finally:
            notes = bench.stop_recording(recorder)
        print(name.upper() + " " + json.dumps(rounds[name]), flush=True)
        comms = ("dv-net", "quic_bench") if name == "ours" else ("rt_picoquic_sel",)
        for side, cpus in (("rx", "2,3"), ("tx", "0,1")):
            reports = [("every thread by object", ["--no-children", "--sort", "comm,dso", "-n", "--percent-limit", "0.2"])]
            for comm in comms:
                reports.append((f"{comm} by function, own time", ["--comms", comm, "--no-children", "--sort", "dso,sym", "-n", "--percentage", "relative",
                                                                  "--percent-limit", "0.4"]))
                reports.append((f"{comm} by function, callees included", ["--comms", comm, "--children", "--sort", "sym", "--percentage", "relative",
                                                                          "--percent-limit", "1.5", "-g", "none"]))
            for title, options in reports:
                report = bench.sh(["sudo", args.perf, "report", "-f", "-i", str(data), "--stdio", "--cpu", cpus] + options)
                text = f"== perf {label} {side} {title}\n" + report.stdout[:30000] + report.stderr[-600:]
                with open(out / f"{label}.{side}.txt", "a", encoding="utf-8") as handle:
                    handle.write(text + "\n")
                print(text, flush=True)
            shares[f"{name}_{side}"] = interrupt_share(args.perf, data, cpus, comms[0])
        print(f"== perf {label} recorder: {notes}", flush=True)
    split = {}
    for side in ("rx", "tx"):
        ours_clock, raw_clock = rounds["ours"].get(f"{side}_cpu_us_per_kib"), rounds["raw"].get(f"{side}_cpu_us_per_kib")
        ours_share, raw_share = shares[f"ours_{side}"]["interrupt_share"], shares[f"raw_{side}"]["interrupt_share"]
        entry = {"ours": shares[f"ours_{side}"], "raw": shares[f"raw_{side}"], "clock_ratio": round(ours_clock / raw_clock, 4) if ours_clock and raw_clock else None}
        if entry["clock_ratio"] is not None and ours_share is not None and raw_share is not None and raw_share < 1:
            entry["own_ratio"] = round(entry["clock_ratio"] * (1 - ours_share) / (1 - raw_share), 4)  # The clock ratio with each side's interrupt work taken out.
        split[side] = entry
    print("== perf interrupt work on each side's network thread " + json.dumps(split), flush=True)
    return [], {"case": args.case, "setup": case, "rounds": rounds, "interrupt_split": split}


def gate_table(verdicts: list[dict]) -> str:
    """Each check against plain picoquic, with the recorded commit's rounds beside ours, which tell a slower stack of ours from a comparison that failed by chance."""
    def span(values: list, none: str = "missing") -> str:
        present = [value for value in values if value is not None]
        return f"{budgets.median(present):g} [{min(present):g}–{max(present):g}]" if present else none

    lines = ["| Gate | Ours, median [min–max] | The recorded commit | Plain picoquic, median [min–max] | Ranges | Result |", "|---|---|---|---|---|---|"]
    for verdict in verdicts:
        row = budgets.by_id(verdict["id"])
        if row.aggregate != "ranges":
            continue
        result = "printed only" if row.tier == "tracked" else "pass" if verdict["holds"] else "FAIL"
        lines.append(f"| `{row.id}` ({row.op}) | {span(verdict['values'])} | {span(verdict['recorded'], 'not measured')} | {span(verdict.get('against', []))} | "
                     f"{verdict.get('comparison', verdict.get('why', ''))} | {result} |")
    return "\n".join(lines)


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
    parser.add_argument("--reference", default="", help="raw picoquic (rt_picoquic_select), what every delay and speed is judged against")
    parser.add_argument("--recorded", default="", help="quic_bench of the commit cpu_baselines.json names, what our CPU cost is judged against (D4)")
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--set", required=True, choices=("shaped", "extras", "gate", "gate-profile"))
    parser.add_argument("--perf", default="perf")
    parser.add_argument("--case", default="net50", choices=tuple(budgets.GATE_CASES))
    parser.add_argument("--path", default="shaped50_rtt50", choices=tuple(budgets.SHAPED))
    parser.add_argument("--repeats", type=int, default=None, help="rounds a side; budgets.GATE_ROUNDS for the shaped and gate sets, else 5")
    parser.add_argument("--bulk-mib", type=int, default=256)
    parser.add_argument("--second-mib", type=int, default=32)
    args = parser.parse_args()
    if args.repeats is None:
        args.repeats = budgets.GATE_ROUNDS if args.set in ("shaped", "gate") else 5
    if args.set in ("shaped", "gate") and not args.recorded and not bench.MAC:
        parser.error("the shaped and gate sets need --recorded: our CPU cost is judged against that commit on the same machine")
    args.cpu_model = bench.cpu_model()
    print(f"CPU model: {args.cpu_model}", flush=True)
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    if args.set in ("shaped", "gate", "gate-profile") and not args.reference:
        parser.error("the shaped and gate sets need --reference: every performance job runs raw picoquic beside our stack")
    if args.reference and not bench.reference_hands_up(args.reference):
        print("plain picoquic's loop keeps a packet back until the next one comes, so it can't be measured against: no gate holds", flush=True)
        return 1
    certs = bench.make_certs(out)
    runner = {"shaped": shaped, "extras": extras, "gate": gate, "gate-profile": gate_profile}[args.set]
    try:
        verdicts, detail = runner(args, certs, out)
    finally:
        bench.teardown()
    scope = {"shaped": args.path, "extras": "extras", "gate": f"gate-{args.case}", "gate-profile": f"profile-{args.case}"}[args.set]
    (out / f"perf-{args.arch}-{scope}.json").write_text(json.dumps({"arch": args.arch, "cpu_model": args.cpu_model, "set": args.set, "path": args.path,
                                                                     "sha": os.environ.get("GITHUB_SHA", ""), "run_id": os.environ.get("GITHUB_RUN_ID", ""),
                                                                     "verdicts": verdicts, **detail}, indent=1), encoding="utf-8")
    title = f"## Performance gates, {args.arch}, {scope if args.set != 'shaped' else args.path} ({args.cpu_model})"
    report = title + "\n\n" + (gate_table(verdicts) + "\n\n" if args.set == "gate" else "") + table(verdicts) + "\n"
    if any(verdict.get("aggregate") == "baseline" for verdict in verdicts):
        report += f"\n### D4: our CPU cost against commit {budgets.recorded_commit()[:8]} on this machine (at most +{100 * budgets.CPU_MARGIN:g}%)\n\n" + cpu_table(verdicts) + "\n"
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

#!/usr/bin/env python3
"""Tracked benchmarks: flattens one run's figures into a metrics file, fetches earlier runs' files, and flags a drift over 10% that holds for 3 runs. Never fails."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import budgets  # noqa: E402
import run as bench  # noqa: E402

QUEUE_FIGURES = ("steady_p50_added_ms", "steady_p99_added_ms", "first_p99_added_ms", "second_p99_added_ms", "bulk_mbit", "t90_first_ms", "t90_second_ms",
                 "stack_cpu_us_per_kib", "client_cpu_us_per_kib", "process_cpu_us_per_kib", "events_added_p50_ms", "events_added_p99_ms", "tbf_queue_ms_p50",
                 "tbf_queue_ms_p99", "tbf_dropped")
DRIFT = 0.10
HOLDS_FOR = 3
BASELINE_RUNS = 5


def numeric(value) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool) and value == value


def collect(parts: pathlib.Path, arch: str) -> dict:
    """Every figure of the run's parts under one flat name: the bench's rows by the budget table's scopes, the queue rows by path and row."""
    metrics: dict[str, float] = {}
    model = "unknown"
    for path in sorted(parts.rglob("results-*.json")):
        data = json.loads(path.read_text(encoding="utf-8"))
        model = data.get("cpu_model", model)
        for scope, figures in bench.scoped_metrics(data.get("results", [])).items():
            for name, value in figures.items():
                if numeric(value):
                    metrics[f"{scope}.{name}"] = round(float(value), 4)
    for path in sorted(parts.rglob("summary-*.json")):
        for row in json.loads(path.read_text(encoding="utf-8")):
            model = row.get("cpu_model", model)
            if row.get("failed_run"):
                metrics[f"queue.{row.get('path')}.{row.get('row')}.failed"] = 1.0
                continue
            for name in QUEUE_FIGURES:
                if numeric(row.get(name)):
                    metrics[f"queue.{row.get('path')}.{row.get('row')}.{name}"] = round(float(row[name]), 4)
    return {"arch": arch, "cpu_model": model, "sha": os.environ.get("GITHUB_SHA", ""), "run_id": os.environ.get("GITHUB_RUN_ID", ""),
            "ref": os.environ.get("GITHUB_REF_NAME", ""), "metrics": metrics}


def fetch(history: pathlib.Path, arch: str, workflow: str, limit: int) -> None:
    """Downloads the metrics files of the workflow's earlier completed runs; a run without one is skipped."""
    repo = os.environ.get("GITHUB_REPOSITORY", "")
    listed = subprocess.run(["gh", "run", "list", "-R", repo, "--workflow", workflow, "--status", "completed", "--limit", str(limit * 3), "--json", "databaseId,createdAt"],
                            text=True, capture_output=True)
    if listed.returncode != 0:
        print("no history: " + listed.stderr.strip(), flush=True)
        return
    runs = [run for run in json.loads(listed.stdout) if str(run["databaseId"]) != os.environ.get("GITHUB_RUN_ID")]
    fetched = 0
    for run in runs:
        if fetched >= limit:
            break
        target = history / str(run["databaseId"])
        done = subprocess.run(["gh", "run", "download", str(run["databaseId"]), "-R", repo, "-n", f"quic-tracked-metrics-{arch}", "-D", str(target)], text=True, capture_output=True)
        fetched += 1 if done.returncode == 0 else 0
    print(f"fetched {fetched} earlier runs' metrics", flush=True)


def drift(current: dict, history: list[dict]) -> list[dict]:
    """A figure drifts when each of the last 3 runs (this one included) is over 10% from the median of the up to 5 runs before them, the same way."""
    runs = sorted(history, key=lambda run: int(run.get("run_id") or 0)) + [current]
    flags = []
    for name in sorted(current["metrics"]):
        same_machine = "cpu" not in name
        series = [run["metrics"][name] for run in runs if name in run.get("metrics", {}) and (same_machine or run.get("cpu_model") == current["cpu_model"])]
        if len(series) < HOLDS_FOR + 1:
            continue
        recent, before = series[-HOLDS_FOR:], series[:-HOLDS_FOR][-BASELINE_RUNS:]
        base = budgets.median(before)
        if base == 0:
            continue
        changes = [(value - base) / abs(base) for value in recent]
        if all(change > DRIFT for change in changes) or all(change < -DRIFT for change in changes):
            flags.append({"metric": name, "baseline": round(base, 4), "recent": recent, "change_pct": [round(change * 100, 1) for change in changes]})
    return flags


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--arch", required=True)
    parser.add_argument("--parts", required=True, help="the downloaded artifacts of this run's tracked jobs")
    parser.add_argument("--output", required=True)
    parser.add_argument("--workflow", default="quic-tracked.yml")
    parser.add_argument("--history-runs", type=int, default=12)
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    current = collect(pathlib.Path(args.parts), args.arch)
    (out / f"metrics-{args.arch}.json").write_text(json.dumps(current, indent=1), encoding="utf-8")
    history_dir = out / "history"
    fetch(history_dir, args.arch, args.workflow, args.history_runs)
    history = [json.loads(path.read_text(encoding="utf-8")) for path in history_dir.rglob(f"metrics-{args.arch}.json")]
    flags = drift(current, history)
    (out / f"drift-{args.arch}.json").write_text(json.dumps({"runs_compared": len(history) + 1, "flags": flags}, indent=1), encoding="utf-8")
    lines = [f"## Tracked figures, {args.arch} ({current['cpu_model']}): {len(current['metrics'])} figures, {len(history)} earlier runs", ""]
    if len(history) < HOLDS_FOR:
        lines.append(f"Too few earlier runs to call a drift ({len(history)}; a flag needs {HOLDS_FOR} runs past a baseline).")
    elif not flags:
        lines.append("No figure drifted over 10% for 3 runs.")
    else:
        lines += ["| Figure | Baseline | Last 3 runs | Change, % |", "|---|---|---|---|"]
        lines += [f"| `{flag['metric']}` | {flag['baseline']:g} | {', '.join(f'{v:g}' for v in flag['recent'])} | {', '.join(f'{c:+g}' for c in flag['change_pct'])} |"
                  for flag in flags]
    report = "\n".join(lines) + "\n"
    print(report, flush=True)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as handle:
            handle.write(report + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())

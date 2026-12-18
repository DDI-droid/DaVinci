#!/usr/bin/env python3
"""D4's recorded CPU ratios, per CPU model, gate case or shaped row, and side: read by perf.py, written from quic-perf runs on one head.

Record: download the gate and shaped artifacts of runs on one head (gh run download <run> -p 'quic-perf-*'), then
python3 bench/quic/cpu_baselines.py --record <the perf-*.json files>. Recording refuses when the same CPU model's ratios on a check spread wider than the margin.
"""

from __future__ import annotations

import argparse
import collections
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import budgets  # noqa: E402


def load() -> dict:
    return json.loads(budgets.CPU_BASELINES.read_text(encoding="utf-8")) if budgets.CPU_BASELINES.exists() else {"models": {}}


def recorded_ratio(model: str, scope: str, side: str) -> float | None:
    entry = load()["models"].get(model, {}).get(scope, {}).get(side)
    return entry["ratio"] if entry else None


def samples(paths: list[pathlib.Path]) -> tuple[dict, set[str]]:
    """Each D4 ratio of the given runs, grouped by CPU model, scope and side, with the run it came from; and the heads the runs were on."""
    grouped: dict = collections.defaultdict(list)
    heads: set[str] = set()
    for path in paths:
        data = json.loads(path.read_text(encoding="utf-8"))
        heads.add(data.get("sha", ""))
        for verdict in data.get("verdicts", []):
            if verdict.get("aggregate") == "baseline" and verdict.get("figure") is not None:
                grouped[(data["cpu_model"], verdict["scope"], verdict["side"])].append((verdict["figure"], data.get("run_id", "")))
    return grouped, heads


def spread(ratios: list[float]) -> float:
    return (max(ratios) - min(ratios)) / min(ratios)


def record(paths: list[pathlib.Path]) -> int:
    grouped, heads = samples(paths)
    if len(heads) != 1 or "" in heads:
        print(f"the runs are on {len(heads)} heads ({', '.join(sorted(heads))}): record from runs on one head only")
        return 1
    lines = ["| CPU model | Check | Side | Ratios (run) | Recorded (median) | Same-model spread |", "|---|---|---|---|---|---|"]
    too_wide = []
    models: dict = {}
    for (model, scope, side), values in sorted(grouped.items()):
        ratios = [ratio for ratio, _ in values]
        width = spread(ratios) if len(ratios) > 1 else None
        if width is not None and width > budgets.CPU_MARGIN:
            too_wide.append(f"{model} {scope} {side}")
        ratio = round(budgets.median(ratios), 4)
        models.setdefault(model, {}).setdefault(scope, {})[side] = {"ratio": ratio, "runs": sorted({run for _, run in values})}
        shown = ", ".join(f"{value:g} ({run})" for value, run in values)
        lines.append(f"| {model} | {scope} | {side} | {shown} | {ratio:g} | {'one run' if width is None else f'{100 * width:.1f}%'} |")
    print("\n".join(lines))
    if too_wide:
        print(f"\nnot recorded: the same CPU model's ratios spread more than {100 * budgets.CPU_MARGIN:g}% on {len(too_wide)} checks: " + "; ".join(too_wide))
        return 1
    runs = sorted({run for values in grouped.values() for _, run in values})
    budgets.CPU_BASELINES.write_text(json.dumps({"rule": budgets.D4_RULE, "head": heads.pop(), "runs": runs, "models": models}, indent=1) + "\n", encoding="utf-8")
    print(f"\nrecorded {sum(len(values) for values in grouped.values())} ratios on {len(models)} CPU models from runs {', '.join(runs)}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--record", nargs="+", type=pathlib.Path, required=True, help="the perf-*.json files of the gate and shaped jobs")
    return record(parser.parse_args().record)


if __name__ == "__main__":
    sys.exit(main())

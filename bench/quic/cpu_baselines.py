#!/usr/bin/env python3
"""D4's recorded CPU ratios, per CPU model, gate case or shaped row, and side: read by perf.py, written from quic-perf runs on one head.

A model and check is judged only when at least two recording runs agree within the margin; its recorded ratio is their median. Every other pair is printed
only, with the reason. Record: download the gate and shaped artifacts of runs on one head (gh run download <run>), then
python3 bench/quic/cpu_baselines.py --record <the perf-*.json files>.
"""

from __future__ import annotations

import argparse
import collections
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import budgets  # noqa: E402


def model_key(name: str) -> str:
    return " ".join(name.split()).casefold()


def load() -> dict:
    return json.loads(budgets.CPU_BASELINES.read_text(encoding="utf-8")) if budgets.CPU_BASELINES.exists() else {"models": {}}


def recorded(model: str, scope: str, side: str) -> tuple[float | None, str]:
    """The ratio a check is judged against, or None and why it is printed only."""
    entry = load()["models"].get(model_key(model))
    if entry is None:
        return None, "new CPU model"
    check = entry["checks"].get(f"{scope}.{side}")
    if check is None:
        return None, "no recording run on this check"
    return check["ratio"], check["reason"]


def judged(ratios: list[float]) -> tuple[float | None, str]:
    if len(ratios) < 2:
        return None, "one recording run"
    spread = (max(ratios) - min(ratios)) / min(ratios)
    if spread > budgets.CPU_MARGIN:
        return None, f"recording runs disagree by {100 * spread:.1f}%"
    return round(budgets.median(ratios), 4), f"judged: {len(ratios)} recording runs agree within {100 * spread:.1f}%"


def record(paths: list[pathlib.Path]) -> int:
    grouped: dict = collections.defaultdict(list)
    names: dict[str, str] = {}
    heads: set[str] = set()
    for path in paths:
        data = json.loads(path.read_text(encoding="utf-8"))
        heads.add(data.get("sha", ""))
        key = model_key(data["cpu_model"])
        names.setdefault(key, data["cpu_model"])
        for verdict in data.get("verdicts", []):
            if verdict.get("aggregate") == "baseline" and verdict.get("figure") is not None:
                grouped[(key, f"{verdict['scope']}.{verdict['side']}")].append((verdict["figure"], data.get("run_id", "")))
    if len(heads) != 1 or "" in heads:
        print(f"the runs are on {len(heads)} heads ({', '.join(sorted(heads))}): record from runs on one head only")
        return 1
    models: dict = {}
    lines = ["| CPU model | Check | Ratios (run) | Recorded | Judged or printed only |", "|---|---|---|---|---|"]
    for (key, check), values in sorted(grouped.items(), key=lambda item: (item[0][1], item[0][0])):
        ratio, reason = judged([value for value, _ in values])
        models.setdefault(key, {"name": names[key], "checks": {}})["checks"][check] = {"ratio": ratio, "reason": reason,
                                                                                      "ratios": {run: value for value, run in values}}
        shown = ", ".join(f"{value:g} ({run})" for value, run in values)
        lines.append(f"| {names[key]} | {check} | {shown} | {'—' if ratio is None else f'{ratio:g}'} | {reason} |")
    runs = sorted({run for values in grouped.values() for _, run in values})
    budgets.CPU_BASELINES.write_text(json.dumps({"rule": budgets.D4_RULE, "head": heads.pop(), "runs": runs, "models": models}, indent=1) + "\n",
                                     encoding="utf-8")
    pairs = [check for entry in models.values() for check in entry["checks"].values()]
    print("\n".join(lines))
    print(f"\n{sum(check['ratio'] is not None for check in pairs)} pairs judged, {sum(check['ratio'] is None for check in pairs)} printed only, "
          f"{len(models)} CPU models, from runs {', '.join(runs)}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--record", nargs="+", type=pathlib.Path, required=True, help="the perf-*.json files of the gate and shaped jobs")
    return record(parser.parse_args().record)


if __name__ == "__main__":
    sys.exit(main())

"""Turns the RESULT and CHECK lines of a run into one table, and fails when an engine computed something else."""
import statistics
import sys
from collections import defaultdict

results, checks, notes = defaultdict(list), defaultdict(set), []
for path in sys.argv[1:]:
    for line in open(path, encoding="utf-8"):
        kind, *fields = line.rstrip("\n").split("|")
        if kind == "RESULT":
            engine, what, value, unit = fields
            results[(what, unit), engine].append(float(value))
        elif kind == "CHECK":
            engine, what, value = fields
            checks[what].add((engine, value))
        elif kind == "NOTE":
            notes.append(": ".join(fields))


def number(value):
    return f"{value:,.0f}" if value >= 1000 else f"{value:.3g}"


engines = list(dict.fromkeys(engine for _, engine in results))
rows = list(dict.fromkeys(row for row, _ in results))
print("| | " + " | ".join(engines) + " |")
print("|" + "---|" * (len(engines) + 1))
for row in rows:
    cells = []
    for engine in engines:
        values = results.get((row, engine))
        cells.append(f"{number(statistics.median(values))} ({number(min(values))}-{number(max(values))}, {len(values)}x)" if values else "")
    print(f"| {row[0]}, {row[1]} | " + " | ".join(cells) + " |")

loops = [row for row in rows if row[0].startswith(("fall, ", "collide by loop"))]


def ratio(slower, faster):
    pairs = [(results.get((row, slower)), results.get((row, faster))) for row in loops]
    return statistics.geometric_mean(statistics.median(a) / statistics.median(b) for a, b in pairs)


print()
for slower, faster in [("wasm3, no limit", "Wasmi, limit on"), ("wasm3, no limit", "Wasmi, limit off"),
                       ("wasm3, no limit", "Wasmi, limit by the clock"), ("Wasmi, limit on", "Wasmi, limit off"),
                       ("Wasmi, limit by the clock", "Wasmi, limit off"), ("Wasmi, limit on", "native"),
                       ("Wasmi's C API, limit off", "Wasmi, limit off")]:
    if slower in engines and faster in engines:
        print(f"- Over the loops, {slower} takes {ratio(slower, faster):.2f} times as long as {faster}.")
for note in dict.fromkeys(notes):
    print(f"- {note}")

wrong = {what: seen for what, seen in checks.items() if len({value for _, value in seen}) != 1}
if any(value != "0.000000" for _, value in checks["new executable memory"]):
    wrong["new executable memory"] = checks["new executable memory"]
interpreters = {"Wasmi, limit on", "Wasmi, limit off", "Wasmi, limit by the clock", "Wasmi's C API, limit off", "wasm3, no limit"} & set(engines)
for what, seen in checks.items():
    missing = interpreters - {engine for engine, _ in seen}
    if missing:
        wrong[f"{what}, missing"] = missing
print(f"- {len(checks)} results compared between the engines, {len(wrong)} wrong.")
for what, seen in wrong.items():
    print(f"  - {what}: {sorted(seen)}")
sys.exit(bool(wrong))

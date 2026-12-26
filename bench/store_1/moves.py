# Medians of the rounds of moves.sh, with the lowest and highest round.
import glob, statistics, sys

folder, versions = sys.argv[1], sys.argv[2:]
for part, unit in (("walk", "us per step"), ("set", "ns per set"), ("stroke", "ns per stroke")):
    rounds = {}
    for v in versions:
        for path in sorted(glob.glob(f"{folder}/{part}-{v}-*.txt")):
            for line in open(path):
                if line.startswith("RESULT "):
                    board, row, value = line[7:].rstrip().split(";")
                    rounds.setdefault((board, row), {}).setdefault(v, []).append(float(value))
    if not rounds: continue
    print(f"\n| {unit} | | " + " | ".join(versions) + " |\n|---|---|" + "---|" * len(versions))
    for (board, row), by in rounds.items():
        first = statistics.median(by[versions[0]])
        cells = [f"{statistics.median(by[v]):.1f} ({min(by[v]):.1f} to {max(by[v]):.1f}) {(statistics.median(by[v]) / first - 1) * 100:+.0f}%" for v in versions]
        print(f"| {board} | {row} | " + " | ".join(cells) + " |")

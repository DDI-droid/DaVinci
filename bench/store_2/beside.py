# Medians over the rounds for each version, side by side.
import glob, os, statistics, sys

runs, versions = {}, []
for path in sorted(glob.glob(os.path.join(sys.argv[1], "*.txt"))):
    _, n, version, _ = os.path.basename(path)[:-4].split("-")
    if version not in versions:
        versions.append(version)
    for line in open(path):
        words = line.split()
        if words and words[0] == "RESULT":
            runs.setdefault((int(n), words[2]), {}).setdefault(version, []).append(float(words[3].split("=")[1]))
versions.sort(key=lambda v: (v != "before", v != "after", v))
board = None
for (n, key), by in sorted(runs.items(), key=lambda r: r[0][0]):
    if n != board:
        board = n
        print(f"\n### {n:,} entities\n\n| row | " + " | ".join(versions) + " |\n|" + "---|" * (len(versions) + 1))
    print(f"| {key} | " + " | ".join(f"{statistics.median(by[v]):.2f}" for v in versions) + " |")

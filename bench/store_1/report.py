# The median over the rounds of each program's median, before beside after, with the lowest and highest round.
import glob, os, re, statistics, sys

runs = {}
for path in glob.glob(os.path.join(sys.argv[1], "*-*-*-*.txt")):
    mode, n, version, _ = os.path.basename(path)[:-4].split("-")
    for line in open(path):
        words = line.split()
        if not words:
            continue
        if words[0] == "RESULT":
            key, value = words[2], float(words[3].split("=")[1])
        elif words[0] == "SCALAR":
            key, value = words[2], float(words[3])
        else:
            continue
        runs.setdefault((mode, int(n), key), {}).setdefault(version, []).append(value)

board = None
for (mode, n, key), by in sorted(runs.items(), key=lambda r: (r[0][0], r[0][1])):
    if set(by) != {"before", "after"}:
        continue
    if (mode, n) != board:
        board = (mode, n)
        print(f"\n### {mode}, {n:,} entities\n\n| row | before | after | change | before, lowest to highest | after, lowest to highest |\n|---|---|---|---|---|---|")
    b, a = statistics.median(by["before"]), statistics.median(by["after"])
    change = f"{(a / b - 1) * 100:+.1f}%" if b else ""
    print(f"| {key} | {b:.2f} | {a:.2f} | {change} | {min(by['before']):.2f} to {max(by['before']):.2f} | {min(by['after']):.2f} to {max(by['after']):.2f} |")

print("\n### store_growth\n")
lines = {}
for path in sorted(glob.glob(os.path.join(sys.argv[1], "growth-*-*.txt"))):
    version = os.path.basename(path).split("-")[1]
    for at, line in enumerate(open(path)):
        numbers = [float(x) for x in re.findall(r"(?<![\w,.])\d+(?:\.\d+)?(?![\w])", line)]
        lines.setdefault(at, {}).setdefault(version, []).append((line.strip(), numbers))
for at, by in sorted(lines.items()):
    if set(by) != {"before", "after"} or by["before"][0][0].startswith("=="):
        continue
    print(f"- {by['before'][0][0]}")
    for version in ("before", "after"):
        columns = zip(*[numbers for _, numbers in by[version]])
        print(f"  - {version}: " + ", ".join(f"{statistics.median(c):g}" for c in columns))

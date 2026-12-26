# The median over the rounds of each program's median, before beside after, with the lowest and highest round.
import glob, os, re, statistics, sys

runs = {}
for path in glob.glob(os.path.join(sys.argv[1], "*-*-*-*.txt")):
    mode, n, version, _ = os.path.basename(path)[:-4].split("-")
    board = ""
    for line in open(path):
        words = line.split()
        if not words:
            continue
        if words[0] == "RESULT":
            key, value = words[2], float(words[3].split("=")[1])
        elif words[0] == "SCALAR":
            key, value = words[2], float(words[3])
        elif m := re.match(r"== the store, (.*?):", line):
            board = m[1] + ": "
            continue
        elif mode == "ids" and (m := re.match(r"(\S.*?)\s{2,}([\d.]+)$", line)):
            key, value = board + m[1], float(m[2])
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

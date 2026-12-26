# Medians of the rounds of by_handle.sh: main by id and by handle, the new store by id, and the branch with all five parts by id.
import glob, re, statistics, sys

rounds = {}
for path in glob.glob(f"{sys.argv[1]}/ids-*.txt"):
    n, version, _ = re.fullmatch(r"ids-(\d+)-(\w+)-(\d+)\.txt", path.split("/")[-1]).groups()
    board = ""
    for line in open(path):
        if m := re.match(r"== the store, (.*?):", line): board = m[1]
        elif m := re.match(r"(\S.*?)\s{2,}([\d.]+)$", line): rounds.setdefault((int(n), board, m[1], version), []).append(float(m[2]))

def cell(key):
    times = rounds.get(key)
    return f"{statistics.median(times):.1f} ({min(times):.1f} to {max(times):.1f})" if times else ""

print("| entities | board | ns per op | main | now | all five parts |\n|---|---|---|---|---|---|")
for n, board, row, version in sorted(rounds):
    if version == "before":
        now = row.replace("by handle", "by id, cold" if row.startswith("read") else "by id")
        print(f"| {n} | {board} | {row} | {cell((n, board, row, 'before'))} | {cell((n, board, now, 'after'))} | {cell((n, board, now, 'all'))} |")

"""A table of each step's time before and after: the median of the runs' medians, with their range."""
import statistics
import sys
from collections import defaultdict


def read(path):
    runs = defaultdict(list)
    for line in open(path):
        name, *numbers = line.split()
        runs[name].append([float(n) for n in numbers])
    return runs


def show(values):
    return f"{statistics.median(values):.2f} ({min(values):.2f}-{max(values):.2f})"


before, after = read(sys.argv[1]), read(sys.argv[2])
print("Microseconds a step; the median of the runs' medians, and their lowest and highest.\n")
print("| step | before | after | change | 95th percentile before | after |")
print("|---|---|---|---|---|---|")
for name in before:
    b, a = [r[1] for r in before[name]], [r[1] for r in after[name]]
    b95, a95 = [r[2] for r in before[name]], [r[2] for r in after[name]]
    change = 100 * (statistics.median(a) / statistics.median(b) - 1)
    print(f"| {name} | {show(b)} | {show(a)} | {change:+.1f}% | {statistics.median(b95):.2f} | {statistics.median(a95):.2f} |")

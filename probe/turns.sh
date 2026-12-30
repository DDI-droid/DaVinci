#!/bin/bash
# turns.sh <test program under each tree's build/tests> <rounds> <tree>...: all in turns, then the medians.
bin=$1; rounds=$2; shift 2
for i in $(seq $rounds); do
  for w in "$@"; do "$w/build/tests/$bin" --test-case="pass bench*" | grep PASSBENCH | sed "s/^/$w /"; done
done > turns.txt
python3 - "$@" <<'PY'
import statistics, collections, sys
rows = collections.defaultdict(list)
for l in open('turns.txt'):
    w, _, n, *v = l.split()
    rows[n, w].append([float(x) for x in v])
print("TURNS models and tree: wall ms, cpu ms, gpu ms (median of the runs, smallest to largest)")
for n in sorted({n for n, _ in rows}, key=lambda n: (n.endswith('overlapping'), int(n.split('-')[0]))):
    for w in sys.argv[1:]:
        print(f"TURNS {n:15} {w:7} " + "  ".join(f"{statistics.median(c):7.3f} ({min(c):.3f} to {max(c):.3f})" for c in zip(*rows[n, w])))
PY

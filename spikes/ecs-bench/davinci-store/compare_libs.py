#!/usr/bin/env python3
# Compares davinci_store against the best other contender per workload. Usage: compare.py log [log ...]
# With several logs (repeat rounds), each contender's p50/p99 per workload is the minimum across rounds.
import sys
sys.path.insert(0, "..")
from parse import load

def fmt(v):
    if v is None: return "-"
    if v >= 1000: return f"{v/1000:.2f}ms"
    if v >= 100: return f"{v:.0f}us"
    return f"{v:.1f}us"

best = {}
scal = {}
for path in sys.argv[1:]:
    for (who, mode), r in load(path).items():
        for k, (p50, p99, n) in r["res"].items():
            cur = best.setdefault(k, {}).get(who)
            best[k][who] = (min(p50, cur[0]), min(p99, cur[1])) if cur else (p50, p99)
        for k, v in r["sc"].items():
            scal.setdefault(k, {})[who] = v

me = "davinci/default"
print(f"{'workload':40s} {'davinci p50':>12s} {'p99':>10s}   {'best other':22s} {'p50':>10s} {'p99':>10s}  ratio")
for k in sorted(best):
    row = best[k]
    if me not in row or k.startswith("h_ref"): continue
    others = {w: v for w, v in row.items() if w != me and w != "soa/default"}
    if not others: continue
    bw, bv = min(others.items(), key=lambda kv: kv[1][0])
    mv = row[me]
    print(f"{k:40s} {fmt(mv[0]):>12s} {fmt(mv[1]):>10s}   {bw:22s} {fmt(bv[0]):>10s} {fmt(bv[1]):>10s}  {mv[0]/bv[0]:.2f}x")
print()
for k in sorted(scal):
    if not any(s in k for s in ("bytes_per", "bulk_load", "peak_rss", "j_", "mismatch", "tables", "l_bytes", "n_bytes")): continue
    vals = "  ".join(f"{w}={v:.1f}" for w, v in sorted(scal[k].items()))
    print(f"{k:34s} {vals}")

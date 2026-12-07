#!/usr/bin/env python3
# Turns run_all.sh logs into per-workload tables: rows = workload, columns = contender/variant.
import re
import sys
from collections import defaultdict

ORDER = ["soa/default", "oop/default", "godot/default", "figma/default", "entt/default", "entt/group",
         "gaia/default", "flecs/parent", "flecs/childof"]


def load(path):
    runs = {}
    cur = None
    for line in open(path, errors="replace"):
        line = line.rstrip("\n")
        m = re.match(r"### BEGIN (\S+) (\S+)", line)
        if m:
            cur = {"who": m.group(1), "mode": m.group(2), "res": {}, "sc": {}, "info": [], "rc": None, "secs": None, "err": []}
            runs[(m.group(1), m.group(2))] = cur
            continue
        m = re.match(r"### END (\S+) (\S+) rc=(\d+) secs=(\d+)", line)
        if m and cur:
            cur["rc"], cur["secs"] = int(m.group(3)), int(m.group(4))
            cur = None
            continue
        m = re.match(r"### SKIP (\S+) (\S+) (\S+)", line)
        if m:
            runs[(m.group(1), m.group(2))] = {"who": m.group(1), "mode": m.group(2), "res": {}, "sc": {}, "info": [], "rc": "skip:" + m.group(3), "secs": 0, "err": []}
            continue
        if cur is None:
            continue
        m = re.match(r"RESULT \S+ (\S+) p50_us=([\d.]+) p99_us=([\d.]+) n=(\d+)", line)
        if m:
            cur["res"][m.group(1)] = (float(m.group(2)), float(m.group(3)), int(m.group(4)))
            continue
        m = re.match(r"SCALAR \S+ (\S+) ([\-\d.]+)", line)
        if m:
            cur["sc"][m.group(1)] = float(m.group(2))
            continue
        if line.startswith("INFO "):
            cur["info"].append(line[5:])
        elif re.search(r"rror|bad_alloc|what\(\)|Abort|egmentation|Killed|terminate", line):
            cur["err"].append(line[:160])
    return runs


def fmt(v):
    if v >= 100000: return f"{v/1000:.0f}ms"
    if v >= 1000: return f"{v/1000:.2f}ms"
    if v >= 100: return f"{v:.0f}us"
    return f"{v:.2f}us"


def main():
    runs = load(sys.argv[1])
    table = defaultdict(dict)
    scal = defaultdict(dict)
    status = {}
    for (who, mode), r in runs.items():
        status.setdefault(who, []).append(f"{mode}:{r['rc']}({r['secs']}s)" + (" ERR " + " | ".join(r["err"][:2]) if r["err"] else ""))
        for k, (p50, p99, n) in r["res"].items():
            table[k][who] = f"{fmt(p50)} / {fmt(p99)}" + ("" if n >= 500 or k.startswith("m_") or k.startswith("h_ref") or k.startswith("i_snapshot") else f" (n={n})")
        for k, v in r["sc"].items():
            scal[f"{mode}:{k}"][who] = v
    cols = [c for c in ORDER if c in status] + [c for c in status if c not in ORDER]
    print("STATUS")
    for c in cols: print(f"  {c}: " + ", ".join(status[c]))
    print("\nTIMINGS p50 / p99")
    for k in sorted(table):
        print(f"{k}: " + " | ".join(f"{c}={table[k].get(c, '-')}" for c in cols))
    print("\nSCALARS")
    for k in sorted(scal):
        print(f"{k}: " + " | ".join(f"{c}={scal[k][c]:.1f}" for c in cols if c in scal[k]))
    print("\nINFO")
    for (who, mode), r in sorted(runs.items()):
        for i in r["info"]: print(f"  {who} {mode}: {i}")


if __name__ == "__main__":
    main()

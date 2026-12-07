#!/usr/bin/env python3
# flecs parent_imm vs parent_imm_traits on the workloads the traits target. Usage: flecs_traits.py log [log ...]
import sys
sys.path.insert(0, "..")
from parse import load

keys = ["a_velocity_10k_of_1M", "c_query_T_V_M", "d_attach_detach_10k", "d_single_attach", "i_delta_10k_to_bytes",
        "l_a_velocity", "l_c_query_T_V_M", "l_d_attach_detach_10k", "l_d_single_attach"]
sc = ["l_bulk_load_ms", "l_bytes_per_element", "o_bytes_per_element"]
for path in sys.argv[1:]:
    runs = load(path)
    print(path)
    for k in keys:
        vals = []
        for v in ("flecs/parent_imm", "flecs/parent_imm_traits"):
            hit = [r["res"][k] for (w, m), r in runs.items() if w == v and k in r["res"]]
            vals.append(f"{hit[0][0]:.1f}/{hit[0][1]:.1f}" if hit else "-")
        print(f"  {k:28s} plain p50/p99 us {vals[0]:>16s}   traits {vals[1]:>16s}")
    for k in sc:
        vals = []
        for v in ("flecs/parent_imm", "flecs/parent_imm_traits"):
            hit = [r["sc"][k] for (w, m), r in runs.items() if w == v and k in r["sc"]]
            vals.append(f"{hit[0]:.1f}" if hit else "-")
        print(f"  {k:28s} plain {vals[0]:>10s}   traits {vals[1]:>10s}")
    for (w, m), r in runs.items():
        if w.startswith("flecs") and r["info"]: print("  INFO", w, m, r["info"][0])

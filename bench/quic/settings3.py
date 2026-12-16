#!/usr/bin/env python3
"""N1 settings audit, third wave: the hub. Our in-flight cap and BBR's send quantum with 8 and 32 links through one bottleneck, and the clipped socket buffers with path MTU discovery required."""

from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings as s  # noqa: E402
import settings2  # noqa: E402,F401  (its rows)

s.ROWS.update({
    "d3cap": {"args": ["--cc", "bbr", "--cc-options", "R", "--probe", "on"]},  # D3 with our in-flight cap of 1.25 x BDP back on
    "q4": {"args": ["--cc", "bbr", "--cap", "off", "--cc-options", "RQ0.004:", "--probe", "on"]},  # BBR's send quantum at 4 ms of rate instead of 1 ms
    "sock208k_both_req": {"args": s.ROWS["sock208k_both"]["args"] + ["--pmtud", "1"]},
})
s.GROUPS.update({
    "w3_hub32": {"path": "fast500_rtt50", "hub": 32, "rows": ["d3", "d3cap", "today", "q4"], "bulk": 256, "cap": 90},
    "w3_hub8": {"path": "fast500_rtt50", "hub": 8, "rows": ["d3", "d3cap", "q4"], "bulk": 256, "cap": 90},
    "w3_hub32lan": {"path": "lan1g_rtt0.5", "hub": 32, "rows": ["d3", "d3cap", "q4"], "bulk": 1024, "cap": 90},
    "w3_hub32max": {"path": "lanmax_rtt0.5", "hub": 32, "rows": ["d3", "q4"], "bulk": 2048, "cap": 90},
    "w3_lanmax": {"path": "lanmax_rtt0.5", "rows": ["d3", "sock208k_both", "sock208k_both_req"], "bulk": 4096, "second": 0, "cap": 60},
})

if __name__ == "__main__":
    sys.exit(s.main())

#!/usr/bin/env python3
"""N1 settings audit, fourth wave: the cost of a lost event against picoquic's 10 ms max_ack_delay, and the hub with our in-flight cap and the larger BBR send quantum together."""

from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings as s  # noqa: E402
import settings2  # noqa: E402,F401  (its rows)
import settings3  # noqa: E402,F401  (its rows)

# 3% loss so the events' p99 falls among the lost ones; a lone loss costs the same at any rate.
s.bench.PROFILES.update({
    "lan1g_rtt0.5_loss3": {"rtt": 0.5, "jitter": 0, "loss": 3.0, "rate": 1000000, "tbf_limit": 1500000, "tbf_burst": s.tbf_burst(1000000)},
    "wifi100_rtt10_loss3": {"rtt": 10, "jitter": 2, "loss": 3.0, "rate": 100000, "tbf_limit": 3000000},
})
LONG = ["--baseline-s", "30"]  # 3,600 events alone on the link before the bulk
s.ROWS.update({
    "tl_d3": {"args": s.D3 + LONG},
    "tl_mad1": {"args": s.D3 + LONG + ["--max-ack-delay-us", "1000"]},
    "tl_repeat": {"args": s.D3 + LONG + ["--preemptive-repeat", "on"]},
    "capq4": {"args": ["--cc", "bbr", "--cc-options", "RQ0.004:", "--probe", "on"]},  # our in-flight cap on, and BBR's send quantum at 4 ms of rate
})
s.GROUPS.update({
    "w4_lanloss": {"path": "lan1g_rtt0.5_loss3", "rows": ["tl_d3", "tl_mad1", "tl_repeat"], "bulk": 64, "second": 0, "cap": 90},
    "w4_wifiloss": {"path": "wifi100_rtt10_loss3", "rows": ["tl_d3", "tl_mad1", "tl_repeat"], "bulk": 64, "second": 0, "cap": 90},
    "w4_hub8": {"path": "fast500_rtt50", "hub": 8, "rows": ["d3", "d3cap", "capq4"], "bulk": 256, "cap": 90},
    "w4_hub32": {"path": "fast500_rtt50", "hub": 32, "rows": ["d3", "d3cap", "capq4"], "bulk": 256, "cap": 90},
    "w4_hub32max": {"path": "lanmax_rtt0.5", "hub": 32, "rows": ["d3", "d3cap", "q4", "capq4"], "bulk": 2048, "cap": 90},
})

if __name__ == "__main__":
    sys.exit(s.main())

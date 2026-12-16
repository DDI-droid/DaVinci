#!/usr/bin/env python3
"""N1 settings audit, second wave: BBR's experiment flags one at a time, and the lossy Wi-Fi link, on top of the first wave's rows."""

from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings as s  # noqa: E402

s.bench.PROFILES.update({
    "wifi100_rtt10_loss1": {"rtt": 10, "jitter": 2, "loss": 1.0, "rate": 100000, "tbf_limit": 3000000},
})


def flag(letter: str) -> dict:
    """D3 with one more of picoquic's BBR experiment parts turned off (bbr.c:473-491)."""
    return {"args": ["--cc", "bbr", "--cap", "off", "--cc-options", "R" + letter, "--probe", "on"]}


s.ROWS.update({
    "bbr_E": flag("E"),  # early exit from start-up
    "bbr_H": flag("H"),  # handling of suspensions after a PTO
    "bbr_L": flag("L"),  # control of lost packets
    "bbr_D": flag("D"),  # leaving probe-up on a delay rise
    "bbr_A": flag("A"),  # entering probe-bandwidth after an app-limited spell
    # Both buffers at the stock rmem_max and wmem_max of 212992, as a process without CAP_NET_ADMIN gets them.
    "sock208k_both": {"args": s.D3 + ["--socket-buffer-mib", "0.203125", "--send-buffer-mib", "0.203125"]},
})
s.GROUPS.update({
    "w2_trains150": {"path": "shaped50_rtt150", "rows": ["d3", "bbr_E", "bbr_A", "bbr_D"], "bulk": 256, "second": 32, "cap": 75},
    "w2_long500": {"path": "net500_rtt300", "rows": ["d3", "bbr_E", "bbr_A"], "bulk": 2048, "second": 0, "cap": 120},
    "w2_wifi600": {"path": "wifi600_rtt4", "rows": ["d3", "bbr_D", "bbr_H", "bbr_A"], "bulk": 1024, "second": 0, "cap": 60},
    "w2_wifi100": {"path": "wifi100_rtt10", "rows": ["d3", "bbr_D", "bbr_H", "bbr_A"], "bulk": 512, "second": 32, "cap": 75},
    "w2_wifiloss": {"path": "wifi100_rtt10_loss1", "rows": ["d3", "repeat", "bbr_L", "bbr_H"], "bulk": 256, "second": 32, "cap": 90},
    "w2_loss50": {"path": "shaped50_rtt50_loss1", "rows": ["d3", "bbr_L"], "bulk": 128, "second": 16, "cap": 90},
    "w2_long500loss": {"path": "net500_rtt300_loss1", "rows": ["d3", "bbr_L"], "bulk": 1024, "second": 0, "cap": 120},
    "w2_lan1g": {"path": "lan1g_rtt0.5", "rows": ["d3", "bbr_D", "bbr_E", "sock208k_both"], "bulk": 2048, "second": 0, "cap": 60},
    "w2_lanmax": {"path": "lanmax_rtt0.5", "rows": ["d3", "sock208k_both"], "bulk": 4096, "second": 0, "cap": 60},
    "w2_hub32": {"path": "fast500_rtt50", "hub": 32, "rows": ["d3", "sock208k_both"], "bulk": 256, "cap": 90},
})

if __name__ == "__main__":
    sys.exit(s.main())

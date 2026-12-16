#!/usr/bin/env python3
"""N1 settings audit, tenth wave: what is left after paced progress.
fq_codel+ECN at 16 and 32 peers with its default 1024 flow buckets and with 65536, the active buckets read every 5 ms beside the backlog (two links in one
bucket share one queue), and plain picoquic with a port per peer; 8 peers; and the single links wave 9 did not cover, Wi-Fi among them, for today's stack,
paced progress and plain picoquic."""

from __future__ import annotations

import argparse
import pathlib
import statistics
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings9 as w9  # noqa: E402  (its sampler, figures and cases)

w8, w5, bench = w9.w8, w9.w5, w9.bench
D3, ECN, ours, raw = w9.D3, w9.ECN, w9.ours, w9.raw
ONE, PACED, SOCKLOOP = w9.ONE, w9.PACED, w9.SOCKLOOP
F64K = "fast500_rtt50_fqce_s_f64k"
bench.PROFILES[F64K] = dict(bench.PROFILES["fast500_rtt50_fqce_s"], aqm=["fq_codel", "ecn", "flows", "65536"])


def buckets(peers: int) -> dict:
    """The fair receiver layout, paced progress and plain picoquic, on fq_codel+ECN with 1024 flow buckets and with 65536; and ours without ECN, so CoDel drops.
    Plain picoquic's receiver serves every peer on one port, so all its links are one 5-tuple and one bucket; raw_pp gives it a port (and process) per peer, as ours has."""
    base = D3 + ECN
    return {"one": ours(peers, base, rx=ONE), "one_paced": ours(peers, base, rx=ONE + PACED), "one_paced_noecn": ours(peers, D3, rx=ONE + PACED),
            "raw": raw(peers), "raw_pp": raw(peers, procs=peers),
            "one_f64k": ours(peers, base, rx=ONE, path=F64K), "one_paced_f64k": ours(peers, base, rx=ONE + PACED, path=F64K), "raw_pp_f64k": raw(peers, procs=peers, path=F64K)}


def eight(ecn: bool) -> dict:
    base = D3 + (ECN if ecn else [])
    cases = {"d3": ours(8, base), "one": ours(8, base, rx=ONE), "one_paced": ours(8, base, rx=ONE + PACED), "raw": raw(8)}
    return cases | ({"raw_pp": raw(8, procs=8)} if ecn else {})


SINGLE = w9.SINGLE
SHORT = {"d3": ours(1, D3), "paced": ours(1, D3, rx=PACED), "raw": raw(1)}
GROUPS = {
    "w10_fqe32": {"path": "fast500_rtt50_fqce_s", "bulk": 256, "cap": 90, "cases": buckets(32)},
    "w10_fqe16": {"path": "fast500_rtt50_fqce_s", "bulk": 256, "cap": 90, "cases": buckets(16)},
    "w10_fifo8": {"path": "fast500_rtt50_s", "bulk": 256, "cap": 90, "cases": eight(False)},
    "w10_fqe8": {"path": "fast500_rtt50_fqce_s", "bulk": 256, "cap": 90, "cases": eight(True)},
    "w10_wifi": {"path": "wifi100_rtt10_s", "bulk": 512, "cap": 75, "cases": SINGLE},
    "w10_lan1g": {"path": "lan1g_rtt0.5_s", "bulk": 1024, "cap": 90, "cases": SHORT},
    "w10_f200": {"path": "fast200_rtt150_s", "bulk": 1024, "cap": 90, "cases": SHORT},
    "w10_n500": {"path": "net500_rtt300_s", "bulk": 2048, "cap": 120, "cases": SHORT},
}


class QdiscSampler(w9.FastSampler):
    """Wave 9's sampler with the fq_codel's active flow buckets beside the backlog (qdisc_nl.py)."""

    def __enter__(self):
        self.buckets: list[tuple[int, int]] = []
        self.helper = subprocess.Popen(bench.ns(bench.NS_CLIENT) + ["taskset", "-c", "0,1", sys.executable, "-I", str(w9.HERE / "qdisc_nl.py"), bench.IF_CLIENT,
                                                                    str(w9.BACKLOG_US), str(self.path)], text=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        return w9.FastSampler.__bases__[0].__enter__(self)

    def read_backlog(self) -> None:
        try:
            lines = self.path.read_text(encoding="ascii").splitlines()
        except OSError:
            return
        backlog, flows = [], []
        for line in lines:
            parts = line.split(",")
            if len(parts) != 3:
                continue
            try:
                stamp, value, count = int(parts[0]), int(parts[1]), int(parts[2])
            except ValueError:
                continue
            backlog.append((stamp, value))
            if count >= 0:
                flows.append((stamp, count))
        self.backlog, self.buckets = backlog, flows

    def queue_between(self, start: int, end: int, rate_kbit: int) -> dict:
        out = super().queue_between(start, end, rate_kbit)
        counts = sorted(count for t, count in self.buckets if start <= t <= end)
        if counts:
            out.update({"fq_buckets_max": counts[-1], "fq_buckets_p50": counts[len(counts) // 2], "fq_buckets_p90": counts[min(len(counts) - 1, int(0.9 * len(counts)))]})
        return out


def events(rows: list[dict]) -> dict:
    """Wave 9's event figures, plus the absolute one-way delays behind them (the added p99 subtracts each stack's own baseline p99)."""
    out = w9.events(rows)
    if rows:
        out["ev_base_p50_ms"] = round(statistics.median(row["baseline_p50_us"] for row in rows) / 1000, 2)
        out["ev_base_p99_ms"] = round(max(row["baseline_p99_us"] for row in rows) / 1000, 2)
        out["ev_steady_p50_ms"] = round(statistics.median(row["steady_p50_us"] for row in rows) / 1000, 2)
        out["ev_steady_p99_ms"] = round(max(row["steady_p99_us"] for row in rows) / 1000, 2)
    return out


def main() -> int:
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--output", required=True)
    known, _ = parser.parse_known_args()
    w9._OUT.append(pathlib.Path(known.output).resolve())
    w9._OUT[0].mkdir(parents=True, exist_ok=True)
    w8.GROUPS.clear()
    w8.GROUPS.update(GROUPS)
    w5.Sampler = QdiscSampler
    w5.events = events
    w8.finish = w9.finish
    return w8.main()


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""N1 settings audit, side run beside wave 11: behind fq_codel+ECN with 65,536 buckets at 16 and 32 peers, paced progress and train mode crossed
(one, one_notrain, one_paced, one_paced_notrain) against plain picoquic with a port per peer. Adds per link the ACK frames the sender's congestion
controller heard per data packet, and the spacing of what arrived at the sender (send watch), so the ACK clock at a 1/N share can be read."""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings10 as w10  # noqa: E402  (its sampler, figures, cases and the 65,536-bucket path)

w9, w8, w5 = w10.w9, w10.w8, w10.w5
D3, ECN, ours, raw = w10.D3, w10.ECN, w10.ours, w10.raw
ONE, PACED, F64K = w10.ONE, w10.PACED, w10.F64K
NOTRAIN = ["--train", "off"]  # picoquic paces packet by packet (picoquic_set_packet_train_mode 0), as plain picoquic's default


def crossed(peers: int) -> dict:
    base = D3 + ECN
    return {"one": ours(peers, base, rx=ONE, path=F64K), "one_notrain": ours(peers, base + NOTRAIN, rx=ONE, path=F64K),
            "one_paced": ours(peers, base, rx=ONE + PACED, path=F64K), "one_paced_notrain": ours(peers, base + NOTRAIN, rx=ONE + PACED, path=F64K),
            "raw_pp": raw(peers, procs=peers, path=F64K)}


GROUPS = {
    "w12_fqe32": {"path": F64K, "bulk": 256, "cap": 90, "cases": crossed(32)},
    "w12_fqe16": {"path": F64K, "bulk": 256, "cap": 90, "cases": crossed(16)},
}


def spread(values: list[float]) -> list[float]:
    values = sorted(values)
    return [round(values[int(q * (len(values) - 1))], 3) for q in (0.1, 0.5, 0.9)] if values else []


def ack_clock(out: pathlib.Path, label: str) -> dict:
    """Per link: data packets per ACK frame heard (LINKPROBE for ours, RESULT for plain picoquic), and from the send watch the arrival gap p50 and
    the share of arrivals under 1 ms apart."""
    per_ack: list[float] = []
    client = out / f"{label}.client.log"
    if client.exists():
        for line in client.read_text(encoding="utf-8", errors="replace").splitlines():
            for tag, key in (("LINKPROBE {", "packets_sent"), ("RESULT {", "packets")):
                if tag in line:
                    try:
                        row = json.loads(line[line.index(tag) + len(tag) - 1:])
                    except ValueError:
                        continue
                    if row.get("acks") and row.get(key):
                        per_ack.append(row[key] / row["acks"])
    gap_p50: list[float] = []
    under_1ms: list[float] = []
    per_arrival: list[float] = []
    for entry in w8.read_watch(out, f"{label}.swtx"):
        if entry.get("packets", 0) > 100 and entry.get("arrivals"):
            gaps = entry["arrival_gaps"]
            gap_p50.append(w8.hist_quantile(gaps, 0.5))
            under_1ms.append(w8.hist_below(gaps, 1024) or 0.0)
            per_arrival.append(entry["packets"] / entry["arrivals"])
    return {"link_data_per_ack": spread(per_ack), "link_ack_gap_p50_us": spread(gap_p50), "link_ack_lt1ms_pct": spread(under_1ms),
            "link_data_per_arrival": spread(per_arrival)}


def finish(summary: dict, out: pathlib.Path, label: str, group: dict, peers: int, window, series: pathlib.Path, repeat: int) -> dict:
    summary = w9.finish(summary, out, label, group, peers, window, series, repeat)
    summary.update(ack_clock(out, label))
    return summary


def main() -> int:
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--output", required=True)
    known, _ = parser.parse_known_args()
    w9._OUT.append(pathlib.Path(known.output).resolve())
    w9._OUT[0].mkdir(parents=True, exist_ok=True)
    w8.GROUPS.clear()
    w8.GROUPS.update(GROUPS)
    w5.Sampler = w10.QdiscSampler
    w5.events = w10.events
    w8.finish = finish
    return w8.main()


if __name__ == "__main__":
    sys.exit(main())

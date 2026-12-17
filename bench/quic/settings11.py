#!/usr/bin/env python3
"""N1 settings audit, eleventh wave: paced progress with picoquic's packet trains off.
In train mode a link that has used its pacing bucket waits for up to 10 packet times and then sends them together (picoquic pacing.c
picoquic_is_authorized_by_pacing). Behind fq_codel, at a 1/N share, that burst and wait fall on the link's own events; on a shaped single link R1 measured
trains at -3.8 to -4.5% goodput at 50 Mbit/s. Each group runs today's stack, paced progress, paced progress without trains, and plain picoquic."""

from __future__ import annotations

import argparse
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings10 as w10  # noqa: E402  (its sampler, figures, cases and the 65,536-bucket path)

w9, w8, w5 = w10.w9, w10.w8, w10.w5
D3, ECN, ours, raw = w10.D3, w10.ECN, w10.ours, w10.raw
ONE, PACED, F64K = w10.ONE, w10.PACED, w10.F64K
NOTRAIN = ["--train", "off"]  # picoquic paces packet by packet (picoquic_set_packet_train_mode 0)


def fq(peers: int) -> dict:
    """fq_codel+ECN with 65,536 buckets, so no two links share one; plain picoquic with a port per peer."""
    base = D3 + ECN
    return {"one_paced": ours(peers, base, rx=ONE + PACED, path=F64K), "one_paced_notrain": ours(peers, base + NOTRAIN, rx=ONE + PACED, path=F64K),
            "raw_pp": raw(peers, procs=peers, path=F64K)}


def fifo(peers: int) -> dict:
    return {"d3": ours(peers, D3), "one_paced": ours(peers, D3, rx=ONE + PACED), "one_paced_notrain": ours(peers, D3 + NOTRAIN, rx=ONE + PACED), "raw": raw(peers)}


SINGLE = {"d3": ours(1, D3), "paced": ours(1, D3, rx=PACED), "paced_notrain": ours(1, D3 + NOTRAIN, rx=PACED), "raw": raw(1)}
GROUPS = {
    "w11_fqe32": {"path": F64K, "bulk": 256, "cap": 90, "cases": fq(32)},
    "w11_fqe16": {"path": F64K, "bulk": 256, "cap": 90, "cases": fq(16)},
    "w11_fifo32": {"path": "fast500_rtt50_s", "bulk": 256, "cap": 90, "cases": fifo(32)},
    "w11_fifo8": {"path": "fast500_rtt50_s", "bulk": 256, "cap": 90, "cases": fifo(8)},
    "w11_net50": {"path": "shaped50_rtt50_s", "bulk": 128, "cap": 90, "cases": SINGLE},
    "w11_wifi": {"path": "wifi100_rtt10_s", "bulk": 512, "cap": 75, "cases": SINGLE},
    "w11_f200": {"path": "fast200_rtt150_s", "bulk": 1024, "cap": 90, "cases": SINGLE},
    "w11_n500": {"path": "net500_rtt300_s", "bulk": 2048, "cap": 120, "cases": SINGLE},
    "w11_lan1g": {"path": "lan1g_rtt0.5_s", "bulk": 1024, "cap": 90, "cases": SINGLE},
}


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
    w8.finish = w9.finish
    return w8.main()


if __name__ == "__main__":
    sys.exit(main())

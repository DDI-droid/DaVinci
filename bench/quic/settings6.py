#!/usr/bin/env python3
"""N1 settings audit, sixth wave: the full impact of each proposed change, one at a time against D3, on every link type in the audit's range."""

from __future__ import annotations

import argparse
import json
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings as s  # noqa: E402
import settings2  # noqa: E402,F401  (its paths)
import settings3  # noqa: E402,F401
import settings4  # noqa: E402  (its 3% loss paths and LONG)
import settings5  # noqa: E402  (fq_codel counts)

bench = s.bench
D3 = s.D3
LONG = settings4.LONG
ECN_AQM = ["fq_codel", "ecn"]

bench.PROFILES.update({"fast200_rtt150_loss1": dict(bench.PROFILES["fast200_rtt150"], loss=1.0)})
# B4: the same single links with fq_codel marking ECN in place of the bucket's FIFO.
ECN_PATHS = ["lan1g_rtt0.5", "wifi100_rtt10", "wifi100_rtt10_loss1", "shaped50_rtt50", "shaped50_rtt50_loss1", "fast200_rtt150", "fast200_rtt150_loss1",
             "net500_rtt300", "net500_rtt300_loss1"]
for _path in ECN_PATHS:
    bench.PROFILES[f"{_path}_fqe"] = dict(bench.PROFILES[_path], aqm=ECN_AQM)

s.ROWS.update({
    "mad1": {"args": D3 + ["--max-ack-delay-us", "1000"]},  # B2
    "ecn": {"args": D3 + ["--ecn", "on"]},  # B4
    "tl_pmtud_req": {"args": D3 + LONG + ["--pmtud", "1"]},  # B1 on the 3% rows
    "tl_q256k": {"args": D3 + LONG, "build": "q256k"},  # B3 on the 3% rows
})
FLIPS = ["d3", "pmtud_req", "mad1", "q256k"]  # B1 PMTUD required, B2 max_ack_delay 1 ms, B3 send quantum cap 256 KiB
FLIPS_LONG = ["tl_d3", "tl_pmtud_req", "tl_mad1", "tl_q256k"]
GROUPS = {
    "w6_lan1g": {"path": "lan1g_rtt0.5", "rows": FLIPS, "bulk": 1024, "second": 0, "cap": 90},
    "w6_lanmax": {"path": "lanmax_rtt0.5", "rows": FLIPS, "bulk": 4096, "second": 0, "cap": 60},
    "w6_wifi": {"path": "wifi100_rtt10", "rows": FLIPS, "bulk": 512, "second": 32, "cap": 75},
    "w6_wifiloss": {"path": "wifi100_rtt10_loss1", "rows": FLIPS, "bulk": 256, "second": 32, "cap": 90},
    "w6_net50": {"path": "shaped50_rtt50", "rows": FLIPS, "bulk": 128, "second": 16, "cap": 90},
    "w6_net50loss": {"path": "shaped50_rtt50_loss1", "rows": FLIPS, "bulk": 128, "second": 16, "cap": 90},
    "w6_f200": {"path": "fast200_rtt150", "rows": FLIPS, "bulk": 1024, "second": 0, "cap": 90},
    "w6_f200loss": {"path": "fast200_rtt150_loss1", "rows": FLIPS, "bulk": 512, "second": 0, "cap": 120},
    "w6_n500": {"path": "net500_rtt300", "rows": FLIPS, "bulk": 2048, "second": 0, "cap": 120},
    "w6_n500loss": {"path": "net500_rtt300_loss1", "rows": FLIPS, "bulk": 1024, "second": 0, "cap": 120},
    "w6_lanloss3": {"path": "lan1g_rtt0.5_loss3", "rows": FLIPS_LONG, "bulk": 64, "second": 0, "cap": 90},
    "w6_wifiloss3": {"path": "wifi100_rtt10_loss3", "rows": FLIPS_LONG, "bulk": 64, "second": 0, "cap": 90},
    "w6_hub8": {"path": "fast500_rtt50", "hub": 8, "rows": FLIPS, "bulk": 256, "cap": 90},
    "w6_hub32": {"path": "fast500_rtt50", "hub": 32, "rows": FLIPS, "bulk": 256, "cap": 90},
}
_ECN_GROUPS = {"lan1g_rtt0.5": ("w6e_lan1g", 1024, 0, 90), "wifi100_rtt10": ("w6e_wifi", 512, 32, 75), "wifi100_rtt10_loss1": ("w6e_wifiloss", 256, 32, 90),
               "shaped50_rtt50": ("w6e_net50", 128, 16, 90), "shaped50_rtt50_loss1": ("w6e_net50loss", 128, 16, 90), "fast200_rtt150": ("w6e_f200", 1024, 0, 90),
               "fast200_rtt150_loss1": ("w6e_f200loss", 512, 0, 120), "net500_rtt300": ("w6e_n500", 2048, 0, 120), "net500_rtt300_loss1": ("w6e_n500loss", 1024, 0, 120)}
for _path, (_name, _bulk, _second, _cap) in _ECN_GROUPS.items():
    GROUPS[_name] = {"path": f"{_path}_fqe", "rows": ["d3", "ecn"], "bulk": _bulk, "second": _second, "cap": _cap}
s.GROUPS.update(GROUPS)


def counts(summary: dict, out: pathlib.Path, group: dict, name: str, repeat: int) -> None:
    """Packets each way, losses, spurious losses and ECN marks, from the run's saved JSON, under the same names for one link and for the hub."""
    path = group["path"]
    qdisc = out / (f"hub{group['hub']}_{path}_{name}_r{repeat}.qdisc.txt" if "hub" in group else f"{path}_{name}_r{repeat}.qdisc.txt")
    if qdisc.exists():
        summary.update(settings5.fq_codel_counts(qdisc.read_text(encoding="utf-8")))
    if "hub" in group:
        saved = json.loads((out / f"hub{group['hub']}_{path}_{name}_r{repeat}.json").read_text(encoding="utf-8"))
        client, servers = saved.get("client", {}), [server for server in saved.get("servers", []) if server]
        summary["tx_packets"] = client.get("links_packets_sent")
        summary["ack_packets"] = sum(server.get("link", {}).get("packets_sent", 0) for server in servers)
        summary["bytes_per_packet"] = s.q.ratio(client.get("links_bytes_sent"), client.get("links_packets_sent"))
        summary["lost_packets"] = client.get("links_lost")
        summary["spurious"] = client.get("links_spurious")
        firsts = [(server["loaded_p99_us"] - server["baseline_p99_us"]) / 1000.0 for server in servers if server.get("loaded_events")]
        summary["first_p99_added_ms"] = max(firsts) if firsts else None
        summary["steady_p50_added_ms"] = summary.get("median_steady_p50_added_ms")
        summary["steady_p99_added_ms"] = summary.get("worst_steady_p99_added_ms")
        summary["ce_received"] = sum(server.get("ce_received", 0) for server in servers)
        return
    saved = json.loads((out / f"{path}_{name}_r{repeat}.json").read_text(encoding="utf-8"))
    client, server = saved.get("client", {}), saved.get("server", {})
    summary["tx_packets"] = client.get("link", {}).get("packets_sent")
    summary["ack_packets"] = server.get("link", {}).get("packets_sent")
    summary["ce_received"] = server.get("ce_received")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, help="quic_bench")
    parser.add_argument("--alt", action="append", default=[], help="name=path of a quic_bench built on a patched picoquic")
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--group", required=True, choices=tuple(GROUPS))
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--rows", default="", help="comma-separated subset of the group's rows")
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    group = dict(GROUPS[args.group])
    binaries = {"main": args.binary}
    for item in args.alt:
        key, _, value = item.partition("=")
        binaries[key] = value
    names = [name for name in group["rows"] if s.ROWS[name].get("build", "main") in binaries and (not args.rows or name in args.rows.split(","))]
    certs = bench.make_certs(out)
    model = bench.cpu_model()
    summaries: list[dict] = []
    try:
        for repeat in range(args.repeats):
            order = names[repeat % len(names):] + names[:repeat % len(names)]
            for name in order:
                bench.setup(bench.PROFILES[group["path"]], False, out)
                runner = s.run_hub if "hub" in group else s.run_ours
                summary = runner(args, binaries, certs, out, group, name, repeat)
                try:
                    counts(summary, out, group, name, repeat)
                except (OSError, ValueError, KeyError, TypeError) as error:
                    summary["counts_error"] = repr(error)
                summary.update({"group": args.group, "arch": args.arch, "cpu_model": model, "row": name})
                summaries.append(summary)
                print("SUMMARY " + json.dumps(summary), flush=True)
    finally:
        bench.teardown()
    (out / f"summary-{args.group}-{args.arch}.json").write_text(json.dumps(summaries, indent=1), encoding="utf-8")
    for entry in summaries:
        if entry.get("failed_run"):
            print(f"failed run: {entry.get('row')} repeat {entry.get('repeat')}: {entry.get('why', '')}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

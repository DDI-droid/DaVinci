#!/usr/bin/env python3
"""N1 settings audit: each setting as it ships against one candidate value, on the link where it would bind, with raw picoquic beside it."""

from __future__ import annotations

import argparse
import importlib.util
import json
import pathlib
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import run as bench  # noqa: E402

# queue.py by path: imported by its own name it would stand in for the standard library's queue.
_spec = importlib.util.spec_from_file_location("n1_queue", pathlib.Path(__file__).resolve().parent / "queue.py")
q = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(q)

MIB = 1024 * 1024


def tbf_burst(rate_kbit: int) -> int:
    return max(bench.TBF_BURST_BYTES, rate_kbit * 1000 // 8 // 1000)  # a millisecond of bytes at rate


# The audit's links. Shaped ones hold 240 ms of bytes at their rate unless a LAN switch's shallower buffer is meant.
bench.PROFILES.update({
    "lan1g_rtt0.5": {"rtt": 0.5, "jitter": 0, "loss": 0.0, "rate": 1000000, "tbf_limit": 1500000, "tbf_burst": tbf_burst(1000000)},
    "lanmax_rtt0.5": {"rtt": 0.5, "jitter": 0, "loss": 0.0, "rate": None},
    "wifi600_rtt4": {"rtt": 4, "jitter": 2, "loss": 0.0, "rate": 600000, "tbf_limit": 15000000, "tbf_burst": tbf_burst(600000)},
    "wifi100_rtt10": {"rtt": 10, "jitter": 2, "loss": 0.0, "rate": 100000, "tbf_limit": 3000000},
    "net10_rtt50": {"rtt": 50, "jitter": 2, "loss": 0.0, "rate": 10000, "tbf_limit": 300000},
    "net50_rtt300": {"rtt": 300, "jitter": 5, "loss": 0.0, "rate": 50000},
    "net500_rtt300": {"rtt": 300, "jitter": 5, "loss": 0.0, "rate": 500000, "tbf_limit": 15000000, "tbf_burst": tbf_burst(500000)},
    "net500_rtt300_loss1": {"rtt": 300, "jitter": 5, "loss": 1.0, "rate": 500000, "tbf_limit": 15000000, "tbf_burst": tbf_burst(500000)},
})

# D3 as decided: BBR without its quick re-probing, no in-flight cap of ours; every candidate changes one thing from it.
D3 = ["--cc", "bbr", "--cap", "off", "--cc-options", "R", "--probe", "on"]
ROWS: dict[str, dict] = {
    "today": {"args": ["--cc", "bbr", "--probe", "on"]},
    "rapid": {"args": ["--cc", "bbr", "--cap", "off", "--probe", "on"]},
    "d3": {"args": D3},
    "d3_notrain": {"args": D3 + ["--train", "off"]},
    "sock4": {"args": D3 + ["--socket-buffer-mib", "4"]},
    "sock128": {"args": D3 + ["--socket-buffer-mib", "128"]},
    "sock208k": {"args": D3 + ["--socket-buffer-mib", "0.203125"]},  # what a process without CAP_NET_ADMIN gets under the stock rmem_max of 212992
    "train8": {"args": D3 + ["--max-train", "8"]},
    "train44": {"args": D3 + ["--max-train", "44"]},  # the most 1472-byte segments one 64 KB GSO send holds
    "slack1": {"args": D3 + ["--timer-slack-ns", "1"]},
    "pmtud_req": {"args": D3 + ["--pmtud", "1"]},
    "mtu1280": {"args": D3 + ["--mtu-max", "1280"]},
    "pad": {"args": D3 + ["--padding-multiple", "1500"]},  # every packet padded to the path MTU, so no short packet ends a GSO train
    "noackfreq": {"args": D3 + ["--min-ack-delay-us", "0"]},
    "repeat": {"args": D3 + ["--preemptive-repeat", "on"]},
    "wifi_t": {"args": ["--cc", "bbr", "--cap", "off", "--cc-options", "RT10000:", "--probe", "on"]},
    "open": {"args": D3 + ["--first-window-mib", "64"]},
    "win256": {"args": D3 + ["--stream-window-mib", "256", "--connection-window-mib", "512"]},
    # picoquic constants, flipped by a patched build of the same pin (the workflow logs each patch).
    "longrtt": {"args": D3, "build": "longrtt"},
    "cwin32": {"args": D3, "build": "cwin32"},
    "q256k": {"args": D3, "build": "q256k"},
}
GROUPS: dict[str, dict] = {
    "trains150": {"path": "shaped50_rtt150", "rows": ["today", "rapid", "d3", "d3_notrain", "pmtud_req"], "bulk": 256, "second": 32, "cap": 75},
    "trains200": {"path": "fast200_rtt150", "rows": ["rapid", "d3", "d3_notrain", "pmtud_req"], "bulk": 1024, "second": 0, "cap": 90},
    "trains50": {"path": "shaped50_rtt50", "rows": ["rapid", "d3", "d3_notrain"], "bulk": 256, "second": 32, "cap": 75},
    "trains10": {"path": "net10_rtt50", "rows": ["rapid", "d3", "d3_notrain"], "bulk": 48, "second": 8, "cap": 75},
    "wifi600": {"path": "wifi600_rtt4", "rows": ["rapid", "d3", "d3_notrain", "noackfreq", "wifi_t"], "bulk": 1024, "second": 0, "cap": 60},
    "wifi100": {"path": "wifi100_rtt10", "rows": ["rapid", "d3", "d3_notrain", "noackfreq", "wifi_t"], "bulk": 512, "second": 32, "cap": 75},
    "lan1g": {"path": "lan1g_rtt0.5", "rows": ["d3", "d3_notrain", "sock208k", "sock4", "train8", "train44", "slack1", "pmtud_req", "mtu1280", "pad"], "bulk": 2048, "second": 0,
              "cap": 60},
    "lanmax": {"path": "lanmax_rtt0.5", "rows": ["d3", "d3_notrain", "sock208k", "sock4", "sock128", "train8", "train44", "slack1", "pmtud_req", "mtu1280", "pad", "q256k"],
               "bulk": 4096, "second": 0, "cap": 60},
    "long500": {"path": "net500_rtt300", "rows": ["rapid", "d3", "open", "win256", "pmtud_req", "longrtt", "cwin32"], "bulk": 2048, "second": 0, "cap": 120},
    "long500loss": {"path": "net500_rtt300_loss1", "rows": ["d3", "open", "win256", "pmtud_req", "repeat", "longrtt"], "bulk": 1024, "second": 0, "cap": 120},
    "loss50": {"path": "shaped50_rtt50_loss1", "rows": ["d3", "pmtud_req", "repeat"], "bulk": 128, "second": 16, "cap": 90},
    "long50": {"path": "net50_rtt300", "rows": ["rapid", "d3", "d3_notrain", "longrtt", "cwin32"], "bulk": 256, "second": 32, "cap": 90},
    "hub8": {"path": "fast500_rtt50", "hub": 8, "rows": ["d3", "d3_notrain", "slack1", "sock128", "sock208k"], "bulk": 256, "cap": 90},
    "hub32": {"path": "fast500_rtt50", "hub": 32, "rows": ["d3", "d3_notrain", "slack1", "sock128", "sock208k"], "bulk": 256, "cap": 90},
}
REFERENCE = "picoquic_raw_bbr"
HUB_LINKS = "40"


def udp_counters(name: str) -> dict:
    """The namespace's UDP counters from /proc/net/snmp; each run's namespaces are new, so these are the run's own."""
    lines = [line.split() for line in bench.sh(bench.ns(name) + ["cat", "/proc/net/snmp"]).stdout.splitlines() if line.startswith("Udp:")]
    if len(lines) < 2:
        return {}
    return {key: int(value) for key, value in zip(lines[0][1:], lines[1][1:])}


def drops(summary: dict) -> None:
    for side, name in (("client", bench.NS_CLIENT), ("server", bench.NS_SERVER)):
        counters = udp_counters(name)
        for key in ("RcvbufErrors", "SndbufErrors", "InErrors", "InDatagrams", "OutDatagrams"):
            summary[f"udp_{side}_{key}"] = counters.get(key)


def t90_ms(bins: list[int], rate_kbit: int | None, rtt: float) -> float | None:
    """Milliseconds until the trailing window's payload first reached 90% of what the path carries (93.4% of its rate is payload)."""
    if not rate_kbit or not bins:
        return None
    return bench.time_to_rate(bins, 0.9 * 0.934 * rate_kbit / 1000, int(max(100, rtt)))


def run_ours(args, binaries: dict, certs: dict, out: pathlib.Path, group: dict, name: str, repeat: int) -> dict:
    path = group["path"]
    profile = bench.PROFILES[path]
    label = f"{path}_{name}_r{repeat}"
    row = ROWS[name]
    binary = binaries[row.get("build", "main")]
    series_client = ["--series", str(out / f"{label}.client.csv")]
    common = ["--bulk-mib", str(group["bulk"]), "--cap-s", str(group["cap"]), "--second-mib", str(group.get("second", 0))]
    server, client = bench.run_pair(binary, certs, row["args"] + ["--series", str(out / f"{label}.server.csv")],
                                    ["--scenario", "events_behind_bulk"] + row["args"] + common + series_client, int(group["cap"]) * 2 + 60, out, label)
    neck = bench.queue_summary(profile["rate"], profile["rtt"] / 2)
    neck.update(bench.qdisc_counts((out / f"{label}.qdisc.txt").read_text(encoding="utf-8")))
    summary = bench.summarize(path, name, repeat, server, client)
    summary.update(neck)
    drops(summary)
    (out / f"{label}.json").write_text(json.dumps({"server": server, "client": client, "bottleneck": neck, "row": row}), encoding="utf-8")
    if summary.get("failed_run"):
        return summary
    link = client.get("link", {})
    summary["bytes_per_packet"] = q.ratio(link.get("bytes_sent"), link.get("packets_sent"))
    summary["t90_first_ms"] = t90_ms(server.get("first_bins_10ms", []), profile["rate"], profile["rtt"])
    summary["t90_second_ms"] = t90_ms(server.get("later_bins_10ms", []), profile["rate"], profile["rtt"]) if summary.get("first_done") else None
    summary["first_record_seconds"] = server.get("first_record_seconds")
    for key in ("send_calls", "segments_sent", "gso_calls", "send_would_block", "loop_iterations", "wakeups", "receive_calls", "datagrams_received"):
        summary[f"client_{key}"] = client.get(key)
    summary["segments_per_send"] = q.ratio(client.get("segments_sent"), client.get("send_calls"))
    summary["spurious"] = link.get("spurious")
    start, end = server.get("steady_from_ns", 0), server.get("window_end_ns", 0)
    client_rows = q.between(q.read_series(out / f"{label}.client.csv"), start, end)
    server_rows = q.between(q.read_series(out / f"{label}.server.csv"), start, end)
    if len(client_rows) >= 2:
        summary.update(q.held_figures(client_rows, q.HELD))
        summary.update(q.sender_figures(client_rows))
    if server_rows:
        summary.update(q.receiver_figures(server_rows, True))
    return summary


def run_reference(args, certs: dict, out: pathlib.Path, group: dict, repeat: int) -> dict:
    """Raw picoquic BBR on its own loop and sockets, no cap, with our socket buffer and windows so neither binds before ours does."""
    path = group["path"]
    profile = bench.PROFILES[path]
    label = f"{path}_{REFERENCE}_r{repeat}"
    common = ["--port", str(bench.PORT), "--cc", "bbr", "--socket-buffer", str(32 * MIB), "--cap", "off", "--chunk", "16384",
              "--win-stream", str(64 * MIB), "--win-conn", str(128 * MIB)]

    def go() -> dict:
        server = bench.launch(bench.NS_SERVER, "2,3", args.reference, ["--role", "server", "--duty", "receiver", "--cert", certs["server_cert"], "--key", certs["server_key"]] + common)
        time.sleep(1.0)
        samples = out / f"{label}.samples.csv"
        client = bench.launch(bench.NS_CLIENT, "0,1", args.reference, ["--role", "client", "--duty", "sender", "--host", bench.IP_SERVER, "--bulk-bytes", str(group["bulk"] * MIB),
                                                                         "--cap-seconds", str(group["cap"]), "--samples", str(samples), "--warmup", "0.5", "--baseline", "3"] + common)
        try:
            client_out, client_err = client.communicate(timeout=int(group["cap"]) * 2 + 60)
        except subprocess.TimeoutExpired:
            client.kill()
            client_out, client_err = client.communicate()
        server.terminate()
        try:
            server_out, server_err = server.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            server.kill()
            server_out, server_err = server.communicate()
        (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
        (out / f"{label}.server.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-20000:], encoding="utf-8")
        result: dict = {}
        for line in client_out.splitlines():
            if line.startswith("RESULT {"):
                result = json.loads(line[len("RESULT "):])
        kib = result.get("bulk_bytes", 0) / 1024.0
        result["cpu_us_per_kib"] = result.get("sender_cpu_ns", 0) / 1000.0 / kib if kib else -1.0
        phases: dict[str, list[int]] = {"0": [], "1": []}
        if samples.exists():
            for line in samples.read_text(encoding="utf-8").splitlines():
                phase, _, rtt = line.partition(",")
                if phase in phases and rtt:
                    phases[phase].append(int(rtt))
        for name, values in (("baseline", sorted(phases["0"])), ("loaded", sorted(phases["1"]))):
            for quantile in (50, 99):
                result[f"{name}_p{quantile}_us"] = values[min(len(values) - 1, len(values) * quantile // 100)] if values else -1
        return result

    reference = q.sampled(go)
    neck = q.bottleneck(profile, out, label)
    (out / f"{label}.json").write_text(json.dumps({"reference": reference, "bottleneck": neck}), encoding="utf-8")
    summary = {"path": path, "controller": REFERENCE, "repeat": repeat, "failed_run": not reference.get("bulk_bytes"), "completed": reference.get("completed"),
               "bulk_mbit": reference.get("goodput_mbit_s"), "process_cpu_us_per_kib": reference.get("cpu_us_per_kib"),
               "rtt_baseline_p50_ms": reference.get("baseline_p50_us", -1) / 1000.0, "rtt_loaded_p50_ms": reference.get("loaded_p50_us", -1) / 1000.0,
               "events_added_p50_ms": (reference.get("loaded_p50_us", -1) - reference.get("baseline_p50_us", -1)) / 1000.0,
               "events_added_p99_ms": (reference.get("loaded_p99_us", -1) - reference.get("baseline_p99_us", -1)) / 1000.0}
    summary.update(neck)
    drops(summary)
    return summary


def run_hub(args, binaries: dict, certs: dict, out: pathlib.Path, group: dict, name: str, repeat: int) -> dict:
    """One sender stack, the main node, to a separate receiver process per peer, every link through the same bottleneck."""
    path = group["path"]
    profile = bench.PROFILES[path]
    peers = int(group["hub"])
    label = f"hub{peers}_{path}_{name}_r{repeat}"
    row = ROWS[name]
    binary = binaries[row.get("build", "main")]
    extra = row["args"] + ["--max-links", HUB_LINKS]

    def go():
        servers = [bench.launch(bench.NS_SERVER, "2,3", binary, ["--role", "server", "--listen", f"{bench.IP_SERVER}:{bench.PORT + i}", "--cert", certs["server_cert"],
                                                                  "--key", certs["server_key"]] + extra) for i in range(peers)]
        time.sleep(1.5)
        client = bench.launch(bench.NS_CLIENT, "0,1", binary, ["--role", "client", "--host", bench.IP_SERVER, "--port", str(bench.PORT), "--cert", certs["client_cert"],
                                                                "--key", certs["client_key"], "--scenario", "hub", "--peers", str(peers), "--bulk-mib", str(group["bulk"]),
                                                                "--cap-s", str(group["cap"]), "--connect-s", "40"] + extra)
        try:
            client_out, client_err = client.communicate(timeout=int(group["cap"]) + 120)
        except subprocess.TimeoutExpired:
            client.kill()
            client_out, client_err = client.communicate()
            client_out += '\n{"timeout": true}'
        time.sleep(0.5)
        results = []
        for i, server in enumerate(servers):
            server.terminate()
            try:
                server_out, server_err = server.communicate(timeout=30)
            except subprocess.TimeoutExpired:
                server.kill()
                server_out, server_err = server.communicate()
            if i < 2:
                (out / f"{label}.server{i}.log").write_text(server_out + "\n--- stderr ---\n" + server_err[-5000:], encoding="utf-8")
            results.append(bench.last_json(server_out))
        (out / f"{label}.client.log").write_text(client_out + "\n--- stderr ---\n" + client_err[-20000:], encoding="utf-8")
        return results, bench.last_json(client_out)

    servers, client = q.sampled(go)
    neck = q.bottleneck(profile, out, label)
    (out / f"{label}.json").write_text(json.dumps({"servers": servers, "client": client, "bottleneck": neck}), encoding="utf-8")
    complete = [s for s in servers if s]
    added = [(s.get("steady_p99_us", -1) - s.get("baseline_p99_us", -1)) / 1000.0 for s in complete if s.get("steady_events")]
    added50 = [(s.get("steady_p50_us", -1) - s.get("baseline_p50_us", -1)) / 1000.0 for s in complete if s.get("steady_events")]
    seconds = client.get("seconds") or 0
    summary = {"path": path, "controller": name, "repeat": repeat, "peers": peers, "failed_run": not client.get("bulk_done"),
               "servers_reporting": len(complete), "bulk_done": client.get("bulk_done"),
               "bulk_mbit": client.get("bulk_mib", 0) * 8 * 1.048576 / seconds if seconds else None, "seconds": seconds,
               "worst_steady_p99_added_ms": max(added) if added else None, "median_steady_p50_added_ms": q.quantile(added50, 0.5) if added50 else None,
               "stack_cpu_us_per_kib": client.get("stack_cpu_us_per_kib"), "data_ahead_of_event_max": client.get("data_ahead_of_event_max"),
               "segments_per_send": q.ratio(client.get("segments_sent"), client.get("send_calls")), "loop_iterations": client.get("loop_iterations"),
               "receive_calls": client.get("receive_calls"), "why": client.get("failed", "")}
    summary.update(neck)
    drops(summary)
    return summary


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True, help="quic_bench")
    parser.add_argument("--alt", action="append", default=[], help="name=path of a quic_bench built on a patched picoquic")
    parser.add_argument("--reference", default="", help="rt_picoquic_select")
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--group", required=True, choices=tuple(GROUPS))
    parser.add_argument("--repeats", type=int, default=5)
    parser.add_argument("--rows", default="", help="comma-separated subset of the group's rows")
    parser.add_argument("--bulk-mib", type=int, default=0, help="overrides the group's bulk record (smoke runs)")
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    bench.BOTTLENECK["kind"] = "tbf"
    group = dict(GROUPS[args.group])
    if args.bulk_mib:
        group["bulk"] = args.bulk_mib
        group["second"] = min(group.get("second", 0), args.bulk_mib)
    binaries = {"main": args.binary}
    for item in args.alt:
        key, _, value = item.partition("=")
        binaries[key] = value
    names = [name for name in group["rows"] if ROWS[name].get("build", "main") in binaries]
    if args.reference and "hub" not in group:
        names.append(REFERENCE)
    if args.rows:
        names = [name for name in names if name in args.rows.split(",")]
    certs = bench.make_certs(out)
    model = bench.cpu_model()
    summaries: list[dict] = []
    try:
        for repeat in range(args.repeats):
            order = names[repeat % len(names):] + names[:repeat % len(names)]
            for name in order:
                bench.setup(bench.PROFILES[group["path"]], False, out)
                if name == REFERENCE:
                    summary = run_reference(args, certs, out, group, repeat)
                elif "hub" in group:
                    summary = run_hub(args, binaries, certs, out, group, name, repeat)
                else:
                    summary = run_ours(args, binaries, certs, out, group, name, repeat)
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

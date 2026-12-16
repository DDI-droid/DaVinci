#!/usr/bin/env python3
"""N1 settings audit, ninth wave: our receivers at many peers.
The receivers on one thread for all peers, as plain picoquic's; their progress messages paced to the ACK delay picoquic asks of a peer; the bottleneck's
backlog read over netlink every 5 ms; per repeat the stalled links, the ACK frames the sender heard, and the receivers' ACK settings and control writes."""

from __future__ import annotations

import argparse
import json
import pathlib
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import settings8 as w8  # noqa: E402  (its bench, cases and figures)

w5 = w8.w5
bench = w8.bench
D3, ECN, ours, raw = w8.D3, w8.ECN, w8.ours, w8.raw
ONE = ["--rx-thread", "one"]  # one thread runs every receiver stack, as plain picoquic's receiver runs every connection (rt_picoquic.c picoquic_packet_loop)
PACED = ["--progress", "paced"]  # progress waits min(rtt/4, 10 ms) after the last, the ACK delay picoquic asks of a peer (frames.c compute_ack_delay_max)
SOCKLOOP = w8.PASS10 + w8.PASSTIME
STALL_MS = 100.0
BACKLOG_US = 5000
HERE = pathlib.Path(__file__).resolve().parent
_OUT: list[pathlib.Path] = []


def many(peers: int, ecn: bool) -> dict:
    base = D3 + (ECN if ecn else [])
    return {"d3": ours(peers, base), "one": ours(peers, base, rx=ONE), "paced": ours(peers, base, rx=PACED), "one_paced": ours(peers, base, rx=ONE + PACED),
            "one_sockloop": ours(peers, base, tx=SOCKLOOP, rx=ONE), "one_paced_sockloop": ours(peers, base, tx=SOCKLOOP, rx=ONE + PACED), "raw": raw(peers)}


# One peer: the receiver is one stack on its own loop either way (quic_bench run_server), so only the stack's own candidates.
SINGLE = {"d3": ours(1, D3), "paced": ours(1, D3, rx=PACED), "sockloop": ours(1, D3, tx=SOCKLOOP), "paced_sockloop": ours(1, D3, tx=SOCKLOOP, rx=PACED),
          "raw": raw(1)}
GROUPS = {
    "w9_fifo32": {"path": "fast500_rtt50_s", "bulk": 256, "cap": 90, "cases": many(32, False)},
    "w9_fifo16": {"path": "fast500_rtt50_s", "bulk": 256, "cap": 90, "cases": many(16, False)},
    "w9_fqe32": {"path": "fast500_rtt50_fqce_s", "bulk": 256, "cap": 90, "cases": many(32, True)},
    "w9_fqe16": {"path": "fast500_rtt50_fqce_s", "bulk": 256, "cap": 90, "cases": many(16, True)},
    "w9_lanmax": {"path": "lanmax_rtt0.5", "bulk": 4096, "cap": 60, "cases": SINGLE},
    "w9_net50": {"path": "shaped50_rtt50_s", "bulk": 128, "cap": 90, "cases": SINGLE},
}


class FastSampler(w5.Sampler):
    """Cores every 100 ms as before; the bottleneck's backlog from backlog_nl.py every BACKLOG_US, inside the sender's namespace on the sender's cores."""

    def __init__(self) -> None:
        super().__init__()
        self.path = _OUT[0] / f"backlog-{time.monotonic_ns()}.csv"
        self.helper: subprocess.Popen[str] | None = None

    def loop(self) -> None:
        while not self.stop.is_set():
            self.cores.append((time.monotonic_ns(), self.read_cores()))
            self.stop.wait(0.1)

    def __enter__(self):
        self.helper = subprocess.Popen(bench.ns(bench.NS_CLIENT) + ["taskset", "-c", "0,1", sys.executable, "-I", str(HERE / "backlog_nl.py"), bench.IF_CLIENT,
                                                                    str(BACKLOG_US), str(self.path)], text=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        return super().__enter__()

    def __exit__(self, *exc) -> None:
        super().__exit__(*exc)
        if self.helper is not None:
            self.helper.terminate()
            try:
                _, err = self.helper.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                self.helper.kill()
                _, err = self.helper.communicate()
            if err.strip():
                print("backlog sampler: " + err.strip()[-2000:], flush=True)
        self.path.unlink(missing_ok=True)

    def read_backlog(self) -> None:
        try:
            lines = self.path.read_text(encoding="ascii").splitlines()
        except OSError:
            return
        rows = []
        for line in lines:
            parts = line.split(",")
            if len(parts) == 2 and parts[0].isdigit() and parts[1].isdigit():
                rows.append((int(parts[0]), int(parts[1])))
        self.backlog = rows

    def queue_between(self, start: int, end: int, rate_kbit: int) -> dict:
        self.read_backlog()
        out = super().queue_between(start, end, rate_kbit)
        values = sorted(value for t, value in self.backlog if start <= t <= end)
        if values:
            out["q_p999_ms_bulk"] = round(values[min(len(values) - 1, int(0.999 * len(values)))] * 8 / rate_kbit, 2)
            out["q_max_ms_bulk"] = round(values[-1] * 8 / rate_kbit, 2)
        return out


_events = w5.events


def events(rows: list[dict]) -> dict:
    out = _events(rows)
    added = sorted(round((row["steady_p99_us"] - row["baseline_p99_us"]) / 1000.0, 1) for row in rows)
    out["stalled_links"] = sum(1 for value in added if value > STALL_MS)
    out["ev_p99_links_ms"] = added
    return out


def log_rows(path: pathlib.Path, prefix: str) -> list[dict]:
    rows = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith(prefix):
            try:
                rows.append(json.loads(line[len(prefix) - 1:] if prefix.endswith("{") else line))
            except json.JSONDecodeError:
                pass
    return rows


def spread(values: list) -> list:
    values = sorted(values)
    return [values[0], values[len(values) // 2], values[-1]] if values else []


def receiver_figures(out: pathlib.Path, label: str, summary: dict) -> dict:
    """The receivers' ACK settings as picoquic holds them, their control writes, and the ACK frames of new packets the sender's congestion controller heard."""
    receivers: list[dict] = []
    for log in sorted(out.glob(f"{label}.server*.log")):
        receivers += [row for row in log_rows(log, '{"role":"server"') if row.get("role") == "server"]
        receivers += log_rows(log, "RECEIVER {")
    client = out / f"{label}.client.log"
    heard = 0
    if client.exists():
        heard = sum(row.get("acks", 0) for row in log_rows(client, "LINKPROBE {")) + sum(row.get("acks", 0) for row in log_rows(client, "RESULT {"))
    figures: dict = {"rx_ack_gap": spread([row["ack_gap"] for row in receivers if "ack_gap" in row]),
                     "rx_ack_delay_us": spread([row["ack_delay_us"] for row in receivers if "ack_delay_us" in row]),
                     "rx_ack_frequency_links": sum(1 for row in receivers if row.get("ack_frequency")), "rx_links_seen": len(receivers)}
    writes = sum(row.get("control_writes", 0) for row in receivers)
    if summary.get("stack") == "ours":
        figures["rx_control_writes"] = writes
        if summary.get("ack_packets"):
            figures["rx_control_per_packet"] = round(writes / summary["ack_packets"], 3)
    tx = summary.get("tx_packets") or summary.get("raw_packets")
    if heard:
        figures["acks_heard"] = heard
        if tx:
            figures["data_per_ack_heard"] = round(tx / heard, 3)
        if summary.get("ack_packets"):
            figures["acks_heard_per_rx_packet"] = round(heard / summary["ack_packets"], 3)
    return figures


_finish = w8.finish


def finish(summary: dict, out: pathlib.Path, label: str, group: dict, peers: int, window, series: pathlib.Path, repeat: int) -> dict:
    summary = _finish(summary, out, label, group, peers, window, series, repeat)
    summary.update(receiver_figures(out, label, summary))
    return summary


def main() -> int:
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--output", required=True)
    known, _ = parser.parse_known_args()
    _OUT.append(pathlib.Path(known.output).resolve())
    _OUT[0].mkdir(parents=True, exist_ok=True)
    w8.GROUPS.clear()
    w8.GROUPS.update(GROUPS)
    w5.Sampler = FastSampler
    w5.events = events
    w8.finish = finish
    return w8.main()


if __name__ == "__main__":
    sys.exit(main())

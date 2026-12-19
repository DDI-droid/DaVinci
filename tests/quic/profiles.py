#!/usr/bin/env python3
"""Runs the transport's in-process proofs with the server stack in one network namespace and the client in the other: plain and behind delay, loss, reordering and a token bucket."""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "bench" / "quic"))
import budgets  # noqa: E402
import perf  # noqa: E402
import run as bench  # noqa: E402

SCHED = "quic fit: sched"
OVERTAKE = "quic fit: overtake"
BATCHING = "quic fit: batching never waits"
STALLED = "quic fit: events and another channel pass a channel that has no peer credit"
SLOW_SOURCE = "quic fit: a source that reads slowly is counted and reported and the stack carries on"
GROWTH = "quic fit: a stream's credit grows with the path's bandwidth-delay product"
FLOOD = "quic fit: an event flood leaves the data its share of the link"
REFUSED = "quic reach: a peer with nothing on its port is reported refused at once, long before the handshake time"
FIRST_LOST = "quic reach: a first dial whose listener's first datagram is lost comes up within two handshake retransmits, with no error"
SLOW_HOOK = "quic reach: a key hook that is slow holds up neither the loop nor the other links, and its answer lets the dialer in on a later attempt"
PROOFS = (SCHED, OVERTAKE, "quic fit: reset in band", "quic fit: reset stream",
          "quic fit: an empty record goes on a stream of its own, not on the stream of the record before it", "quic fit: max streams",
          "quic fit: a latest-only value replaced in flight has its stream cancelled and only the newer one arrives", "quic fit: datagram",
          "quic fit: small latest-only values at 60 Hz pass a bulk record on the same link, and a replaced one is never sent", "quic fit: resume",
          "quic fit: socket", BATCHING, "quic fit: credit follows what the receiver takes",
          "quic fit: a stopped reader holds at most the link's credit budget whatever records_per_link is",
          "quic fit: a finished record's stream gives its credit back, so an idle channel holds none",
          "quic fit: progress goes at most once per picoquic acknowledgement delay: a quarter round trip, at most 10 ms, at least 1 ms", "quic fit: cubic is selectable and carries the same traffic", STALLED,
          "quic fit: a slow reader on six channels is held back and the connection stays up", "quic fit: the newest value of a latest-only key survives a lost datagram",
          "quic fit: a latest-only value that arrived is not lost when the connection ends before it was read",
          "quic fit: latest-only values the receiver has no room for are refused and arrive once it reads", SLOW_SOURCE,
          "quic fit: a source that fails again and again leaves no streams behind on either side", GROWTH, "quic fit: without segmentation offload the traffic is the same",
          "quic fit: a loop that times its waits through a timer descriptor carries the same traffic")
MEMORY = "quic fit: memory stays bounded while a record far larger than it streams through"
SYNC_SPEED = "sync speed: a change reaches the other side within one sender step and the network and one receiver step"
BIG_JOIN = "sync join: a machine joins a tree of 100k elements over a link that keeps dropping, with changes made meanwhile on both sides, and ends holding the main node's copy"
# Each pass shapes both directions alike: netem delays (and reorders), iptables drops, a token bucket sets a rate.
PASSES = (
    {"tag": "plain", "rtt_ms": 0, "netem": None, "tbf": None, "loss": 0.0, "tests": PROOFS + (MEMORY, REFUSED, FIRST_LOST, SLOW_HOOK, SYNC_SPEED),
     "timed": (SCHED, OVERTAKE, BATCHING, STALLED, SLOW_SOURCE, REFUSED, FIRST_LOST, SLOW_HOOK)},
    {"tag": "rtt20", "rtt_ms": 20, "netem": ["delay", "10ms"], "tbf": None, "loss": 0.0, "tests": PROOFS + (MEMORY, SYNC_SPEED),
     "timed": (SCHED, OVERTAKE, BATCHING, STALLED, SLOW_SOURCE, GROWTH)},
    {"tag": "lossy", "rtt_ms": 20, "netem": ["delay", "10ms", "slot", "1ms", "3ms"], "tbf": None, "loss": 1.0, "tests": PROOFS + (SYNC_SPEED, BIG_JOIN),
     "timed": (SCHED, OVERTAKE, BATCHING, STALLED, SLOW_SOURCE, GROWTH)},
    {"tag": "reorder", "rtt_ms": 20, "netem": ["delay", "10ms", "2ms", "distribution", "normal"], "tbf": None, "loss": 0.0, "tests": ("quic fit: datagram",), "timed": ()},
    {"tag": "squeezed", "rtt_ms": 0, "netem": None, "tbf": ["rate", "30mbit", "burst", "70000", "latency", "60ms"], "loss": 0.0,
     "tests": ("quic fit: a send buffer that fills stalls the sender until the device drains and no packet is lost for it", FLOOD, BIG_JOIN), "timed": (FLOOD,)},
    {"tag": "internet", "rtt_ms": 150, "netem": ["delay", "75ms"], "tbf": None, "loss": 0.0, "tests": (SYNC_SPEED,), "timed": ()},
)
TIMEOUT_S = 300


def shape(step: dict, out: pathlib.Path) -> None:
    """Builds the two namespaces and their veth pair, then gives each direction the pass's delay, rate and loss."""
    bench.setup(bench.PROFILES["plain"], False, out)
    for name, iface in ((bench.NS_CLIENT, bench.IF_CLIENT), (bench.NS_SERVER, bench.IF_SERVER)):
        commands = []
        if step["netem"] and step["tbf"]:
            commands.append(["tc", "qdisc", "add", "dev", iface, "root", "handle", "1:", "netem", "limit", "250000"] + step["netem"])
            commands.append(["tc", "qdisc", "add", "dev", iface, "parent", "1:1", "handle", "10:", "tbf"] + step["tbf"])
        elif step["netem"]:
            commands.append(["tc", "qdisc", "add", "dev", iface, "root", "netem", "limit", "250000"] + step["netem"])
        elif step["tbf"]:
            commands.append(["tc", "qdisc", "add", "dev", iface, "root", "tbf"] + step["tbf"])
        if step["loss"] > 0:
            commands.append(["iptables", "-I", "INPUT", "1", "-i", iface, "-p", "udp", "-m", "statistic", "--mode", "random", "--probability", f"{step['loss'] / 100:.6f}",
                             "-j", "DROP"])
        for command in commands:
            done = bench.sh(bench.ns(name) + command)
            if done.returncode != 0:
                raise RuntimeError("shaping failed: " + " ".join(command) + "\n" + done.stderr)


def filter_of(test: str) -> str:
    """doctest splits -tc on commas, so a comma in a name becomes a wildcard."""
    return test.replace(",", "*")


def run_one(binary: str, test: str, step: dict, log: pathlib.Path) -> tuple[bool, str]:
    environment = ["env", f"DV_QUIC_TAG={step['tag']}", f"DV_QUIC_RTT_MS={step['rtt_ms']}", f"DV_QUIC_SERVER_NETNS={bench.NS_SERVER}",
                   f"DV_QUIC_SERVER_HOST={bench.IP_SERVER}", f"DV_QUIC_CLIENT_HOST={bench.IP_CLIENT}"]
    command = bench.ns(bench.NS_CLIENT) + environment + ["taskset", "-c", "2,3", binary, f"-tc={filter_of(test)}"]
    process = subprocess.Popen(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
    try:
        output, _ = process.communicate(timeout=TIMEOUT_S)
    except subprocess.TimeoutExpired:
        bench.sh(["sudo", "pkill", "-9", "-f", pathlib.Path(binary).name])
        output, _ = process.communicate()
        output += "\nTIMEOUT\n"
    with log.open("a", encoding="utf-8") as handle:
        handle.write(f"== {test}\n{output}\n")
    for line in output.splitlines():
        if line.startswith(("FIT ", "REACH ", "SYNC ")):
            print(line, flush=True)
    passed = process.returncode == 0 and re.search(r"test cases:\s+0\s+\|", output) is None
    print(f"{'PASS' if passed else 'FAIL'} [{step['tag']}] {test}", flush=True)
    if not passed:
        print(output[-3000:], flush=True)
    return passed, output


def figures(output: str) -> dict[str, dict[str, str]]:
    """The key=value pairs of each FIT or REACH line, by the proof's short name."""
    found: dict[str, dict[str, str]] = {}
    for line in output.splitlines():
        match = re.match(r"^(?:FIT|REACH) (\S+) \[[^\]]*\] (.*)$", line)
        if match:
            found[match.group(1)] = dict(re.findall(r"(\w+)=(\S+)", match.group(2)))
    return found


def number(text: str | None) -> float | None:
    try:
        return float(text) if text is not None else None
    except ValueError:
        return None


def ratio(num: float | None, den: float | None) -> float | None:
    return num / den if num is not None and den else None


def trickle(line: dict) -> float | None:
    return next((number(value) for key, value in line.items() if key.startswith("trickle_") and key.endswith("_us") and key != "trickle_limit_us"), None)


# Each timed figure the table names: the proof's short name and how to read it from that proof's line.
METRICS = {
    "sched.share_error_max_pct": ("sched", lambda line: max(abs(float(part)) for part in line["share_error_pct"].split("/")) if "share_error_pct" in line else None),
    "sched.event_added_p99_us": ("sched", lambda line: number(line.get("event_added_p99_us"))),
    "overtake.late_timed": ("overtake", lambda line: number(line.get("late_timed"))),
    "batching.trickle_us": ("batching", trickle),
    "stalled.events_ms": ("stalled", lambda line: number(line.get("events_ms"))),
    "stalled.second_channel_ms": ("stalled", lambda line: number(line.get("second_channel_ms"))),
    "slow_source.send_p50_us": ("slow_source", lambda line: number(line.get("send_call_p50_us"))),
    "window_growth.over_fixed_window": ("window_growth", lambda line: ratio(number(line.get("goodput_mbit")), number(line.get("rate_a_fixed_window_would_allow_mbit")))),
    "event_flood.events": ("event_flood", lambda line: number(line.get("events"))),
    "event_flood.data_mbit": ("event_flood", lambda line: number(line.get("data_mbit"))),
    "reach.refused_ms": ("refused", lambda line: number(line.get("reported_after_ms"))),
    "reach.first_answer_lost_ms": ("first_answer_lost", lambda line: number(line.get("connect_ms"))),
    "reach.slow_hook_worst_ms": ("slow_hook", lambda line: number(line.get("worst_event_ms"))),
}


def correctness(binary: str, out: pathlib.Path) -> int:
    failures = 0
    for step in PASSES:
        shape(step, out)
        log = out / f"profile-{step['tag']}.log"
        for test in step["tests"]:
            passed, _ = run_one(binary, test, step, log)
            failures += 0 if passed else 1
    print(f"failures: {failures}", flush=True)
    return 0 if failures == 0 else 1


def performance(binary: str, out: pathlib.Path, arch: str, repeats: int) -> int:
    """The timed proofs, each pass's set rotated over the repeats, every figure the table names judged on its median."""
    seen: dict[str, dict[str, list]] = {}
    test_failures: list[str] = []
    for step in PASSES:
        if not step["timed"]:
            continue
        shape(step, out)
        log = out / f"timed-{step['tag']}.log"
        lines: dict[str, list[dict]] = {}
        for repeat in range(repeats):
            for test in perf.rotated(list(step["timed"]), repeat):
                passed, output = run_one(binary, test, step, log)
                if not passed:
                    test_failures.append(f"[{step['tag']}] {test} (repeat {repeat})")
                for name, line in figures(output).items():
                    lines.setdefault(name, []).append(line)
        seen[step["tag"]] = {metric: [read(line) for line in lines.get(name, [])] for metric, (name, read) in METRICS.items() if name in lines}
    verdicts = []
    for row in budgets.rows_for("fit"):
        values = [value for value in seen.get(row.scope, {}).get(row.metric, []) if value is not None]
        verdicts.append(budgets.judge(row, values or [None], arch))
    (out / f"fit-perf-{arch}.json").write_text(json.dumps({"arch": arch, "cpu_model": bench.cpu_model(), "figures": seen, "verdicts": verdicts}, indent=1), encoding="utf-8")
    report = f"## Timed proofs between the namespaces, {arch} ({bench.cpu_model()})\n\n" + perf.table(verdicts) + "\n"
    print(report, flush=True)
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as handle:
            handle.write(report + "\n")
    if test_failures:
        print("proofs whose correctness checks failed in these runs (the correctness tier gates them): " + "; ".join(test_failures), flush=True)
    failed = [verdict["id"] for verdict in verdicts if verdict["tier"] == "performance" and not verdict["holds"]]
    print(f"timed gates: {sum(1 for v in verdicts if v['tier'] == 'performance') - len(failed)} hold" + (f"; failing: {', '.join(failed)}" if failed else ""), flush=True)
    return 1 if failed else 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--binary", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--arch", default="x64")
    parser.add_argument("--tier", default="correctness", choices=("correctness", "performance"))
    parser.add_argument("--repeats", type=int, default=5)
    args = parser.parse_args()
    out = pathlib.Path(args.output)
    out.mkdir(parents=True, exist_ok=True)
    binary = str(pathlib.Path(args.binary).resolve())
    try:
        return correctness(binary, out) if args.tier == "correctness" else performance(binary, out, args.arch, args.repeats)
    finally:
        bench.teardown()


if __name__ == "__main__":
    sys.exit(main())

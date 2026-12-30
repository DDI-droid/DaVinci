#!/usr/bin/env python3
"""The QUIC transport's budgets: every bound the gates use, with its derivation, its tier, what it was before step 1 of the N1 rebuild, and what the rebuild changed."""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys
from dataclasses import dataclass, field

ROOT = pathlib.Path(__file__).resolve().parents[2]
TEST_FILES = ("tests/quic/fit_test.cpp", "tests/quic/reach_test.cpp")

# Tiers: correctness on every push, performance on ready heads (median of the repeats), tracked never fails.
TIERS = ("correctness", "performance", "tracked")

# How the repeats of one gate are combined: one run, the median, every repeat, ours against plain picoquic by ranges, or against the recorded commit.
AGGREGATES = ("single", "median", "every", "tracked", "ranges", "baseline")

F = 1.25  # the in-flight cap's factor, removed by D3; kept only to show the old bounds
ACK_SLACK_MS = 3.0
JITTER_MS = {10: 1, 50: 2, 150: 5}
SHAPED = {"shaped50_rtt10": 10, "shaped50_rtt50": 50, "shaped50_rtt150": 150}
# The perf gate's normal-use links (brief step 6): an iPad on Wi-Fi, nodes on a wired LAN, a far node over the internet; the bulk is split among the peers.
GATE_CASES = {
    "wifi": {"path": "wifi100_rtt10_s", "peers": 1, "bulk_mib": 512, "cap_s": 90},
    "lan1g": {"path": "lan1g_rtt0.5_s", "peers": 1, "bulk_mib": 1024, "cap_s": 60},
    "lan1g_8peers": {"path": "lan1g_rtt0.5_s", "peers": 8, "bulk_mib": 1024, "cap_s": 60},
    "net50": {"path": "shaped50_rtt50_s", "peers": 1, "bulk_mib": 128, "cap_s": 90},
    "far200": {"path": "fast200_rtt150_s", "peers": 1, "bulk_mib": 1024, "cap_s": 120},
}
# Rounds a side in the perf gate: two equal stacks then fail one check 1 time in 3,432 (user, 2026-12-17).
GATE_ROUNDS = 7
GATE_TOLERANCE_REASON = ("our layer does real work per record that the plain test program skips; a gap this size cannot be felt (user, 2026-12-17)")
# D4: how far our CPU cost may rise over the recorded commit's, and where that commit is named.
CPU_MARGIN = 0.10
CPU_BASELINES = ROOT / "bench" / "quic" / "cpu_baselines.json"
CPU_BOUND = "the recorded commit on the same machine + 10%"
# Rounds the CPU comparison takes after GATE_ROUNDS, where one round varies by 6% or more on some machines: 7 rounds called equal builds 10% apart about 1 time in 65.
EXTRA_CPU_ROUNDS = {"wifi": 8, "lan1g": 16, "lan1g_8peers": 16, "shaped50_rtt150": 8}
D4_RULE = ("D4 (2026-12-18): no regression per CPU model, at most 10%, a limit only the user changes. The coordinator's way of measuring it (2026-12-27): the commit "
           "bench/quic/cpu_baselines.json names is built in the same job and takes turns with this one on the same machine. So every CPU model is judged, a slow "
           "drift over many changes counts, and no figure from another machine is needed: ten runs of one head differed by 14.5% between machines of one model. "
           "Only the coordinator moves the named commit, and only when it no longer builds or when a change made a check cheaper. That pull request shows for every "
           "check main against the old commit, from a run made before the move, and the total since 5b958cc6; a total above +10% needs the user's yes.")
ARRIVAL = ("from raising it to the receiving network thread having it, where plain picoquic's program takes its time as well; the added delay alone also reads as "
           "worse when only plain picoquic's idle link got slower (NET-GAP, 2026-12-28)")
# Each check, and how far ours may trail plain picoquic on it: milliseconds on a delay, a fraction of plain picoquic's goodput.
GATE_METRICS = (("event_p50_added_ms", "<=", "the links' median event p50 over each link's own baseline", {"tolerance_ms": 0.1}),
                ("event_idle_p50_ms", "<=", f"the links' median event p50 before the bulk, {ARRIVAL}", {"tolerance_ms": 0.1}),
                ("event_loaded_p50_ms", "<=", f"the links' median event p50 in the steady part of the bulk, {ARRIVAL}", {"tolerance_ms": 0.1}),
                ("steady_p99_ms", "<=", "the worst link's absolute event p99 in the steady part of the bulk", {"tolerance_ms": 0.1}),
                ("goodput_mbit", ">=", "every link's bulk bytes over the span from the first byte to the last", {"tolerance_fraction": 0.01}))
# At a full 1 Gbit/s this one is printed only.
LOADED_DELAY = "event_loaded_p50_ms"
PRINTED_ONLY = ("Printed only: at a full 1 Gbit/s it came within 0.03 ms of failing with one peer and 0.05 ms with 8, and main may not fail by chance; the idle and the "
                "added delay, which make it up, are judged (NET-GAP, 2026-12-30).")
EQUAL_STACKS = "Two equal stacks fail it at most 1 time in 3,432; a step back smaller than the spread of the rounds can pass."
# The judged checks that chance can fail, and the text beside them.
BY_CHANCE = {"lan1g": ("event_p50_added_ms", "steady_p99_ms", "goodput_mbit"), "lan1g_8peers": ("event_p50_added_ms", "steady_p99_ms")}
CAN_FAIL = ("At a full 1 Gbit/s this can fail without a change, most of all on a Neoverse-N2, where ours with one peer pauses for up to 200 ms in most rounds (#76). "
            "If the recorded commit is as far behind, ours didn't get slower.")


@dataclass(frozen=True)
class Budget:
    id: str
    tier: str
    runner: str  # test (a CHECK in tests/quic), fit (tests/quic/profiles.py), bench (bench/quic/run.py), perf (bench/quic/perf.py), printed (no gate)
    scope: str  # the bench row, profile pass or test the bound applies to
    metric: str  # the figure the runner measures under that scope
    op: str
    bound: float | dict | str
    derivation: str
    aggregate: str = "single"
    was: str = ""  # empty when step 1 left the budget as it was
    check: str = ""  # for a test row: the CHECK text, on a line marked "// budget <id>"
    file: str = ""
    extra: dict = field(default_factory=dict, compare=False)


def shaped_p99(rtt: int) -> float:
    return round((F - 1) * rtt + ACK_SLACK_MS + 1.5 * JITTER_MS[rtt], 2)


ROWS: list[Budget] = []


def add(*args, **kwargs) -> None:
    ROWS.append(Budget(*args, **kwargs))


# Correctness: structural checks inside the transport's own proofs, on every push, plain and behind each profile in the two namespaces.
FIT = "tests/quic/fit_test.cpp"
REACH = "tests/quic/reach_test.cpp"
add("fit.sched.events_lost", "correctness", "test", "quic fit: sched", "events sent less events delivered", "<=", 5,
    "Events go every 5 ms until the bulk is in and are read after a 400 ms wait; only the last sends racing the end of the run may be missing. Unchanged.",
    check="CHECK(delivered + 5 >= static_cast<std::size_t>(events_sent));", file=FIT)
add("fit.overtake.late_by_progress", "correctness", "test", "quic fit: overtake", "events sent before nine tenths of the record arrived, delivered after it", "==", 0,
    "Ordering, not time: an event waits behind at most one packet of data, so one sent while 51 MiB of the 512 MiB record remain (three times the 16 MiB the "
    "receiver's credit budget lets be in flight) must arrive before the record completes.",
    was="no event delivered after the record whose send was over max(50 ms, 4 x event p99) before its end, a wall-clock margin on loopback", check="CHECK(late == 0);",
    file=FIT)
add("fit.overtake.data_ahead", "correctness", "test", "quic fit: overtake", "data the transport took while an event waited, bytes", "<=", 1500,
    "One packet: the event waits at most for the packet being built (TASKS, review S6). Unchanged.", check="CHECK(sender->data_ahead_of_event_max_bytes <= 1500);",
    file=FIT)
SMALL_VALUES = "quic fit: small latest-only values at 60 Hz pass a bulk record on the same link, and a replaced one is never sent"
add("fit.small_values.data_ahead", "correctness", "test", SMALL_VALUES, "channel stream data the transport took while a staged value waited, bytes", "<=", 1500,
    "One packet: values go at datagram priority 7, above the records' streams at 8, and picoquic fills each packet from the highest priority that has something "
    "ready, so a staged value goes in the next packet; only the rest of the packet being built can go first, under the 1,500-byte MTU. As for events "
    "(fit.overtake.data_ahead). New (N1 review F2).", check="CHECK(sender->data_ahead_of_datagram_max_bytes <= 1500);", file=FIT)
add("fit.small_values.sent_after_replaced", "correctness", "test", SMALL_VALUES, "values handed up that were sent after a newer value replaced them", "==", 0,
    "Ordering, not time: the transport sends a link's values in the order they were staged and the receiver hands up only newer ones, so the k-th value handed "
    "up was at least the k-th datagram sent; k above the sender's datagram count read just after its successor was accepted means it went out replaced. Loss only "
    "hides a case, never makes one. New (N1 review F2).", check="CHECK(stale == 0);", file=FIT)
add("fit.small_values.handed_up", "correctness", "test", SMALL_VALUES, "values handed up out of 120 sent one per 16.7 ms", ">=", "90%",
    "Each value goes in the packet after it is staged, long before the next one 16.7 ms later replaces it, so only lost datagrams are missing; the lossy pass "
    "drops 1% of packets and 90% allows ten times that. Behind bulk at the old datagram priority 9 none would go while the bulk had credit. New (N1 review F2).",
    check="CHECK(handed * 10 >= kValues * 9);", file=FIT)
add("fit.resume.resent", "correctness", "test", "quic fit: resume", "bytes sent after the forced break", "<=", "1.1 x remaining + 8 MiB",
    "A resume resends only what the receiver had not handed up: the remaining bytes plus up to the 8 MiB the link may have had in flight or staged, and 10% for "
    "retransmission. Unchanged.", check="CHECK(resent <= (total - at_kill) * 11 / 10 + 8 * kMiB);", file=FIT)
add("fit.batching.packets_per_event", "correctness", "test", "quic fit: batching never waits", "packets per event in a 2,000-event burst", "<", 0.15,
    "Fifteen 64-byte events fill one 1,100-byte unit, so a batching sender sends one packet per 15 events (0.07); 0.15 allows half of the packets to leave "
    "part-full. Unchanged.", check="CHECK(packets_per_event < 0.15);", file=FIT)
add("fit.credit.receiver_holds", "correctness", "test", "quic fit: credit follows what the receiver takes", "bytes the receiver holds with its reader stopped",
    "<=", "10 MiB", "With the reader stopped no credit is raised, so the receiver holds at most the stream's first window (at most 1 MiB) and the connection's "
    "sliding window; 10 MiB is the ceiling. Unchanged.", check="CHECK(receiver->inbound_bytes <= 10 * kMiB);", file=FIT)
add("fit.credit.sender_sent", "correctness", "test", "quic fit: credit follows what the receiver takes", "bytes the sender sent with the reader stopped", "<=",
    "20 MiB", "What the receiver holds plus what may be lost and resent; twice the receiver's ceiling. Unchanged.",
    check="CHECK(sender->bytes_sent <= 20 * kMiB);", file=FIT)
add("fit.stopped_reader.held", "correctness", "test", "quic fit: a stopped reader holds at most the link's credit budget whatever records_per_link is",
    "bytes the receiver holds when 256 records of 250 KiB, or of 62 KiB, wait for a reader stopped from the start", "<=", "chunk_bytes_per_link / 2 (16 MiB)",
    "With the reader stopped from the start no stream is given credit past its first window, and the sender holds at most records_per_link records, each on a "
    "stream of its own; the first window is at most chunk_bytes_per_link / 2 / records_per_link, so their sum is at most the budget. Before the fix the first "
    "window was the budget over four per channel slot (256 KiB here), and 256 records of 250 KiB held 62.5 MiB. New (N1 review F4).",
    check="CHECK(peak <= budget);", file=FIT)
add("fit.memory.peak_growth", "correctness", "test", "quic fit: memory stays bounded while a record far larger than it streams through",
    "resident growth while a 512 MiB record streams", "<", "192 MiB (1 GiB under a sanitizer)",
    "Both stacks' rings (32 MiB each) and their staging, far under the 512 MiB record that would show if it were buffered whole. Unchanged.",
    check="CHECK(peak - start < kLimitKiB);", file=FIT)
add("fit.slow_reader.peak_held", "correctness", "test", "quic fit: a slow reader on six channels is held back and the connection stays up",
    "bytes the receiver held at the peak", "<=", "the ring (32 MiB)", "Credit follows consumption, so the receiver can never hold more than its ring. Unchanged.",
    check="CHECK(peak <= limits().data.chunk_bytes_per_link);", file=FIT)
add("fit.datagram_refusal.held", "correctness", "test", "quic fit: latest-only values the receiver has no room for are refused and arrive once it reads",
    "bytes held when refusals start", "<=", "32 KiB + 64 x 1,128 B", "Datagrams are refused past a quarter of the 128 KiB ring; the 64 values (1,128 bytes "
    "with headers) already in flight may still land. Unchanged.", check="CHECK(held->inbound_bytes <= 128 * kKiB / 4 + 64 * 1128);", file=FIT)
add("fit.stalled_send.would_block", "correctness", "test", "quic fit: a send buffer that fills stalls the sender until the device drains and no packet is lost for it",
    "sends that found the socket full", "<", 60000, "The loop waits at least a millisecond after a full socket, so an 8 MiB record at 30 Mbit/s (2.2 s) "
    "cannot see more than a few thousand; 60,000 would mean a busy loop. Unchanged.", check="CHECK(totals.send_would_block < 60000);", file=FIT)
add("fit.stream_churn.sender_open", "correctness", "test", "quic fit: a source that fails again and again leaves no streams behind on either side",
    "streams the sender keeps open after 60 failures", "<=", 6, "The control stream, the events stream and the stream of each record in progress; a leak would "
    "show 60. Unchanged.", check="CHECK(sender->tx_streams_open <= 6);", file=FIT)
add("fit.stream_churn.receiver_open", "correctness", "test", "quic fit: a source that fails again and again leaves no streams behind on either side",
    "streams the receiver keeps open after 60 failures", "<=", 6, "As on the sender. Unchanged.", check="CHECK(receiver->rx_streams_open <= 6);", file=FIT)
add("fit.streams.memory_growth", "correctness", "test", "quic fit: 65,536 records wait on streams of their own for a reader that has stopped, and memory stays bounded",
    "resident growth with 65,536 records' streams held for a stopped reader", "<", "256 MiB",
    "New with a stream per record (D1): each held stream keeps its state and bytes, about 1.5 KiB for a 64-byte record on both sides together; 256 MiB is "
    "twice that for 65,536 streams, far under what one stream's credit per stream (256 KiB) would be.", check="CHECK(peak - start < 256 * 1024);", file=FIT)
add("fit.progress.paced", "correctness", "test",
    "quic fit: progress goes at most once per picoquic acknowledgement delay: a quarter round trip, at most 10 ms, at least 1 ms",
    "progress messages while 2,000 records arrive four a millisecond", "<=", "span / (0.8 x max(min(RTT / 4, 10 ms), 1 ms)) + 2",
    "User decision 2026-12-17: progress follows picoquic's own acknowledgement timing, the only rule. picoquic times acknowledgements at RTT / 4, at most 10 ms "
    "and at least the min_ack_delay a connection announces, 1 ms by default (frames.c picoquic_compute_ack_delay_max). The path's round trip is at least the "
    "profile's delay, so the spacing is at least that; 0.8 of it and 2 messages spare the first message and the resume. Records arrive every 0.25 ms and the "
    "reader takes about every 0.1 ms, so on a short path the 1 ms floor binds: progress per read, or without the floor, would send about one per record, 2,000 "
    "against a bound near 650. New; the floor added after quic-perf 50115141228 showed progress every 0.13 ms on the LAN, and the proof's reader made faster "
    "after quic 50121307159, where its 1 ms polling sent one record a millisecond and the proof could not have failed without the floor.", check="CHECK(messages <= paced_bound);", file=FIT)
add("reach.slow_hook.arrived_while_slept", "correctness", "test",
    "quic reach: a key hook that is slow holds up neither the loop nor the other links, and its answer lets the dialer in on a later attempt",
    "events delivered on the first link while the hook slept 400 ms", ">=", 10,
    "Ordering, not time: one event goes every 5 ms, about 80 during the hook's 400 ms; a loop held by the hook could deliver none until it returned. Ten leaves "
    "room for a runner eight times slower (the sanitizers).", was="the other link's worst event under 100 ms (1,000 ms under a sanitizer), on loopback; the time "
    "is now a performance gate (reach.slow_hook.worst_event_ms)", check="CHECK(arrived_while_hook_slept >= 10);", file=REACH)
add("reach.hub.late_by_progress", "correctness", "test", "quic reach: one stack sends bulk on eight links at once, and events stay first on every one",
    "events sent before a link had half its 16 MiB, delivered after its bulk", "==", 0,
    "Ordering, not time: an event waits behind at most one packet, so one sent while 8 MiB remain must arrive before the bulk completes.",
    was="no event delivered after the bulk whose send was over 50 ms (500 ms under a sanitizer) before its end, on loopback", check="CHECK(late == 0);", file=REACH)
add("reach.hub.data_ahead", "correctness", "test", "quic reach: one stack sends bulk on eight links at once, and events stay first on every one",
    "data any link took while an event waited, bytes", "<=", 1500, "One packet, as for one link. Unchanged.", check="CHECK(most_data_ahead <= 1500);", file=REACH)

# Correctness rows of the bench, between the two namespaces, on every push.
for metric, op, bound, derivation in (
        ("records_twice", "<=", 0, "Exactly once across a resume (S6). Unchanged."),
        ("records_done", ">=", 12, "Every record of the run is delivered after the forced break. Unchanged."),
        ("corrupt", "<=", 0, "No byte breaks the pattern. Unchanged."),
        ("resumes_applied", ">=", 1, "The sender applied the receiver's Resume instead of starting over. Unchanged.")):
    add(f"bench.resume.{metric}", "correctness", "bench", "resume", metric, op, bound, derivation)
add("bench.batching.burst_packets_per_event", "correctness", "bench", "batching", "burst_packets_per_event", "<=", 0.12,
    "Fifteen 64-byte events fill a unit, so a batching sender needs 0.07 packets per event; 0.12 allows the acknowledgements' packets. Unchanged.")
add("bench.batching.trickle_packets_per_event", "correctness", "bench", "batching", "trickle_packets_per_event", "<=", 2.6,
    "An event trickled alone at 20 a second takes its own packet and the acknowledgement's, about two; 2.6 allows the odd probe. Unchanged.")
add("bench.unreachable.ups", "correctness", "bench", "unreachable", "ups", "<=", 0, "No connection can come up through a network that drops every packet. Unchanged.")
add("bench.unreachable.error_is_unreachable", "correctness", "bench", "unreachable", "error_is_unreachable", ">=", 1,
    "The error reported is Unreachable (6), the kind the contract names. Unchanged.")

# Performance: the shaped rows behind the 50 Mbit/s token bucket, our stack, the recorded commit's and raw picoquic in the same job.
for path, rtt in SHAPED.items():
    jitter = JITTER_MS[rtt]
    add(f"perf.{path}.cpu_ratio", "performance", "perf", path, "cpu_ratio", "<=", CPU_BOUND,
        f"The sending network thread's CPU per KiB on a 256 MiB transfer over the recorded commit's, as the ratio of the medians of "
        f"{GATE_ROUNDS + EXTRA_CPU_ROUNDS.get(path, 0)} rounds. " + D4_RULE,
        aggregate="baseline", was="absolute: thread at most 16.0 / 16.4 us/KiB (x64) and 3.8 (arm64) at 50 / 150 ms, 17 at 10 ms, from R11c's harness on other "
        "machines; now tracked (bench.<row>.stack_cpu_us_per_kib)")
    moved = "Its bound held only while the in-flight cap kept the queue at (F - 1) x RTT; D3 removed the cap, so the relative gate (perf.gate.*) now judges event delay against plain picoquic. Recorded here, never failing."
    add(f"bench.{path}.steady_p50_added_ms", "tracked", "perf", path, "steady_p50_added_ms", "<=", 1.5 * jitter, moved, aggregate="tracked",
        was=f"at most {1.5 * jitter:g} ms in one run on every push; now the median of {GATE_ROUNDS} on ready heads" if rtt != 10 else f"gate, at most {1.5 * jitter:g} ms, every push")
    add(f"bench.{path}.steady_p99_added_ms", "tracked", "perf", path, "steady_p99_added_ms", "<=", shaped_p99(rtt), moved, aggregate="tracked",
        was=f"at most {shaped_p99(rtt):g} ms in one run on every push; now the median of {GATE_ROUNDS} on ready heads")
    add(f"bench.{path}.first_p99_added_ms", "tracked", "perf", path, "first_p99_added_ms", "<=", {10: 12, 50: 30, 150: 60}[rtt], moved, aggregate="tracked",
        was=f"at most {({10: 12, 50: 30, 150: 60})[rtt]} ms in one run on every push; now the median of {GATE_ROUNDS} on ready heads")
    add(f"perf.{path}.bulk_mbit", "performance", "perf", path, "bulk_mbit", ">=", 40,
        "80% of the 50 Mbit/s bottleneck: headers take about 5% of a 1,252-byte frame, ProbeRTT about 2% (200 ms in 10 s) and ProbeBW's drain about 3%; the rest "
        "covers the start-up ramp inside the 256 MiB transfer.", aggregate="median", was=f"at least 40 in one run on every push; now the median of {GATE_ROUNDS} on ready heads")
    for metric, op, bound, derivation in (
            ("connect_errors", "<=", 0, f"A connection that failed before the first one held is a failure. Unchanged, now in every one of the {GATE_ROUNDS} repeats."),
            ("data_ahead_bytes", "<=", 1500, f"One packet (TASKS, review S6). Unchanged, now in every one of the {GATE_ROUNDS} repeats."),
            ("corrupt", "<=", 0, f"No byte breaks the pattern. Unchanged, now in every one of the {GATE_ROUNDS} repeats.")):
        add(f"perf.{path}.{metric}", "performance", "perf", path, metric, op, bound, derivation, aggregate="every")
    add(f"bench.{path}.second_p99_added_ms", "tracked", "bench", path, "second_p99_added_ms", "<=", {10: 12, 50: 30, 150: 60}[rtt],
        "The second burst's 99th of one run (N1-stepback section 5: noise); it starts from what the first measured, a cap behaviour that D3 removes.",
        aggregate="tracked", was=f"gate, at most {({10: 12, 50: 30, 150: 60})[rtt]} ms, every push")
    add(f"bench.{path}.client_cpu_us_per_kib", "tracked", "bench", path, "client_cpu_us_per_kib", "<=", 17.0,
        "Absolute CPU is a figure of the runner's CPU model: recorded per model, never failing (D4).", aggregate="tracked", was="gate, at most 17 us/KiB, every push")
    add(f"bench.{path}.stack_cpu_us_per_kib", "tracked", "bench", path, "stack_cpu_us_per_kib", "<=",
        {10: {"x64": 17.0, "arm64": 17.0}, 50: {"x64": 16.0, "arm64": 3.8}, 150: {"x64": 16.4, "arm64": 3.8}}[rtt],
        "Absolute CPU is a figure of the runner's CPU model: recorded per model, never failing; the gate is the ratio to the recorded commit on the same machine (perf.<row>.cpu_ratio, D4).",
        aggregate="tracked", was="gate every push")

# Performance: the bench's other rows, five repeats on ready heads, until rebuild step 6 settles the open items they carry.
for metric, op, bound, aggregate, derivation in (
        ("resume_ms", "<=", 600, "median", "From the forced break to a quarter MiB of the new connection's bulk at 50 ms: the redial's handshake (2 RTT), the Resume "
         "round trip and BBR's first rounds, about 300 ms; 600 ms is the ceiling. Unchanged in value; bytes the old connection handed up after the break call "
         "no longer count, which made the time bimodal."),):
    add(f"perf.resume.{metric}", "performance", "perf", "resume", metric, op, bound, derivation, aggregate=aggregate,
        was="at most 600 ms in one run on every push; now the median of 5 on ready heads")
add("perf.unreachable.error_after_ms", "performance", "perf", "unreachable", "error_after_ms", "<=", 4500,
    "The 3,000 ms handshake timer plus 1,500 ms for the report to reach the upper stack. Unchanged in value.", aggregate="median",
    was="at most 4,500 ms in one run on every push; now the median of 5 on ready heads")
for metric, op, bound, aggregate, derivation in (
        ("connections", "<=", 1, "every", "The path moves inside the connection (RFC 9000 section 9), so the client never makes a second one."),
        ("downs", "<=", 0, "every", "The link never goes down for a move."),
        ("network_changes", ">=", 1, "every", "The client moved its connection by itself, from netlink's report."),
        ("moved_ms", "<=", 1500, "median", "Netlink reports the address change at once; the move needs one PATH_CHALLENGE round trip (10 ms) and picoquic's path "
         "validation; 1,500 ms is the ceiling."),
        ("local_new", ">=", 1, "every", "The client's path is on the new address."),
        ("server_new", ">=", 1, "every", "The server sees the client on the new address (open: rebuild step 6, the wildcard socket's port reuse)."),
        ("bulk_done", ">=", 1, "every", "The transfer finished across the move."),
        ("corrupt", "<=", 0, "every", "No byte breaks the pattern.")):
    add(f"perf.migrate.{metric}", "performance", "perf", "migrate", metric, op, bound, derivation + " Unchanged in value.", aggregate=aggregate,
        was="one run on every push; now ready heads, " + ("the median of 5" if aggregate == "median" else "every one of 5 repeats"))
for row in ("handshakes_rtt10_loss1", "handshakes_rtt50_loss1"):
    for metric, derivation in (("never_up", "No connection stays down under 1% loss: the handshake retransmits (open: S9, rebuild step 6)."),
                               ("errored_first", "No first attempt fails under 1% loss (open: S9, rebuild step 6).")):
        add(f"perf.{row}.{metric}", "performance", "perf", row, metric, "<=", 0, derivation + " Unchanged in value.", aggregate="every",
            was="one run on every push; now every one of 5 repeats on ready heads")
    add(f"bench.{row}.p99_ms", "tracked", "bench", row, "p99_ms", "<=", {"handshakes_rtt10_loss1": 1500, "handshakes_rtt50_loss1": 2500}[row],
        "The handshake 99th percentile (N1-stepback section 5: noise, one run).", aggregate="tracked", was="gate every push")

# Performance: the in-process proofs' timing, run five times in the two namespaces, median against the bound.
TIMED_PASSES = ("plain", "rtt20", "lossy")
for name in ("plain", "rtt20"):
    add(f"fit.{name}.sched.share_error_max_pct", "performance", "fit", name, "sched.share_error_max_pct", "<=", 15,
        "Bytes split by the weights 1 : 2 : 4 at the snapshot, within 15% of each share: the scheduler's quantum (one unit) is far below the 7 MiB snapshot. Unchanged "
        "in value; rebuild step 3 makes it structural.", aggregate="median", was="every channel within 15% in one run on every push (loopback)")
add("fit.lossy.sched.share_error_max_pct", "tracked", "fit", "lossy", "sched.share_error_max_pct", "<=", 15,
    "Under loss a stream's credit is held by bytes behind a hole, so the shares measure picoquic's recovery, not the scheduler (N1-stepback section 5: wrong "
    "premise). Tracked until rebuild step 3.", aggregate="tracked", was="gate, every push (loopback)")
for name in TIMED_PASSES:
    add(f"fit.{name}.sched.event_added_p99_us", "performance", "fit", name, "sched.event_added_p99_us", "<", 100000,
        "Carried, not yet derived: the ceiling for events behind three bulk channels on an unshaped path, catching an event held for a whole loss recovery. Unchanged "
        "in value.", aggregate="median", was="one run on every push (loopback)")
    add(f"fit.{name}.overtake.late_timed", "performance", "fit", name, "overtake.late_timed", "<=", 0,
        "No event sent over max(50 ms, 4 x its p99) before the record's end arrives after it. Unchanged in value; the correctness tier checks the same by progress.",
        aggregate="median", was="one run on every push (loopback)")
    rtt = 0 if name == "plain" else 20
    limit = rtt * 500 + (6000 if name == "lossy" else 3000)
    add(f"fit.{name}.batching.trickle_us", "performance", "fit", name, "batching.trickle_us", "<", limit,
        f"A trickled event waits for no batch: one-way delay ({rtt / 2:g} ms) plus 3 ms for the loop and the reader (6 ms and the median under loss). Unchanged "
        f"in value.", aggregate="median", was="one run on every push (loopback)")
    stall = rtt / 2 + (rtt + 10 if name == "lossy" else 10)
    for metric in ("stalled.events_ms", "stalled.second_channel_ms"):
        add(f"fit.{name}.{metric}", "performance", "fit", name, metric, "<=", stall,
            f"Events and another channel pass a channel with no peer credit in one-way delay ({rtt / 2:g} ms) plus 10 ms of loop and pacing (a round trip more "
            f"under loss for one retransmission). Unchanged in value.", aggregate="median", was="one run on every push (loopback; ten times under a sanitizer)")
    add(f"fit.{name}.slow_source.send_p50_us", "performance", "fit", name, "slow_source.send_p50_us", "<", 500,
        "send() must not wait for a source that takes 3 ms a read: its median under a sixth of that. Unchanged in value.", aggregate="median",
        was="one run on every push (loopback; ten times under a sanitizer)")
for name in ("rtt20", "lossy"):
    add(f"fit.{name}.window_growth.over_fixed_window", "performance", "fit", name, "window_growth.over_fixed_window", ">", 1.5 if name == "lossy" else 3.0,
        "Credit autotuning doubles a stream's window while the reader keeps up, so a 64 MiB record runs at several times the first window over the round trip "
        "(half that under loss). Unchanged in value.", aggregate="median", was="one run on every push (loopback)")
add("fit.squeezed.event_flood.events", "performance", "fit", "squeezed", "event_flood.events", ">", 10000,
    "The flood offers 2.5 million events in 3 s; the 30 Mbit/s device carries 50,000 a second of 64-byte events, so over 10,000 arrive unless the sender stalls. "
    "Unchanged in value.", aggregate="median", was="one run on every push (loopback)")
add("fit.squeezed.event_flood.data_mbit", "performance", "fit", "squeezed", "event_flood.data_mbit", ">=", 10,
    "With at most four events per data unit while data waits, data keeps about a third of the 30 Mbit/s device. Unchanged in value.", aggregate="median",
    was="one run on every push (loopback)")
add("fit.plain.reach.refused_ms", "performance", "fit", "plain", "reach.refused_ms", "<", 2000,
    "A refused port answers with ICMP in one round trip; 2,000 ms is a tenth of the 20 s handshake time, so it was not the timer. Unchanged in value.",
    aggregate="median", was="one run on every push (loopback)")
add("fit.plain.reach.first_answer_lost_ms", "performance", "fit", "plain", "reach.first_answer_lost_ms", "<", 750,
    "Two handshake retransmit timers of 250 ms (Initial and Handshake each resent on its own) plus 250 ms for the round trips and the key thread (user decision). "
    "Unchanged in value.", aggregate="median", was="one run on every push (loopback; ten times under a sanitizer)")
add("fit.plain.reach.slow_hook_worst_ms", "performance", "fit", "plain", "reach.slow_hook_worst_ms", "<", 100,
    "An event held by the 400 ms hook would wait 400 ms; under a quarter of it means the loop went on. Unchanged in value; the correctness tier checks the same "
    "by ordering (reach.slow_hook.arrived_while_slept).", aggregate="median", was="one run on every push (loopback; ten times under a sanitizer)")
add("printed.reach.hub.worst_p99", "tracked", "printed", "quic reach: one stack sends bulk on eight links at once, and events stay first on every one",
    "worst link's event p99, us", "<", 50000, "The eight-link worst 99th (N1-stepback section 5: design open, D2); the bench's hub row tracks it between "
    "namespaces.", aggregate="tracked", was="gate every push (loopback; ten times under a sanitizer)")

# Tracked: the full matrix, nightly and on ready heads, the old bounds kept beside each figure.
UNSHAPED = {"rtt10_loss0": (15, 40, 2000), "rtt10_loss1": (10, 60, 1500), "rtt50_loss0": (10, 70, 1400), "rtt50_loss1": (10, 200, 450),
            "rtt150_loss0": (10, 60, 650), "rtt150_loss1": (15, 500, 400)}
WHY_UNSHAPED = ("Unshaped paths are bound by the receiver's CPU, not by a network bottleneck, so neither the events' delay nor the rate has a physical bound; they "
                "are figures of the machine, tracked per CPU model (N1-stepback section 5: unshaped tails are noise).")
for row, (p50, p99, mbit) in UNSHAPED.items():
    tail = "steady_p99_abs_ms" if row.endswith("loss1") else "steady_p99_added_ms"
    for metric, op, bound in (("steady_p50_added_ms", "<=", p50), (tail, "<=", p99), ("bulk_mbit", ">=", mbit), ("connect_errors", "<=", 0),
                              ("data_ahead_bytes", "<=", 1500)):
        add(f"bench.{row}.{metric}", "tracked", "bench", row, metric, op, bound, WHY_UNSHAPED + (" The correctness tier keeps the one-packet rule in fit.overtake and "
            "the performance tier on every shaped row." if metric == "data_ahead_bytes" else ""), aggregate="tracked", was="gate every push")
for rtt in (50, 150):
    add(f"bench.shaped50_rtt{rtt}_dscp.marked_p99_added_ms", "tracked", "bench", f"shaped50_rtt{rtt}_dscp", "marked_p99_added_ms", "<=", 12,
        "DSCP rows (N1-stepback section 5: noise; D2 decides whether marks are honoured).", aggregate="tracked", was="gate every push")
for metric, op, bound in (("client_cpu_us_per_kib", "<=", 2.5), ("stack_cpu_us_per_kib", "<=", 2.5), ("bulk_mbit", ">=", {"x64": 3500, "arm64": 3000})):
    add(f"bench.throughput_plain.{metric}", "tracked", "bench", "throughput_plain", metric, op, bound,
        "Line rate without a bottleneck is the runner's CPU: a figure of the machine, recorded per CPU model (D4).", aggregate="tracked", was="gate every push")
for metric, op, bound in (("bulk_done", ">=", 1), ("worst_p99_added_ms", "<=", shaped_p99(50)), ("bulk_mbit", ">=", 40), ("data_ahead_bytes", "<=", 1500),
                          ("stack_cpu_us_per_kib", "<=", 17.0)):
    add(f"bench.hub.{metric}", "tracked", "bench", "hub_shaped50_rtt50", metric, op, bound,
        "Eight links through one bottleneck: design open (D2), the per-link controllers cannot see each other (N1-stepback section 5).", aggregate="tracked",
        was="gate every push")

def tolerance_text(extra: dict) -> str:
    return f"{extra['tolerance_ms']:g} ms" if "tolerance_ms" in extra else f"{100 * extra['tolerance_fraction']:g}% of plain picoquic's figure"


# Performance: the perf gate, our product layout against plain picoquic with our picoquic settings on the normal-use links, rotating rounds in one job (brief step 6).
for case, setup in GATE_CASES.items():
    where = f"{setup['peers']} peer{'s' if setup['peers'] > 1 else ''} into one receiving stack on {setup['path']}"
    for metric, op, measure, tolerance in GATE_METRICS:
        printed = metric == LOADED_DELAY and case.startswith("lan1g")
        rule = PRINTED_ONLY if printed else (
            f"Fails only when ours is worse beyond that with the two {GATE_ROUNDS}-round [min, max] ranges apart. {EQUAL_STACKS}")
        if metric in BY_CHANCE.get(case, ()):
            rule += " " + CAN_FAIL
        add(f"perf.gate.{case}.{metric}", "tracked" if printed else "performance", "gate", case, metric, op, "plain picoquic",
            f"New (brief step 6): {measure}, {where}. Ours may trail plain picoquic by {tolerance_text(tolerance)}: {GATE_TOLERANCE_REASON}. {rule}",
            aggregate="ranges", extra=tolerance)
    add(f"perf.gate.{case}.links_done", "performance", "gate", case, "links_done", ">=", setup["peers"],
        f"Every link finished its bulk with its events measured, in each of the {GATE_ROUNDS} rounds ({where}).", aggregate="every")
    add(f"perf.gate.{case}.connect_errors", "performance", "gate", case, "connect_errors", "<=", 0,
        f"A peer whose connection failed before it held is a failure, in each of the {GATE_ROUNDS} rounds.", aggregate="every")
    for side in ("rx", "tx"):
        add(f"perf.gate.{case}.{side}_cpu_ratio", "performance", "gate", case, f"{side}_cpu_ratio", "<=", CPU_BOUND,
            f"Both ends (user, 2026-12-17): our {'receiving stack' if side == 'rx' else 'senders'}' network thread CPU per KiB over the recorded commit's, "
            f"as the ratio of the two medians of {GATE_ROUNDS + EXTRA_CPU_ROUNDS.get(case, 0)} rounds. " + D4_RULE, aggregate="baseline")


# The N1 rebuild's budget changes, old to new, each with its reason.
CAP_GONE = "D3 (user decision 2026-12-16) removed the in-flight cap, so a bound on the cap's own figures has nothing left to measure."
REBUILD: list[tuple[str, str, str, str]] = [
    ("fit.cap.in_flight_over_cap_p99", "correctness, <= 1.6", "removed", CAP_GONE),
    ("fit.cap.in_flight_over_cap_peak", "correctness, <= 32 KiB", "removed", CAP_GONE),
    ("fit.cap_factor.cap_over_bound", "correctness, 1.00 +- 0.05", "removed", CAP_GONE),
    ("fit.cap_factor.in_flight_over_bound", "correctness, <= 1 + 32 KiB / bound", "removed", CAP_GONE),
    ("fit.rtt20.cap.goodput_over_cap_rate", "performance, <= 1.2, median", "removed", CAP_GONE),
    ("fit.rtt20.cap.goodput_over_cap_rate_low", "performance, >= 0.3, median", "removed", CAP_GONE),
    ("fit.lossy.cap.goodput_over_cap_rate", "performance, <= 1.2, median", "removed", CAP_GONE),
    ("bench.<shaped and unshaped rows>.in_flight_over_cap_frac", "tracked, <= 0.35", "removed", CAP_GONE),
    ("bench.cap.shaped50_rtt150.uncapped_over_capped", "tracked, >= 1.5", "removed", CAP_GONE),
    ("bench.cap.shaped50_rtt50.capped_minus_uncapped", "tracked, <= 3.0", "removed", CAP_GONE),
    ("fit.small_values.data_ahead", "none", "correctness, <= 1500 bytes", "New with the N1 review's F2: small latest-only values never wait behind bulk."),
    ("fit.small_values.sent_after_replaced", "none", "correctness, == 0", "New with F2: a value a newer one replaced is never sent."),
    ("fit.small_values.handed_up", "none", "correctness, >= 90% of 120", "New with F2: the values sent at 60 Hz beside bulk arrive."),
    ("fit.stopped_reader.held", "none", "correctness, <= chunk_bytes_per_link / 2", "New with F4: the bound holds in bytes whatever records_per_link is."),
    ("perf.gate.<case>.event_p50_added_ms, steady_p99_ms", "performance, fails when the two 5-round ranges are apart",
     f"performance, fails when ours's {GATE_ROUNDS}-round range lies more than 0.1 ms past plain picoquic's",
     f"{GATE_TOLERANCE_REASON}. With {GATE_ROUNDS} rounds two equal stacks fail one check 1 time in 3,432, against 1 in 252 with 5."),
    ("perf.gate.<case>.goodput_mbit", "performance, fails when the two 5-round ranges are apart",
     f"performance, fails when ours's {GATE_ROUNDS}-round range lies more than 1% under plain picoquic's", f"{GATE_TOLERANCE_REASON}. {GATE_ROUNDS} rounds as above."),
    ("perf.gate.<case>.links_done, connect_errors", "performance, each of 5 rounds", f"performance, each of {GATE_ROUNDS} rounds", f"The gate runs {GATE_ROUNDS} rounds a side (user, 2026-12-17)."),
    ("perf.gate.<case>.rx_cpu_ratio, tx_cpu_ratio", "tracked, <= 1.0",
     f"performance, the median of {GATE_ROUNDS} to {GATE_ROUNDS + max(EXTRA_CPU_ROUNDS.values())} rounds at most 10% over the recorded commit's on the same machine",
     "D4 covers both ends (user, 2026-12-17): the receiving and the sending network thread, LAN line rate included. "
     + D4_RULE),
    ("perf.<shaped row>.cpu_ratio", "performance, <= 1.0 over raw picoquic with BBR and picoquic's other defaults",
     f"performance, the median of {GATE_ROUNDS} rounds ({GATE_ROUNDS + EXTRA_CPU_ROUNDS['shaped50_rtt150']} on shaped50_rtt150) at most 10% over "
     "the recorded commit's on the same machine", D4_RULE),
] + [
    (f"perf.{path}.{metric}", old, f"tracked (bench.{path}.{metric}); event delay judged by perf.gate.<case>.{new} against plain picoquic on the normal-use links",
     "The bound was the cap's queue allowance ((F - 1) x RTT + 3 ms, and the latch at a transfer's start); without the cap only the comparison with plain picoquic "
     "on the same path and job has a source (brief step 6).")
    for path, rtt in SHAPED.items()
    for metric, old, new in (("steady_p50_added_ms", f"performance, <= {1.5 * JITTER_MS[rtt]:g} ms, median" if rtt != 10 else "tracked", "event_p50_added_ms"),
                             ("steady_p99_added_ms", f"performance, <= {shaped_p99(rtt):g} ms, median", "steady_p99_ms"),
                             ("first_p99_added_ms", f"performance, <= {({10: 12, 50: 30, 150: 60})[rtt]} ms, median", "steady_p99_ms"))
]


def bound_of(row: Budget, arch: str):
    return row.bound[arch] if isinstance(row.bound, dict) else row.bound


def holds(op: str, value: float, bound: float) -> bool:
    return {"<=": value <= bound, "<": value < bound, ">=": value >= bound, ">": value > bound, "==": value == bound}[op]


def spread_of(values: list[float]) -> float:
    """The repeat-to-repeat spread: the range of the middle three of five (one outlier each side set aside), else the whole range."""
    ordered = sorted(values)
    if len(ordered) >= 5:
        cut = len(ordered) // 5
        ordered = ordered[cut:len(ordered) - cut]
    return ordered[-1] - ordered[0] if ordered else 0.0


def median(values: list[float]) -> float:
    ordered = sorted(values)
    middle = len(ordered) // 2
    return ordered[middle] if len(ordered) % 2 else (ordered[middle - 1] + ordered[middle]) / 2


def judge(row: Budget, values: list[float | None], arch: str) -> dict:
    """One gate's verdict over its repeats: the median or every repeat against the bound, the spread, and whether the margin is three spreads."""
    bound = bound_of(row, arch)
    present = [float(value) for value in values if value is not None]
    verdict = {"id": row.id, "tier": row.tier, "op": row.op, "bound": bound, "values": [None if v is None else round(float(v), 4) for v in values],
               "aggregate": row.aggregate}
    if not present or len(present) < len(values):
        verdict.update({"holds": False, "why": "missing value"})
        return verdict
    centre = median(present)
    spread = spread_of(present)
    worst = max(present) if row.op in ("<=", "<", "==") else min(present)
    figure = worst if row.aggregate == "every" else centre
    ok = all(holds(row.op, value, bound) for value in present) if row.aggregate == "every" else holds(row.op, centre, bound)
    margin = (bound - figure) if row.op in ("<=", "<") else (figure - bound) if row.op in (">=", ">") else 0.0
    verdict.update({"median": round(centre, 4), "figure": round(figure, 4), "spread": round(spread, 4), "margin": round(margin, 4), "holds": ok,
                    "decisive": len(present) < 2 or margin >= 3 * spread})
    return verdict


def judge_against(row: Budget, ours: list[float | None], raw: list[float | None]) -> dict:
    """Ours against plain picoquic over the same rounds: worse only when ours's whole range lies past plain picoquic's, moved by the tolerance on ours's side."""
    verdict = {"id": row.id, "tier": row.tier, "op": row.op, "bound": row.bound, "aggregate": row.aggregate,
               "values": [None if v is None else round(float(v), 4) for v in ours], "against": [None if v is None else round(float(v), 4) for v in raw]}
    mine = [float(v) for v in ours if v is not None]
    theirs = [float(v) for v in raw if v is not None]
    if len(mine) < len(ours) or len(theirs) < len(raw) or not mine or not theirs:
        verdict.update({"holds": False, "why": "missing value"})
        return verdict
    lower_better = row.op in ("<=", "<")
    if lower_better:
        allowed = max(theirs) + row.extra.get("tolerance_ms", 0.0)
        apart, beyond = min(mine) > max(theirs), min(mine) > allowed
        better = max(mine) < min(theirs)
    else:
        allowed = min(theirs) * (1.0 - row.extra.get("tolerance_fraction", 0.0))
        apart, beyond = max(mine) < min(theirs), max(mine) < allowed
        better = min(mine) > max(theirs)
    comparison = "worse" if beyond else "worse, within tolerance" if apart else "better" if better else "overlap"
    verdict.update({"median": round(median(mine), 4), "figure": round(median(mine), 4), "raw_median": round(median(theirs), 4), "ours_range": [min(mine), max(mine)],
                    "raw_range": [min(theirs), max(theirs)], "allowed": round(allowed, 4), "holds": not beyond, "comparison": comparison})
    return verdict


def recorded_commit() -> str:
    return json.loads(CPU_BASELINES.read_text(encoding="utf-8"))["head"]


def rows_for(runner: str, tier: str | None = None) -> list[Budget]:
    return [row for row in ROWS if row.runner == runner and (tier is None or row.tier == tier)]


def by_id(identifier: str) -> Budget:
    for row in ROWS:
        if row.id == identifier:
            return row
    raise KeyError(identifier)


def show_bound(row: Budget) -> str:
    if isinstance(row.bound, dict):
        return ", ".join(f"{arch} {value:g}" for arch, value in row.bound.items())
    return f"{row.bound:g}" if isinstance(row.bound, (int, float)) else str(row.bound)


def escape(text: str) -> str:
    return text.replace("|", "\\|")


def render() -> str:
    lines = ["# QUIC budgets", "", "Rendered by `python3 bench/quic/budgets.py --render` from the table in `bench/quic/budgets.py`.", "",
             "F = 1.25 (the cap factor), J = the emulated jitter (1, 2, 5 ms at 10, 50, 150 ms round trip). Correctness gates run on every push; performance "
             "gates on ready heads, the median of the repeats (\"every\": each must hold); tracked figures never fail.", ""]
    for tier in TIERS:
        lines += [f"## {tier.capitalize()}", "", "| Id | Where | Measure | Gate | Repeats | Derivation |", "|---|---|---|---|---|---|"]
        for row in ROWS:
            if row.tier == tier:
                where = f"`{row.file}`" if row.file else row.runner
                lines.append(f"| `{row.id}` | {where} | {escape(row.metric)} | {row.op} {escape(show_bound(row))} | {row.aggregate} | {escape(row.derivation)} |")
        lines.append("")
    lines += ["## Budget changes in step 1", "", "| Id | Old | New | Derivation |", "|---|---|---|---|"]
    for row in ROWS:
        if row.was:
            new = f"{row.tier}, {row.op} {show_bound(row)}, {row.aggregate}"
            lines.append(f"| `{row.id}` | {escape(row.was)} | {escape(new)} | {escape(row.derivation)} |")
    lines += ["", "## Budget changes in the rebuild", "", "Approved by the user as listed (2026-12-17), except the CPU rows: they follow D4 as their reasons say.", "", "| Id | Old | New | Reason |", "|---|---|---|---|"]
    for identifier, old, new, reason in REBUILD:
        lines.append(f"| `{identifier}` | {escape(old)} | {escape(new)} | {escape(reason)} |")
    return "\n".join(lines) + "\n"


def check() -> list[str]:
    """Ids unique, derivations given, every marked CHECK in the proofs matches a row and the reverse; the runners draw their gates from the table."""
    problems: list[str] = []
    seen: set[str] = set()
    for row in ROWS:
        if row.id in seen:
            problems.append(f"{row.id}: listed twice")
        seen.add(row.id)
        if row.tier not in TIERS or row.aggregate not in AGGREGATES:
            problems.append(f"{row.id}: unknown tier or aggregate")
        if len(row.derivation) < 20:
            problems.append(f"{row.id}: no derivation")
        if row.runner == "test" and not (row.check and row.file):
            problems.append(f"{row.id}: a test row needs its CHECK text and file")
    marked: dict[str, tuple[str, str]] = {}
    for name in TEST_FILES:
        for number, line in enumerate((ROOT / name).read_text(encoding="utf-8").splitlines(), 1):
            found = re.search(r"//\s*budget\s+(\S+)", line)
            if found:
                marked[found.group(1)] = (name, line)
                if found.group(1) not in seen:
                    problems.append(f"{name}:{number}: marked budget {found.group(1)} is not in the table")
    for row in rows_for("test"):
        if row.id not in marked:
            problems.append(f"{row.id}: no CHECK in {row.file} is marked with it")
            continue
        name, line = marked[row.id]
        if name != row.file or row.check not in line:
            problems.append(f"{row.id}: the marked line in {name} is not `{row.check}`")
    return problems


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--render", action="store_true", help="print the table as Markdown")
    parser.add_argument("--check", action="store_true", help="fail when the table and the marked CHECKs disagree")
    parser.add_argument("--changes", action="store_true", help="print the budget changes table")
    args = parser.parse_args()
    if args.render:
        print(render())
    if args.changes:
        print("## Budget changes in step 1" + render().split("## Budget changes in step 1", 1)[1])
    if args.check:
        problems = check()
        print("\n".join(problems) or f"{len(ROWS)} budgets, every marked CHECK matched")
        return 1 if problems else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())

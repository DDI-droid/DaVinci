# N1 rebuild: the node's QUIC stack, finished against the rebuild brief

- PR #30, branch `pi/N1`. Not merged.
- The code head is `e48b465`. This report is the docs-only commit on top of it.
- The branch sits on `main` `232c694`, which is still the latest `main`, so no rebase was needed.
- Built from `564c313` in the brief's order:
  1. paced progress;
  2. D3 and the settings;
  3. a stream per record;
  4. the known bugs;
  5. D4;
  6. the perf gate.
- The design changes, each with its source, are in the PR description under "Design changes in the N1 rebuild" (R1 to R18). This report has:
  - the file-by-file changes;
  - the numbers;
  - the budget list;
  - the decision ledger.

## State

- **`ci` and `quic` are green on the code head `e48b465`** (ci 50064345995, quic 50064346006). The docs commit's own runs are in the PR description.
- **D4 passes:** 0.52 to 0.74 times plain picoquic on every shaped row, both machines.
- **Memory at 65,536 streams:** 81 to 83 MiB of growth, about 1.3 KB per stream across both ends.
- **Every ledger row is coded** except the "later" ones. Every coded row has a test, apart from three, said plainly in the ledger:
  - row 22 (the cap is gone, so nothing is left to test);
  - rows 33 and 34 (ECN and the send quantum are picoquic's defaults; no code sets them).
- **The perf gate is red** (quic-perf 50056340530). Ours is clearly better on event delay where a queue forms:
  - Wi-Fi p50: 3.0 against 13.6 ms;
  - 50 Mbit/s p99: 39 against 78 ms;
  - far link p50: 8 against 17 ms.
- **The gate fails on four things:**
  - **Goodput, 0.2 to 0.3% lower** on rate-limited links. Likely cause: our per-unit frame header.
  - **Goodput, 4% lower at 50 Mbit/s.** This is the packet-train trade the settings pick accepted.
  - **The worst link's p99 with 8 peers.** Cause unknown.
  - **Near-equal arm64 LAN checks that flip from run to run.**

  None was loosened. Each needs a decision below.

## Needs your decision

1. **Per-unit frame headers on record streams** (goodput −0.2 to −0.3% on Wi-Fi and the 8-peer LAN).
   - Every send unit of at most 1,200 bytes after a record's first carries a 3-byte "continued" header: 3 / 1,203 = 0.25%, the size of the gap.
   - With a stream per record, the stream already delimits the record, so only the first frame needs a header.
   - Dropping the rest is a wire-format change and a design-doc change, so it is not done.
   - Recommendation: drop them.
   - The cause is likely, not proven: no run without the headers exists.
2. **Goodput at 50 Mbit/s × 50 ms, −4%** (44.7 against 46.7 Mbit/s, every run, both machines).
   - This is N1-settings "Known, not chased" #3: packet trains leave the link idle more often.
   - Train off recovers it at up to 5× the event p50, and you chose trains on (2026-12-17).
   - The gate cannot pass this case while both rules stand. Either it carries a stated exception for this one figure (your call: that is a loosening), or trains go off.
3. **The worst link's p99 with 8 peers on the 1 Gbit/s LAN**: medians of 7 to 11.5 ms against plain picoquic's 4.5 to 6.5 ms, in 4 of 5 runs on at least one machine. The p50 is equal.
   - Each run has 2 to 5 stalls of 15 to 33 ms that hit all eight links at the same instants.
   - Raising the shaper's softirq priority did not remove them, so it was reverted (`6eab355`).
   - Cause unknown.
   - The next measurement: stamp each event when the receiver's network thread takes it from picoquic. That splits the sender and network share of the delay from the receiving process's share.
   - Should I chase it now?
4. **The gate flips where the two stacks are about equal.**
   - arm64 LAN p50: failed in 3 of 5 runs and was better in 1.
   - LAN goodput: both stacks land at about 930 or about 947 Mbit/s from round to round, and the check fails when the rounds fall differently.
   - With 5 rounds a side, two equal stacks fail one check 1 time in 252. With 30 checks a run, near-equal cases will keep flipping.
   - Options: 7 rounds (1 in 3,432), or a stated tolerance. Either is your decision.
5. **D4's scope.**
   - D4 as gated (our sending network thread at 50 Mbit/s against plain picoquic's sender) passes at 0.52 to 0.74.
   - The gate's tracked ratios go further:
     - our receiving network thread is 1.07 to 2.3× plain picoquic's whole receiver process;
     - our x64 sender at line rate on the LAN is 1.07 to 1.45×.
   - No profile was taken.
   - Likely contributors, not measured:
     - the one copy on receive (item 19);
     - per-unit framing and reassembly;
     - acknowledgements every 1 ms (R5).
   - Should D4 cover the receiver and line rate?
6. **D2 where a queue honours EF strictly** (the bench's `_dscp` rows, quic-tracked 50055378285).
   - Marked events arrive at +0.93 to 1.08 ms p99 at 50 ms, within the ≤ 12 ms row.
   - But the bulk falls to 18.6–18.7 Mbit/s at 50 ms and 10.2–10.7 Mbit/s at 150 ms, and the 150 ms first transfer does not finish within its time cap. So that row reads "missing".
   - The likely cause is the one old item 28 recorded: packets of one connection reordered across the two queues, which loss detection reads as loss.
   - D2 stays as decided. The iPad's marks come in N2.
7. **The budget list below needs your OK** (ledger row 36).

## CI run ids

On the code head `e48b465`:
- ci 50064345995;
- quic 50064346006.

On `9482033` (the paced-progress proof):
- ci 50062563746, green;
- quic 50062563930: one job failed, `between-namespaces` on arm64, in the lossy pass of `quic fit: socket`.
  - The one probe datagram was lost: `probe_sent_from_quic_port=0`, with the replies at 198/200 and the connection healthy.
  - The proof waits a second for one datagram on a path that drops 1% of packets each way, and it is unchanged from before the rebuild.
  - `e48b465` sends the probe up to five times on that path only.

On `6eab355` (the stack and the bench runners are the same as at `e48b465`; the later commits add the paced-progress proof and its budget row, and fix the socket proof):
- quic 50056340648, green;
- ci 50056340551: one job, `board-process-threads`, failed on its first attempt and passed when rerun. It is not ours:
  - A Clang-REPL compile in `agent writes: a once-action's creates...` ran past its 10 s deadline under the thread sanitizer.
  - The rebuild changes no board-process or agent code.
  - `7070c0e`, which differs only in a workflow file, passed the same job.
- **quic-perf 50056340530**: the perf gate (red, above), D4, extras and timed proofs. The gate tables below come from this run.

Earlier rebuild runs:
- quic green:
  - 50043308112 (`0ff3171`);
  - 50046743025 (`1b69bc8`);
  - 50049058344 (`820f365`);
  - 50054194961 (`3bc18d9`);
  - 50055298484 (`7070c0e`).
- ci green:
  - 50046743039 (`1b69bc8`);
  - 50051131528 (`1957e0d`);
  - 50054194940 (`3bc18d9`);
  - 50055298652 (`7070c0e`).
- quic-perf (the gate history below):
  - 50046146410 (`a9245fb`);
  - 50049058353 (`820f365`);
  - 50051131383 (`1957e0d`);
  - 50054294020 (`3bc18d9`, cancelled after the LAN and 50 Mbit/s cases).
- quic-tracked: 50055378285 (`7070c0e`), green on both machines. It is the first tracked run since the cap argument was removed from `queue.py`.

## What changed, file by file

Diff `564c313..e48b465`: 34 files.

**Core: the transport**
- `core/include/davinci/net/inflight_cap.hpp`: deleted (D3).
- `core/src/net/quic/loop.cpp`: the connection settings and the loop.
  - Settings:
    - BBR gets option "R" when no options are given;
    - PMTUD is "required";
    - `initial_max_streams_uni` is 65,536;
    - RESET_STREAM_AT is enabled;
    - `max_ack_delay` is 1 ms.
  - Send buffers are 32 MB, no longer a quarter of that.
  - One warning gives the size asked for and both sizes granted.
  - The loop's timer wakes for paced progress (`next_timer_delay`).
- `core/src/net/quic/udp.cpp`, `core/include/davinci/net/quic/udp.hpp`:
  - `asked_buffer_bytes` caps the size asked for at what the system takes in one call;
  - both granted sizes are read back, halved, since Linux reports double.
- `core/src/net/quic/transmit.cpp`: a stream per record.
  - `open_tx_stream` opens a stream for each record, at priority 8 (events: their one stream at 2), with the preface carrying the record's place.
  - A channel's next stream opens once the last one's bytes are all with the transport.
  - The record's last frame ends its stream.
  - New: `drop_tx_stream`, `reset_record_stream` (RESET_STREAM_AT, preface kept) and `cancel_record` (latest-only replaced).
  - Staging no longer consults a cap.
  - The probe copies the connection's settings.
- `core/src/net/quic/receive.cpp`: reading a stream per record.
  - The preface's place is read, and a later stream of a channel is parked until its turn (`make_current`).
  - A stream that ended is finished by `finish_rx_stream`: its credit leaves the link's totals.
  - A reset stream's unread bytes are dropped at once.
  - A channel's next stream starts from the window the last one grew to.
  - Progress is paced (`progress_due_us`).
- `core/src/net/quic/quic_impl.hpp`: the state these need.
  - Gone: the cap's state.
  - New constant: `kChannelPriority` (8).
  - Per send stream: the record, bytes provided, preface size, end flag.
  - Per link: latest-only streams, pending cancels, next places to send and read, parked streams, carried windows, the time progress last went.
- `core/src/net/quic/quic_stack.cpp`:
  - the cap factor check is gone;
  - a send that replaces a latest-only record queues its stream's cancel for the network thread;
  - finished streams go through `finish_rx_stream`;
  - `credit_held_bytes` and the send buffer total are reported.
- `core/src/net/quic/link.cpp`: the end of a stream is passed on; the cap restart is gone.
- `core/include/davinci/net/quic/quic_stack.hpp`:
  - the cap settings and statistics are gone;
  - `events_dscp` defaults to 46 (D2);
  - new statistics: `progress_messages`, `credit_held_bytes`, `socket_send_buffer`.
- `core/include/davinci/net/wire.hpp`, `core/src/net/quic/wire.cpp`: the preface carries `seq`, a varint below 2^40, so `kMaxPreface` is 21.
- `core/include/davinci/net/scheduler.hpp`, `core/src/net/scheduler.cpp`: `Admission::replaced_id`, the latest-only record a send replaced, so its stream can be cancelled.
- `core/src/net/quic/probe.c`, `probe.h`, `core/include/davinci/net/quic/quic_testing.hpp`: the probe (bench and tests only) reads the transport settings a connection runs with.

**Tests**
- `tests/net_cap_test.cpp` is deleted, and `tests/CMakeLists.txt` no longer builds it.
- `tests/quic/basic_test.cpp`: the cap-factor test is removed.
- `tests/quic/fit_test.cpp`:
  - Removed: the cap proof and the cap-factor proof.
  - New proofs:
    - a latest-only value replaced in flight has its stream cancelled;
    - a finished record's stream gives its credit back;
    - 65,536 records on streams of their own, with the memory they take;
    - the connection's settings;
    - paced progress.
  - Changed:
    - the reset stream, reset in band and churn proofs wait for the reset to be handed up;
    - the datagram proof allows spurious losses only;
    - the overtake proof marks nine tenths before it sends;
    - the socket proof sends its probe up to five times on the lossy path.
- `tests/quic/reach_test.cpp`: the socket buffer proof checks the size asked for and both sizes granted in the one warning.
- `tests/quic/wire_test.cpp`: the preface's place round-trips and its bound is refused.
- `tests/quic/profiles.py`: the cap proof and the shaped cap pass are gone, and the new proofs are listed.

**Bench and CI**
- `bench/quic/budgets.py`:
  - the gate cases and rows;
  - the `REBUILD` list;
  - the cap rows removed;
  - the shaped delay rows made tracked;
  - `fit.streams.memory_growth` and `fit.progress.paced`;
  - the resume derivation.
- `bench/quic/perf.py`: `--set gate` runs a case 5 rounds, ours and plain picoquic in turn, with the order flipped each round, and judges the ranges.
- `bench/quic/run.py`:
  - `gate_ours` and `gate_raw` in the product layout;
  - the normal-use profiles;
  - the TBF split (`peakrate 10gbit mtu 1514`);
  - per-peer keys;
  - `events_row` without the cap;
  - the resume and migrate readings fixed.
- `bench/quic/quic_bench.cpp`:
  - `--role receiver` holds every peer's link in one stack, as the node does;
  - it prints per-link figures, each link's slowest steady events, and involuntary context switches;
  - the cap flags are gone;
  - the resume reading is fixed.
- `bench/quic/reference/rt_picoquic.c`: one receiver holding every connection (`--peers`, `--samples`), `--event-hz`, `bbr-R`, and involuntary context switches. It keeps its own `--cap` option, which every caller sets to off.
- `bench/quic/queue.py`, `bench/quic/d1check.py`: the cap flags and the cap argument are gone. The argument was what failed quic-tracked's fast and switches jobs (50051316653).
- `.github/workflows/quic-perf.yml`: the `gate` job, 5 cases on both machines.
- `.github/workflows/quic.yml`: the sanitizer filter runs the idle-credit proof.
- `docs/reports/N1-settings.md`: copied from `pi/N1-settings`.

## D4: network-thread CPU against plain picoquic

The gate: our sending network thread's CPU per KiB over plain picoquic's sender (`rt_picoquic_select`, BBR), same 256 MiB transfer, same shaped 50 Mbit/s path, same job. It is the median of 5 and must be at most 1.0.

| Run | Machine | 10 ms | 50 ms | 150 ms |
|---|---|---|---|---|
| quic-perf 50056340530 (`6eab355`) | x64 | 0.548 | 0.641 | 0.517 |
| | arm64 (Neoverse-N2) | 0.715 | 0.740 | 0.590 |
| quic-perf 50051131383 (`1957e0d`) | x64 | 0.558 | 0.567 | 0.606 |
| | arm64 | 0.721 | 0.664 | 0.627 |
| quic-perf 50046146410 (`a9245fb`) | x64 | 0.545 | 0.567 | 0.513 |
| | arm64 | 0.752 | 0.659 | 0.661 |

The arm64 network-thread question (coordinator, step-back list) is judged by D4: it passes, so nothing was loosened.

The perf gate also records two ratios, tracked and never failing (median of 5, run 50056340530):
- **rx:** our receiving network thread against plain picoquic's receiver process;
- **tx:** our senders' network threads against plain picoquic's sender processes.

| Case | x64 rx | x64 tx | arm64 rx | arm64 tx |
|---|---|---|---|---|
| Wi-Fi | 2.14 | 0.45 | 1.90 | 0.54 |
| LAN, 1 peer | 1.07 | 1.07 | 1.27 | 0.88 |
| LAN, 8 peers | 1.17 | 0.96 | 1.31 | 0.97 |
| 50 Mbit/s × 50 ms | 2.12 | 0.63 | 1.68 | 0.68 |
| 200 Mbit/s × 150 ms | 1.42 | 0.42 | 1.35 | 0.48 |

The receiver side is over 1.0 everywhere, and the x64 sender at LAN line rate is 1.07 (1.45 in run 50054294020). This is decision 5 above.

## The perf gate

How it runs:
- One receiving `QuicStack` holds every connection, as on the node. Each peer is its own client process. Plain picoquic runs the same layout, with one receiver process holding every connection.
- The two stacks take turns, 5 rounds, with the order flipped each round.
- Fail rule: ours is worse on event p50 (added over each link's baseline), on absolute steady p99 of the worst link, or on goodput, and the two [min, max] ranges do not overlap.

The cases:

| Case | Path | Peers | Bulk |
|---|---|---|---|
| Wi-Fi | 100 Mbit/s, 10 ms RTT, 2 ms jitter | 1 | 512 MiB |
| LAN, 1 peer | 1 Gbit/s, 0.5 ms | 1 | 1,024 MiB |
| LAN, 8 peers | 1 Gbit/s, 0.5 ms | 8 | 1,024 MiB split |
| 50 Mbit/s | 50 Mbit/s × 50 ms | 1 | 128 MiB |
| Far node | 200 Mbit/s × 150 ms | 1 | 1,024 MiB |

**quic-perf 50056340530 (`6eab355`), x64.** Each cell is the median [min–max] over 5 rounds.

| Gate | Ours | Plain picoquic | Ranges | Result |
|---|---|---|---|---|
| wifi event_p50_added_ms | 3.041 [2.766–4.068] | 13.642 [11.152–16.718] | better | pass |
| wifi steady_p99_ms | 27.495 [25.446–28.342] | 27.069 [24.427–31.479] | overlap | pass |
| wifi goodput_mbit | 94.31 [94.22–94.39] | 94.6 [94.43–94.64] | worse | **FAIL** |
| lan1g event_p50_added_ms | 0.773 [0.729–0.933] | 0.815 [0.788–0.996] | overlap | pass |
| lan1g steady_p99_ms | 2.044 [1.633–2.107] | 1.954 [1.252–2.748] | overlap | pass |
| lan1g goodput_mbit | 936.52 [929.05–940.93] | 931.77 [927.29–947.93] | overlap | pass |
| lan1g_8peers event_p50_added_ms | 2.393 [2.363–2.482] | 2.419 [2.386–2.454] | overlap | pass |
| lan1g_8peers steady_p99_ms | 11.492 [10.827–13.337] | 4.745 [4.123–5.153] | worse | **FAIL** |
| lan1g_8peers goodput_mbit | 943.82 [941.35–944.72] | 946.49 [946.3–946.57] | worse | **FAIL** |
| net50 event_p50_added_ms | 0.932 [0.815–0.998] | 5.049 [2.383–10.029] | better | pass |
| net50 steady_p99_ms | 38.78 [38.104–40.094] | 78.142 [57.864–102.108] | better | pass |
| net50 goodput_mbit | 44.67 [44.23–44.83] | 46.67 [46.35–46.77] | worse | **FAIL** |
| far200 event_p50_added_ms | 8.251 [7.012–10.809] | 16.853 [12.975–18.673] | better | pass |
| far200 steady_p99_ms | 140.277 [132.95–149.262] | 155.913 [143.704–166.141] | overlap | pass |
| far200 goodput_mbit | 185.72 [185.4–186.12] | 185.8 [185.47–186.15] | overlap | pass |

**The same run, arm64 (Neoverse-N2).**

| Gate | Ours | Plain picoquic | Ranges | Result |
|---|---|---|---|---|
| wifi event_p50_added_ms | 4.314 [3.091–8.228] | 12.482 [12.259–14.915] | better | pass |
| wifi steady_p99_ms | 27.277 [25.64–28.404] | 25.76 [25.138–27.182] | overlap | pass |
| wifi goodput_mbit | 94.47 [94.41–94.48] | 94.62 [94.59–94.65] | worse | **FAIL** |
| lan1g event_p50_added_ms | 0.755 [0.734–0.945] | 0.697 [0.668–0.706] | worse | **FAIL** |
| lan1g steady_p99_ms | 1.58 [1.329–1.854] | 1.377 [1.279–1.853] | overlap | pass |
| lan1g goodput_mbit | 936.4 [931.93–946.09] | 947.73 [946.32–947.99] | worse | **FAIL** |
| lan1g_8peers event_p50_added_ms | 2.399 [2.319–2.53] | 2.396 [2.351–2.463] | overlap | pass |
| lan1g_8peers steady_p99_ms | 9.256 [6.239–15.974] | 4.552 [4.342–5.482] | worse | **FAIL** |
| lan1g_8peers goodput_mbit | 944.03 [943.55–945.2] | 946.45 [945.7–947.35] | worse | **FAIL** |
| net50 event_p50_added_ms | 0.934 [0.89–1.021] | 6.394 [2.727–6.646] | better | pass |
| net50 steady_p99_ms | 39.141 [37.979–39.798] | 61.801 [54.334–95.484] | better | pass |
| net50 goodput_mbit | 44.91 [44.63–45.04] | 46.71 [46.68–46.78] | worse | **FAIL** |
| far200 event_p50_added_ms | 8.046 [5.931–9.68] | 13.243 [11.311–16.901] | better | pass |
| far200 steady_p99_ms | 133.881 [130.269–139.212] | 148.803 [139.272–154.731] | better | pass |
| far200 goodput_mbit | 186.13 [185.71–186.34] | 186.33 [185.93–186.78] | overlap | pass |

Every case also passed `links_done` and `connect_errors` in every round.

**Gate history.** The stack code is the same in all five runs (from `a9245fb` on, only bench, tests and workflows changed). A dash means the job was cancelled.

| Case | Machine | 50046146410 | 50049058353 | 50051131383 * | 50054294020 * | 50056340530 |
|---|---|---|---|---|---|---|
| Wi-Fi | x64 | pass | pass | pass | — | goodput |
| Wi-Fi | arm64 | pass | pass | goodput | — | goodput |
| LAN, 1 peer | x64 | pass | pass | pass | pass | pass |
| LAN, 1 peer | arm64 | p50 | pass | p50 | pass (p50 better) | p50, goodput |
| LAN, 8 peers | x64 | p99, goodput | p50, p99 | goodput | p99, goodput | p99, goodput |
| LAN, 8 peers | arm64 | pass | p99, goodput | goodput | goodput | p99, goodput |
| 50 Mbit/s | both | goodput | goodput | goodput | goodput | goodput |
| Far node | both | pass | pass | pass | — | pass |

\* The shaper's softirq threads ran at real-time priority in these two runs. That was a test of whether the 8-peer stalls come from the shaper being starved on the senders' CPUs.
- The stalls stayed: run 50054294020 still had 15 to 33 ms stalls on all eight x64 links at once in every round.
- Plain picoquic's own x64 p99 rose from about 4.6 to about 6.4 ms.
- So it was reverted in `6eab355`.

## Memory at 65,536 streams

`quic fit: 65,536 records wait on streams of their own for a reader that has stopped, and memory stays bounded` (quic 50055298484, `tests` jobs; the same test passed in 50064346006):
- The test sends 65,536 records of 64 bytes on 8 channels to a reader that has stopped.
- The growth is the resident growth of the process, which holds both stacks.

| Machine | Streams open | Growth | Per stream (both ends) | Receiver holds | All arrive in | All read after | Streams open after |
|---|---|---|---|---|---|---|---|
| x64 | 65,537 | 83.0 MiB | 1,329 B | 4,768 KiB | 0.2 s | yes | 1 |
| arm64 | 65,537 | 80.9 MiB | 1,295 B | 4,768 KiB | 0.2 s | yes | 1 |

The budget is 256 MiB (`fit.streams.memory_growth`, new). Memory stays bounded in bytes because the receiver's credit is tied to what the reader takes; each stream adds about 1.3 KB.

## Socket buffers: the setup command

The stack asks for 32 MB per socket in each direction. Without CAP_NET_ADMIN, Linux caps the request at `net.core.rmem_max` / `wmem_max` (212,992 bytes by default), and the stack logs one warning with the size asked for and both sizes granted.

Run this once, by hand, on the node:

```
sudo sysctl -w net.core.rmem_max=33554432 net.core.wmem_max=33554432
```

To keep it across reboots, put the same two settings in `/etc/sysctl.d/99-davinci.conf`. The other way is `sudo setcap cap_net_admin+ep <the binary that runs the stack>`. That lets SO_RCVBUFFORCE / SO_SNDBUFFORCE pass the limits, but it is lost every time the binary is rebuilt. The quic-perf gate job runs the sysctl line.

## Known (one line each)

- **Goodput −0.2 to −0.3% on rate-limited links** (Wi-Fi, LAN 8 peers): likely the 3-byte continued-frame header per send unit; decision 1.
- **Goodput −4% at 50 Mbit/s:** packet trains (N1-settings known #3); decision 2.
- **The worst link's p99 with 8 peers:** 15 to 33 ms stalls shared by all links, cause unknown; decision 3.
- **arm64 LAN event p50:** +0.06 ms in 3 of 5 runs and better in 1. N1-settings known #4 measured +0.15 ms on this machine.
- **LAN goodput:** both stacks land at about 930 or about 947 Mbit/s from round to round.
- **CPU:** receiving network thread 1.07 to 2.3× plain picoquic's receiver; x64 LAN sender 1.07 to 1.45×. D4 as gated passes; decision 5.
- **EF honoured strictly:** bulk falls by half or more, and the 150 ms DSCP row's transfer does not finish; decision 6.
- **The 750 ms padding proof:** median 503 / 504 ms; one arm64 dial in 5 took 766 ms (a third retransmit timer), run 50056340530.
- **Lossy scheduling shares** (tracked, never gating): median 4.2 / 5.6%; one x64 round reached 21.5%, because under loss a stream's credit is held by bytes behind a hole.
- **`max_ack_delay` 1 ms** brings spurious losses on lossless paths. The datagram proof allows them; N1-settings counted 128 to 132 spurious retransmissions per LAN run.
- **Handshake under loss:** did not reproduce. never_up 0 and errored_first 0 in all 5 rounds at 10 and 50 ms, both machines, in runs 50051131383 and 50056340530.
- **Flood stall:** did not reproduce. Events about 29,100 to 29,700 and data 22.4 to 22.6 Mbit/s in every round of runs 50051131383 and 50056340530.
- **Lossy slow reader:** passes on both machines (no errors, one connection, peak 1.5 MiB held).
- **Resume bimodal:** bench-only. The reading counted bytes the old connection handed up after the break call; fixed, now 565 to 580 ms against 600.
- **`migrate.server_new`:** bench-only. The reading missed the server's move; fixed, now 1 in every round on both machines.
- **`quic fit: socket` on the lossy path:** its one probe datagram was lost once (quic 50062563930, arm64); it now goes up to five times there.
- **`board-process-threads`** (ci on `6eab355`): a Clang-REPL compile past its 10 s deadline under the thread sanitizer. Not ours: it passed on rerun and on `7070c0e`.
- **The reference harness** (`rt_picoquic.c`) keeps its own `--cap` option; every caller passes `off`.
- **fq_codel, 16 to 32 peers, worst-link tail:** accepted as rare (2026-12-17) and not in the gate.

## Budget changes, old to new

None is loosened. The list is `REBUILD` in `bench/quic/budgets.py`; the PR description has the same table.

| Budget | Old | New | Reason |
|---|---|---|---|
| `fit.cap.in_flight_over_cap_p99` | correctness, ≤ 1.6 | removed | D3 removed the cap, so a bound on the cap's own figures has nothing left to measure |
| `fit.cap.in_flight_over_cap_peak` | correctness, ≤ 32 KiB | removed | same |
| `fit.cap_factor.cap_over_bound` | correctness, 1.00 ± 0.05 | removed | same |
| `fit.cap_factor.in_flight_over_bound` | correctness, ≤ 1 + 32 KiB / bound | removed | same |
| `fit.rtt20.cap.goodput_over_cap_rate` | performance, ≤ 1.2, median | removed | same |
| `fit.rtt20.cap.goodput_over_cap_rate_low` | performance, ≥ 0.3, median | removed | same |
| `fit.lossy.cap.goodput_over_cap_rate` | performance, ≤ 1.2, median | removed | same |
| `bench.<rows>.in_flight_over_cap_frac` | tracked, ≤ 0.35 | removed | same |
| `bench.cap.shaped50_rtt150.uncapped_over_capped` | tracked, ≥ 1.5 | removed | same |
| `bench.cap.shaped50_rtt50.capped_minus_uncapped` | tracked, ≤ 3.0 | removed | same |
| `perf.shaped50_rtt{10,50,150}.steady_p50_added_ms` | tracked / ≤ 3 / ≤ 7.5 ms, median | tracked; judged by `perf.gate.<case>.event_p50_added_ms` | The bound was the cap's queue allowance; without the cap, only the comparison with plain picoquic on the same path and job has a source |
| `perf.shaped50_rtt{10,50,150}.steady_p99_added_ms` | ≤ 7 / 18.5 / 48 ms, median | tracked; judged by `perf.gate.<case>.steady_p99_ms` | same |
| `perf.shaped50_rtt{10,50,150}.first_p99_added_ms` | ≤ 12 / 30 / 60 ms, median | tracked; judged by `perf.gate.<case>.steady_p99_ms` | same, plus the cap's latch at a transfer's start |
| `perf.gate.<case>.{event_p50_added_ms, steady_p99_ms, goodput_mbit}` | none | ours against plain picoquic; fails when worse with the ranges apart | New (brief step 6) |
| `perf.gate.<case>.links_done`, `connect_errors` | none | every round | New |
| `perf.gate.<case>.{rx,tx}_cpu_ratio` | none | tracked | Recorded beside D4 |
| `fit.streams.memory_growth` | none | < 256 MiB | New with D1 |
| `fit.progress.paced` | none | ≤ span / (0.8 × min(RTT / 4, 10 ms)) + 2 | New: paced progress had no test of its rate |
| `perf.resume.resume_ms` | ≤ 600 ms | ≤ 600 ms, unchanged | The reading was fixed, which removed the bimodal 215 / 620 |
| Datagram proof on plain and rtt20 (unnamed check) | `datagrams_lost == 0` | `datagrams_lost <= spurious_losses` | `max_ack_delay` 1 ms lets picoquic declare spurious losses; a real loss still fails |
| Reset stream and churn proofs (unnamed checks) | an abort of the failed record | the reset handed up, and the record not completed | A reset drops bytes the receiver had not read, so the reader may never have seen the record; the abort only applies to one it saw |

## Step-back A (credit) and step-back C (event budget)

**A: credit.**
- Kept: our credit machinery. It is per-stream credit tied to what the upper stack takes, from one budget per link, with quiche-style autotuning and the weighted split.
- Changed with a stream per record:
  - an ended stream's credit leaves the link's totals;
  - a channel's next stream starts from the window the last one grew to.
- Proved: `quic fit: a finished record's stream gives its credit back, so an idle channel holds none` reads `held_idle=0` with 12.3 to 12.8 MiB held while busy, on plain, rtt20 and lossy, both machines.
- Why picoquic's windows don't replace it: `picoquic_set_max_data_control` slides the connection window with data *received*, not data read. It cannot bound memory by what a slow reader took, which is what keeps memory bounded in bytes.
- Tried and reverted:
  - `16683a0` split the budget evenly among the channels reading, with no weight byte on the wire.
  - The arm64 rtt20 shares came out 42 / 19 / −20% against the 15% bound (quic 50044886202).
  - The budget binds there, and only the sender's weights make the receiver's split match the scheduler's, so `a9245fb` restored them.

**C: event budget.**
- The scheduler's `events_since_data_` (`scheduler.cpp:504`) and the transport's `events_since_data_taken` (`transmit.cpp:179`) are not duplicates.
- While staged data can go, the scheduler's data lane is closed (`transmit.cpp:181`), so the scheduler sees no data waiting and lets events go.
- The transport's counter counts only events sent while staged data could go. It is what keeps an event flood from shutting the data out under picoquic's strict priority.
- Both stay. Events never bypass the congestion window or the pacer: `bypass_priority_limit` is bench-only and 0.
- `quic fit: an event flood leaves the data its share of the link`: about 29,100 to 29,700 events and 22.4 to 22.6 Mbit/s of data on the 30 Mbit/s queue, every round on both machines (quic-perf 50056340530).

**F: timing proofs on veth.**
- The timing proofs run between two network namespaces, the server stack's thread inside `dvs`, over veth with netem and tbf (`tests/quic/profiles.py:55`, `bench/quic/run.py:114`).
- They run in quic's `between-namespaces` jobs and quic-perf's `timed-proofs` jobs.

## Decision ledger

The table from `N1-DECISIONS-LEDGER.md`, with the last three columns filled at code head `e48b465`.
- Lines are at `e48b465`.
- "quic" is quic 50064346006 and "ci" is ci 50064345995.
- "perf" is quic-perf 50056340530 on `6eab355` (the stack and the bench runners are the same as at `e48b465`). "tracked" is quic-tracked 50055378285.
- Test names are shortened to their unique start.

| # | Decision or planned fix | Source | Status | Where coded (file:line) | Test that proves it | CI run |
|---|---|---|---|---|---|---|
| 1 | picoquic on every machine | user 12-14 "yes" | coded (node); iPad N2 | `core/src/net/quic/loop.cpp:156` (`picoquic_create`). The iPad is N2 and not in this PR | `quic: a dialer and a listener connect…` (`basic_test.cpp:17`), and every quic test | quic |
| 2 | Own UDP socket and event loop | user 12-14, R11c design change 3 | coded | `loop.cpp:130` (`epoll_pwait2`), `udp.cpp:133` | `quic fit: a loop that times its waits through a timer descriptor…` (`fit_test.cpp:907`); `udp: a train of segments arrives as separate datagrams…` (`udp_test.cpp:38`) | quic |
| 3 | Cancel mapping (RESET_STREAM) | R11c design change 4 | coded, changes with D1 | `transmit.cpp:349` (`reset_record_stream`, RESET_STREAM_AT), `transmit.cpp:356` (`cancel_record`), `loop.cpp:192` (`is_reset_stream_at_enabled`) | `quic fit: reset stream` (`fit_test.cpp:188`), `reset in band` (`:155`), `a latest-only value replaced in flight…` (`:243`) | quic |
| 4 | Progress message ("handed up", never a transport ack) and draining failures | R11c design change 5, doc | coded | `receive.cpp:517` (`send_control`), `receive.cpp:513` (`progress_due_us`), `quic_stack.cpp:248` (`pop_failure` drained into statuses) | `quic fit: progress goes at most once…` (`fit_test.cpp:647`), `quic fit: resume` (`:306`), `quic fit: max streams` (`:218`, record failures reported) | quic |
| 5 | UDP blocked: fail and say so, no TCP fallback | user 12-13 | coded | `link.cpp:170` (`LinkError::Unreachable`, `last_failure`). No TCP path exists | `quic reach: a network that answers nothing fails clearly…` (`reach_test.cpp:326`); `perf.unreachable.error_after_ms` 3,101 ms | quic, perf |
| 6 | No relay, nothing paid in the path | user 12-13 | coded | `link.cpp:283` (`start_dial` dials the peer itself). No relay code exists | `quic: a dialer and a listener connect…` (`basic_test.cpp:17`) connects directly; proven by absence, as no relay exists to test | quic |
| 7 | Batching that never waits | user 12-13, doc | coded | `loop.cpp:447` (`send_pending`: sends what is ready at once, in trains, for at most `kSendSliceUs` 200 µs, `loop.cpp:24`) | `quic fit: batching never waits` (`fit_test.cpp:436`) | quic, perf (timed) |
| 8 | Any record size, chunks, no payload copies | user 12-13, N0 | coded (N0) | `scheduler.cpp:482` (`read_payload`: a chunk is a view from the source), `scheduler.cpp:346` (`chunk_of`) | `a record larger than the window and the queue limits arrives whole…` (`tests/net_test.cpp:155`); `quic fit: memory stays bounded while a record far larger than it streams through` (`fit_test.cpp:529`) | ci, quic |
| 9 | Events first with a bounded budget; DRR with weights for the rest | R14, doc | coded; dedup per step-back C | `scheduler.cpp:504` (event turn), `transmit.cpp:179` (transport budget, kept: not a duplicate, see step-back C), `quic_impl.hpp:35` (events at priority 2) | `quic fit: sched` (`fit_test.cpp:50`), `overtake` (`:102`), `an event flood leaves the data its share` (`:940`) | quic, perf (timed) |
| 10 | Latest-only small values as datagrams | doc | coded | `transmit.cpp:451` (`picoquic_mark_datagram_ready`), `transmit.cpp:501` (`on_prepare_datagram`), `receive.cpp:423` (`on_datagram`) | `quic fit: datagram` (`fit_test.cpp:272`), `the newest value of a latest-only key survives a lost datagram` (`:783`) | quic |
| 11 | Sessions (epoch) and resume where the receiver handed up | doc | coded; resume bimodal bug in rebuild | `link.cpp:125` (epoch), `receive.cpp:517` (Resume in `send_control`) | `quic fit: resume` (`fit_test.cpp:306`); `quic reach: a dialer that restarts is a new session…` (`reach_test.cpp:630`); `perf.resume.resume_ms` 565 to 580 ms against 600 | quic, perf |
| 12 | Sends refused while a link is down (no outbox for events) | user 12-13, doc "Links" | coded | `quic_stack.cpp:285` (`SendCode::LinkDown`) | `quic reach: a network that answers nothing…` (`reach_test.cpp:326`; its send gets `LinkDown`, line 353) | quic |
| 13 | Reachability: dial-out, IPv6, PCP / NAT-PMP / UPnP, host names | coverage table | coded | `link.cpp:283` (dial), `port_mapping.cpp:41` (PCP / NAT-PMP / UPnP), `resolver.cpp:18` (names) | `reach_test.cpp:272` (IPv6), `:284` (PCP and NAT-PMP), `:304` (UPnP IGD), `:397` (host names) | quic |
| 14 | Hole-punching hooks (non-QUIC packet hook, send_probe) for N3 | R11c design fit | coded | `quic_stack.hpp:50` (`on_probe_packet`), `quic_stack.cpp:522` (`send_probe`) | `quic fit: socket` (`fit_test.cpp:382`) | quic |
| 15 | Network changes: migration, else resume | coverage table | coded; migration bug in rebuild | `link.cpp:355` (`follow_network`), `link.cpp:371` (`track_path`), `link.cpp:339` (`picoquic_probe_new_path`) | `quic reach: a connection moves to a new path…` (`reach_test.cpp:554`); `perf.migrate.server_new` 1 in every round, `moved_ms` 184 / 193 | quic, perf |
| 16 | Node to node over the same transport | coverage table | coded | `quic_stack.cpp:63` (one `send` for dialed and accepted links) | `quic reach: two nodes dial each other over the same stack…` (`reach_test.cpp:688`) | quic |
| 17 | D1: a stream per record; events on one ordered top-priority stream | user 12-15, 12-16 | rebuild: coded | `transmit.cpp:273` (`open_tx_stream`), `transmit.cpp:287` (priorities), `receive.cpp:186` (`read_preface`), `wire.cpp:113` (preface place) | `wire: a stream preface carries…the record's place` (`wire_test.cpp:63`); `quic fit: a latest-only value replaced in flight…` (`fit_test.cpp:243`); `quic: events and big records cross…` (`basic_test.cpp:32`); `quic fit: overtake` (`fit_test.cpp:102`) | quic |
| 18 | D1: initial_max_streams_uni 65,536, with memory measured | user 12-16 | rebuild: coded | `loop.cpp:191` | `quic fit: 65,536 records wait on streams…` (`fit_test.cpp:562`), 81 to 83 MiB; `quic fit: a connection runs with the agreed transport settings` (`:621`, `max_streams_uni=65536`) | quic |
| 19 | D1: same-priority channels round-robin, one record in progress per channel | user 12-16 | rebuild: coded | `quic_impl.hpp:36` (`kChannelPriority` 8, even, so picoquic's round-robin), `transmit.cpp:284` (one stream per channel slot) | `quic fit: sched` (`fit_test.cpp:50`, shares within 15%: 0.2 to 1.3%), `quic fit: max streams` (`:218`) | quic, perf (timed) |
| 20 | D2: event packets marked DSCP EF by default, data unmarked | user 12-15 | rebuild: coded | `quic_stack.hpp:58` (`events_dscp = 46`), `loop.cpp:458` and `:476` (a packet with an event gets EF; TOS = DSCP << 2) | `quic fit: a connection runs with the agreed transport settings` (`fit_test.cpp:621`: 46 and 0); `udp: the type of service set on a send reaches the receiver` (`udp_test.cpp:72`); the bench's `_dscp` rows (decision 6) | quic, tracked |
| 21 | D3: BBR with option R (do_rapid_start off) | user 12-16 | rebuild: coded | `loop.cpp:173` to `:177` | `quic fit: a connection runs with the agreed transport settings` (`fit_test.cpp:621`: `bbr`, `R`) | quic |
| 22 | D3: InflightCap and its setting deleted | user 12-15 / 12-16 | rebuild: coded | Deleted: `inflight_cap.hpp`, `QuicConfig::inflight_cap*`, `net_cap_test.cpp`, and the cap proofs and budgets. `git grep -i 'inflight_cap\|in_flight_over_cap'` in core, tests and bench finds nothing | None: nothing is left to test. The budgets job would fail if a check were still marked with a removed row | quic (budgets) |
| 23 | 1.25 configurable cap factor | user 12-15 | superseded by #22 | — | — | — |
| 24 | D4: network-thread CPU ≤ 1.0× plain picoquic, same job, median of 5; absolute figures tracked, never failing | user 12-15 | rebuild: coded | `bench/quic/budgets.py:150` (`perf.<row>.cpu_ratio`), `bench/quic/run.py:274` (the reference) | `perf.shaped50_rtt{10,50,150}.cpu_ratio`: x64 0.548 / 0.641 / 0.517, arm64 0.715 / 0.740 / 0.590 (receiver and line rate: decision 5) | perf |
| 25 | Keep round-3 diagnostics (last_close facts, keys_undecided) | user 12-15 | coded (390c7cb); survived the rebuild | `link.cpp:179` (`last_close` facts), `quic_stack.hpp:155` (`keys_undecided`) | Printed by `quic fit: a slow reader on six channels…` (`fit_test.cpp:734`) and `quic reach: a first dial whose listener's first datagram is lost…` (`reach_test.cpp:380`) | quic |
| 26 | Padding fix in the DDI-droid/picoquic fork, pinned; no upstream report | user 12-15 | coded; pin verified | `.gitmodules:21` (`https://github.com/DDI-droid/picoquic.git`); `third_party/picoquic` at `bf761e12cbaf8e557f8218cdc690c5073d33b2a7`, the head of `davinci/pad-initial` (GitHub compare: identical) | `quic reach: a first dial whose listener's first datagram is lost…` (`reach_test.cpp:380`) | quic, perf |
| 27 | Padding proof bound 750 ms | user 12-15 | coded (112cf5a); survived | `bench/quic/budgets.py:252` (`< 750`) | `reach_test.cpp:380`: median 503 / 504 ms (one arm64 round 766) | perf (timed) |
| 28 | Paced progress, the only rule: min(rtt/4, 10 ms), no setting | user 12-17 | rebuild: coded | `receive.cpp:513` (`progress_due_us`), `loop.cpp:252` (the timer wakes for it). No setting exists | `quic fit: progress goes at most once per quarter round trip, and at most 10 ms apart` (`fit_test.cpp:647`, new): 379 to 426 messages in 2.2 s at 20 ms, against bounds of 538 to 550 | quic |
| 29 | Packet trains stay on | user 12-17 | coded (keep) | `loop.cpp:179` | `fit_test.cpp:621` (`train=1`) | quic |
| 30 | max_ack_delay 1 ms | user 12-17 | rebuild: coded | `loop.cpp:196` | `fit_test.cpp:621` (1,000 µs on both ends) | quic |
| 31 | PMTUD "required" | user 12-17 | rebuild: coded | `loop.cpp:184` | `fit_test.cpp:621` (`pmtud_required=1`) | quic |
| 32 | 32 MB socket buffers (FORCE where permitted), warn when less is granted; setup command for the user | user 12-16 | rebuild: coded | `quic_stack.hpp:60`, `udp.cpp:133` (FORCE, else plain), `loop.cpp:57` (one warning); the command is in this report | `quic reach: socket buffers the system grants at less than asked…` (`reach_test.cpp:740`) | quic |
| 33 | ECN off | user 12-17 | coded (current) | Not set anywhere: no ECN call in `core/src/net/quic`, and TOS = DSCP << 2 (`loop.cpp:476`) leaves the ECN bits 00 | None: no test reads the ECN bits on the wire. Proven by absence | — |
| 34 | Send quantum stays 64 KiB | user 12-17 | coded (default) | Not set anywhere: no quantum call in `core/src/net/quic`, so picoquic's default holds | None: no test reads the quantum. Proven by absence | — |
| 35 | Permanent perf gate, normal use only, product layout, ours never worse than plain picoquic | user 12-16 / 12-17 | rebuild: coded; red, decisions 1 to 4 | `bench/quic/perf.py:71`, `bench/quic/budgets.py:26` (cases), `budgets.py:369` (`judge_against`), `run.py:373` / `:403`, `.github/workflows/quic-perf.yml:62` | The gate job: 5 cases × 2 machines × 5 rounds (tables above) | perf (red) |
| 36 | Budgets never loosened after a failure; those tied to the cap move to the relative gate, listed old → new | standing rule | rebuild: coded; your OK needed | `bench/quic/budgets.py:304` (`REBUILD`) | The `budgets` job (every marked check matches a row, and the reverse) | quic |
| 37 | Step-back A: credit machinery replaced by picoquic windows where D1 makes it redundant; idle credit returned | step-back, planned | rebuild: idle credit coded; machinery kept, not replaced | `receive.cpp:169` (`finish_rx_stream`), `receive.cpp:618` (`grant_credit`), `quic_stack.hpp:117` (`credit_held_bytes`). Not replaced: picoquic's windows slide on data received, so they cannot bound memory by what the reader took (see step-back A) | `quic fit: a finished record's stream gives its credit back…` (`fit_test.cpp:497`), `credit follows what the receiver takes` (`:475`) | quic |
| 38 | Step-back F: timing proofs on veth, not on a shared-queue `lo` | step-back, planned | rebuild: coded | `tests/quic/profiles.py:55`, `bench/quic/run.py:114` | The `between-namespaces` jobs (quic) and `timed-proofs` jobs (perf) | quic, perf |
| 39 | Known bugs: migration server_new, handshake under loss, lossy slow reader, resume bimodal, flood stall | N1 report "Not done" | rebuild: done | Migrate and resume: bench readings (`run.py`, `quic_bench.cpp`); the other three did not reproduce. See "Known" | `perf.migrate.server_new` (5 / 5); `perf.handshakes_*` (never_up 0); `fit_test.cpp:734` on lossy (no errors); `perf.resume.resume_ms` (≤ 600); `fit_test.cpp:940` (every round) | perf, quic |
| 40 | "Design changes" section in the PR, item by item | standing rule | rebuild: done | PR #30 description, "Design changes in the N1 rebuild" (R1 to R18), with the old items the rebuild replaced marked | — | — |
| — | Version and config handshake | user 12-15 | later (connection step) | — | — | — |
| — | Input merging (where, or whether) | user 12-13, open | later (N5) | — | — | — |
| — | iPad: picoquic, DSCP, settings | user 12-14 | later (N2) | — | — | — |
| — | fq_codel 16–32-peer worst-link tail | user 12-17: rare case, accepted | known, not chased | — | — | — |

Rows 25, 26 and 27 survived the rebuild, confirmed above:
- **25:** `last_close` and `keys_undecided` are still printed by the slow-reader and first-dial proofs.
- **26:** the submodule is still pinned to the fork's `bf761e1`.
- **27:** the bound is still 750 ms.

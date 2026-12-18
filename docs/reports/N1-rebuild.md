# N1 rebuild: the node's QUIC stack, finished against the rebuild brief

- PR #30, branch `pi/N1`. Not merged.
- The code is:
  - the rebuild's `e48b465`;
  - the fixes for the independent review of `79f5698` ("Review fixes", ending at `60b3c2e`);
  - your decisions of 2026-12-17 (`0b3f466`) and two profile rounds (`987a609`, `31800cb`, `1dc4493`);
  - the progress floor (`9c744a6`) and its proof (`7227c18`);
  - D4 per CPU model, your decisions of 2026-12-18 (`5b958cc`, and the commit with this report, which records the ratios).
- The branch sits on `main` `232c694`. Rebase onto the latest `main` before merging.
- Built from `564c313` in the brief's order:
  1. paced progress;
  2. D3 and the settings;
  3. a stream per record;
  4. the known bugs;
  5. D4;
  6. the perf gate.
- The design changes, each with its source, are in the PR description under "Design changes in the N1 rebuild" (R1 to R36; R19 to R25 are the review fixes, R26 to R35 your decisions of 2026-12-17 and what followed from them, R36 D4 per CPU model). This report has:
  - the file-by-file changes;
  - the numbers;
  - the budget list;
  - the decision ledger.

## State

- **The review's F1 to F6 are fixed.** F1, F2, F4, F5 and F6 each have a test committed before the fix ("Review fixes"). F3 was fixed with your D2 decision (item 1 below).
- **Your seven decisions of 2026-12-17 are in** ("Your decisions of 2026-12-17").
- **The 8-peer stall was in our receiving code, and it is fixed** (item 4): the reassembler let 16 MiB of pieces go at once in the reader. The 8-peer p99 now overlaps plain picoquic's on both machines.
- **Every delay and goodput check of the perf gate passes**, in all five cases on both machines: quic-perf 50115141228 (`1dc4493`) and 50121328521 (`9c744a6`, the same stack code as the final head), which also passed the extras and the timed proofs.
- **Paced progress gets picoquic's 1 ms floor** (`9c744a6`): a bug against the approved rule, found from the packet counts. Its proof now fails without the floor (2,000 messages against a bound of 627) and passes with it (478 to 483, `7227c18`).
- **D4 is per CPU model** (your decisions of 2026-12-18, "D4").
  - A model × check is judged only where at least two recording runs on one head agree within 10%. It fails above +10% over their median.
  - Recorded from three runs on `5b958cc`: 16 of 51 pairs are judged, and 35 print only. Of those, 31 ran on their model in one recording run, and 4 Neoverse-N2 pairs have runs that disagree by 10.1% to 14.3%.
  - Under the old bound of 1.0, every ratio failed (1.005 to 1.83). The ratio depends on the CPU model as much as on the code.
- **On `5b958cc`:** ci 50227643144 and quic 50227642959 are green, and so are the three recording runs (quic-perf 50227670089, 50229659948 and 50231978194). The runs on the commit with this report are in the PR description.
- **Memory at 65,536 streams:** 81 to 83 MiB of growth, about 1.3 KB per stream across both ends.
- **Every ledger row is coded** except the "later" ones. Every coded row has a test, apart from three, said plainly in the ledger:
  - row 22 (the cap is gone, so nothing is left to test);
  - rows 33 and 34 (ECN and the send quantum are picoquic's defaults; no code sets them).
- **Nothing needs your decision.**

## Review fixes (N1-review.md, after `79f5698`)

The independent review of `79f5698` found six bugs. Five are fixed below, each with a test committed before its fix. F3 (the EF mark and the no-train setting applied to every connection) was fixed with your D2 decision: see item 1 of "Your decisions of 2026-12-17". Line numbers in this section are at `60b3c2e`; the ledger has them at the final head.

**F1 (blocking): use-after-free when an inbound link is closed or abandoned.**
- Cause: the upper stack's Close or Abandon retires the link. `teardown_retired` frees it once its connection has ended. picoquic deletes a server-side connection itself, one prepare later, and calls `on_event` from `picoquic_delete_path` with the freed `&link->binding`.
- Fix (`4598072`): `on_connection_end` (`link.cpp:154`) points the connection's callback at `default_binding` the moment the link lets go of it. Every path that ends a link's connection goes through it, so no path is left:
  - the close callback;
  - a stateless reset;
  - a network error (`loop.cpp:380` now calls it instead of setting the callback itself);
  - a replaced inbound connection (F6).
  - A Link is freed only in `teardown_retired`, and only once `link.cnx` is null. `shutdown()` frees picoquic before the links.
- Test: `quic: an inbound link the upper stack ends is freed safely before picoquic deletes its connection` (`basic_test.cpp:106`), with SUBCASEs closed and abandoned. It waits until the server's picoquic holds no connection and no retired link is left (`QuicTotals::connections`, `retired_links`, both new). It runs in the address and thread sanitizer jobs (filter `quic:*`).
- Red before the fix: quic 50079470275 on `fc06681`. ASan reported heap-use-after-free in `on_event` (`link.cpp:32`), called from `picoquic_delete_path` ← `picoquic_delete_cnx` ← `prepare_next_packet_ex` ← `send_pending`, on a Link freed in `teardown_retired`. TSan reported the same, and both `tests` jobs crashed (exit 139).

**F6: a replaced inbound connection was detached but never closed.**
- Fix (`4598072`): `bind_inbound` (`link.cpp:79-86`) ends the old connection through `on_connection_end` and closes it (`picoquic_close`). Before, keep-alives held it open for up to 30 s.
- Test: `quic: a peer that dials again with the same key replaces its inbound connection, and the old one is closed` (`basic_test.cpp:120`). A second stack with the same key dials the server. The server must be back to one connection well inside the 15 s idle time, and a record from the new stack must arrive.
- Not seen red: on `fc06681` the F1 crash ended the job first. On the old code the replaced connection is never closed, so it likely outlives the test's 10 s wait (the review traced up to 30 s).

**F2: latest-only datagrams waited behind bulk, and replaced values were sent.**
- Cause: datagrams kept picoquic's default priority 9; channel streams are 8, and the lower number goes first. A queued value was sent even after a newer one replaced it.
- Fix (`fa6804a`):
  - `picoquic_set_default_datagram_priority(quic, kDatagramPriority)` (`loop.cpp:185`), with `kDatagramPriority` 7 (`quic_impl.hpp:37`): between events (2) and the records' streams (8).
  - At the transport's take, `drop_released_datagrams` (`transmit.cpp:505`) drops every queued value the sender no longer holds. That is a value a newer one replaced, or one the receiver already handed up. It counts them in `datagrams_dropped`. The scheduler is the one source of truth for "replaced", so the transport keeps no second map of keys.
- Test: `quic fit: small latest-only values at 60 Hz pass a bulk record on the same link, and a replaced one is never sent` (`fit_test.cpp:332`). A 16 GiB record streams on channel 1. 120 values of 96 bytes go at 60 Hz on one latest-only key. The settings test now checks `datagram_priority == 7` (`fit_test.cpp:773`). Bounds, from first principles:
  - `fit.small_values.data_ahead`: at most 1,500 bytes of channel stream data are taken between a value's staging and its send. picoquic fills each packet from the highest priority with something ready, and 7 goes before 8. A value that does not fit the packet being filled goes in the next one, so at most the rest of one packet (MTU 1,500) goes ahead of it. New stat: `data_ahead_of_datagram_max_bytes`.
  - `fit.small_values.sent_after_replaced`, 0. A value handed up as the k-th was at least the k-th datagram sent. If k is above the sender's count when the value's successor was accepted, it was sent after it was replaced. Loss can hide a case but never makes one.
  - `fit.small_values.handed_up`, at least 90% of 120. The lossy pass drops 1% each way, so 90% is ten times that margin.
- Red before the fix: quic 50081255890 on `57f9c62`, on every pass and both machines. 12 to 95 MB of bulk was taken while a value waited, values were 140 to 220 ms late on plain, and 4 to 119 of 120 were sent after they were replaced.
- The proof passes with the fix in quic 50083951598 on `0ffa38b` (the F2 fix plus the F4/F5 proofs, which failed there as intended), every pass on both machines. 1,438 bytes at most went ahead of a value, none was sent after it was replaced, 117 to 120 of 120 were handed up, and the delay p50 was 1.1 ms on plain, 11 to 12 ms at rtt20 (half the round trip is 10 ms) and 12 ms on lossy.
- `datagrams_dropped` was 0 in every pass: once the priority was fixed, no value waited long enough to be replaced. The drop covers a value that the congestion window or the pacer holds back past its successor. No test forces that case.

**F4: receive memory was not bounded by the per-link budget.**
- Cause: every new record stream got the full first window, parked ones included, so with the reader stopped a link could hold records_per_link × window.
- Fix (`3596f5a`), deriving the window rather than enforcing a count:
  - `initial_window()` (`receive.cpp:66-72`) is now the smaller of the old share and `chunk_bytes_per_link / 2 / records_per_link`. The old floor of two packets no longer lifts it above that. The sender holds at most records_per_link records, each on its own stream, so the first windows together stay within the budget, and grants past the first window already come from it.
  - `checked()` (`quic_stack.cpp:22`) refuses at start any limits that would leave a record a first window under a preface plus one frame header and a byte (`kMinRecordWindow`, 72 bytes), so no configuration can stall a stream in its preface.
- Why derive rather than enforce: QUIC already enforces each stream's window, so the bound needs no new accounting. A count enforced by the receiver would also be tripped by reset streams it keeps until they are handed up.
- Assumes both ends run the same limits, as `sender_channel_slots` already does. Lowering `initial_max_streams_uni` to records_per_link + 2 would make QUIC enforce it against any peer, but 65,536 is your D1 decision, so it is unchanged.
- Effect: the test and bench limits keep their windows (256 KiB and 1 MiB: records_per_link 64 is four times the 16 slots there). The 65,536-stream proof's window becomes 255 bytes, which still carries each of its 64-byte records whole.
- Test: `quic fit: a stopped reader holds at most the link's credit budget whatever records_per_link is` (`fit_test.cpp:582`). It sends 256 records on 8 channels with records_per_link 256 and the reader stopped. One SUBCASE uses 250 KiB records (just under the old first window), the other 62 KiB (just under budget / records_per_link). Bound `fit.stopped_reader.held`: peak held ≤ `chunk_bytes_per_link / 2` (16 MiB). Before the fix the first case held 62.67 MiB (256 records × 250 KiB, under the 256 KiB window); the second held 15.54 MiB.
- Red before the fix: quic 50083951598 on `0ffa38b`, every pass on both machines.

**F5: an empty record or a reset marker could ride the previous record's stream.**
- Cause: `chunk_of` is 0 for an empty or voiding record, so it passed the zero-room check of a channel whose last stream was still fin-pending, and its frame went on that stream.
- Fix (`16453f3`), small: `LinkSender::head_fits` (`scheduler.cpp:353`). A record that has sent nothing needs room above zero even when its chunk is zero bytes. A record already in progress still passes with zero room, so a failed record's reset still reaches its own stalled stream at once. The loopback stack passes no room and is unchanged.
- Test: `quic fit: an empty record goes on a stream of its own, not on the stream of the record before it` (`fit_test.cpp:219`). A 1 MiB record, an empty one and another 1 MiB record on one channel must open three streams, and all three arrive.
- Red before the fix: quic 50083951598 on `0ffa38b`, every pass on both machines: `streams_opened=2`.

**CI on the review fixes' head `60b3c2e`:** ci 50084602184 and quic 50084602789, both green.

## Your decisions of 2026-12-17 (items 1 to 7)

All seven went in `0b3f466`. Items 4 and 6 took measurement rounds after it (`987a609`, `31800cb`, `1dc4493`, and the progress floor).

**1. D2 off, and F3 fixed.**
- `events_dscp` defaults to 0 (`quic_stack.hpp:59`). The setting stays.
- F3 is fixed rather than removed, because picoquic's public `picoquic_get_earliest_cnx_to_wake` names the connection that `picoquic_prepare_next_packet_ex` serves next:
  - with marking on, `send_pending` (`loop.cpp:475`) asks for that connection under the lock, after planning;
  - only if it has an event staged is the buffer cut to one packet, and that packet is marked when picoquic did serve that connection;
  - every other connection keeps its trains and goes unmarked.
- New link stats: `sends` and `marked_packets`.
- Tests:
  - the settings test now expects 0 (`fit_test.cpp:778`);
  - new: `quic fit: with event marking turned on, only the connection that has an event staged is marked, and the others keep their trains` (`fit_test.cpp:782`). One client holds a bulk link and an events link to two servers, with marking on. A 16 GiB record streams on the first while 400 events go every 2.5 ms on the second. The bulk link must have no marked packet and more packets than sends (trains), and the events link must have marked packets.
- Not seen red first: the old code marked every connection's packet whenever any link had an event staged, so the bulk link's `marked_packets` would have been above 0. This round had to carry all seven items, so no red run was spent on it.

**2. Like with like.**
- `rt_picoquic.c` takes `--train`, `--max-ack-delay-us` and `--pmtud required` (which also sets the MTU ceiling to 1,500, as ours).
- `run.py` passes one list, `PICOQUIC_AS_OURS` (`run.py:26`), everywhere plain picoquic runs: the perf gate (`gate_raw`), D4 and the tracked reference rows (`run_reference`, also used by `queue.py` and `d1check.py`).
  - BBR with option R, trains on, `max_ack_delay` 1 ms, PMTUD required, 32 MiB socket buffers, and our windows (64 MiB per stream, 128 MiB per connection).
- Both sides print the settings they ran with:
  - plain picoquic in its `RESULT` and `RECEIVER` lines (`settings`);
  - ours in every bench result (`settings`), read from picoquic when the connection comes up (`read_settings`, `transmit.cpp:101`; before, only the probe read them).
  - The perf gate keeps both in each round's figures.

**3. One header per record stream** (a wire-format change).
- A record's stream now carries its preface, one record header, and then the record's bytes raw to FIN.
  - The record header is the first frame's fields without a length (`put_record_header`, `wire.cpp:223`). The receiver takes the length as what is left of the record (`get_record_header`, `wire.cpp:227`).
  - There is no per-unit "continued" header any more. Before, it was 3 bytes on every send unit of up to 1,200 bytes after the first.
  - An in-band reset is a record header with the reset flag. What was staged of the record is dropped first (`keep_preface_only`).
- The events stream keeps its first and continued frames.
- The receiver treats bytes past the record's end (`receive.cpp:360`) and a FIN before it (`quic_stack.cpp:398`) as protocol violations.
- Tests:
  - new: `wire: a record's stream carries one header, which names the record and what is left of it` (`wire_test.cpp:167`): fresh, resumed, latest-only, wide, empty and reset records;
  - new: `wire: a record header with a frame's flags, or an offset past its record, is invalid` (`:211`);
  - the empty-record test now bounds the framing: three streams carrying 2 MiB of records may add at most three prefaces and three headers (`fit_test.cpp:220`).
- The goodput gap it was for is gone: every goodput check passes on `1dc4493`, Wi-Fi and the 8-peer LAN included.

**4. The 8-peer stall: it was in our receiving code, and it is fixed (`31800cb`).**
- The measurement (`987a609`): each event is stamped when the receiver's network thread takes it from picoquic, and the gate splits each link's delay at the stamp. Before the stamp is the senders, the link and picoquic; after it is our receiving process.
- On `987a609` (quic-perf 50099225414) the excess p99 sat after the stamp:
  - after-stamp p99 0.3 to 4.7 ms on x64 and 5.7 to 11.0 ms on arm64, against plain picoquic's whole p99 of 4.0 to 4.9 ms;
  - the reader's longest receive call was 13 to 22 ms, with 6 to 8 calls over 5 ms in every round, one per link;
  - with one link, the one long call (3.7 to 3.9 ms) came 143 ms into the bulk, when 16 MiB had arrived at line rate.
- Cause: the reassembler (`core/src/net/reassembly.cpp`) held a bulk record's pieces until the record outgrew the per-channel limit (16 MiB in the bench), then let them all go at once, in the reader: about 14,000 pieces with three frees each, against the allocator the network thread also uses. Every event behind that call waited its length.
- Fix: a record whose declared size can never fit the per-channel limit streams from its first chunk (`open_record`), so nothing is held and let go at once. A record that fits is held as before.
- Test: `a record too large for the piece limit holds nothing from its first chunk` (`net_reassembly_test.cpp:321`).
- After, on `31800cb` (quic-perf 50108818996):
  - no receive call over 5 ms in any round; the longest was 0.04 to 2.9 ms;
  - after-stamp p99 0.11 to 0.14 ms in every round;
  - steady p99 x64 5.213 [4.273–7.456] against plain picoquic's 5.377 [4.742–6.819], arm64 4.573 [4.035–5.096] against 4.317 [3.993–4.667]: both overlap, and the check passes on both machines.
- What is left is before the stamp: 4 to 7 ms of the p99, the size of plain picoquic's whole p99. That is the senders and the shared link: eight senders share two CPUs.

**5. The gate: 7 rounds a side, with a tolerance.**
- `budgets.GATE_ROUNDS = 7`. With 7 rounds a side, two equal stacks fail one check 1 time in 3,432, against 1 in 252 with 5.
- Ours may trail plain picoquic by 0.1 ms on the event p50 added and the steady p99, and by 1% on goodput. A check fails only when ours's whole range lies past plain picoquic's range moved by that much (`judge_against`, `budgets.py:430`).
- The reason is recorded in `budgets.py` (`GATE_TOLERANCE_REASON`): "our layer does real work per record that the plain test program skips; a gap this size cannot be felt (user, 2026-12-17)".
- On `1dc4493` one check uses the tolerance: x64 50 Mbit/s event p50, 0.904 [0.859–0.991] against 0.648 [0.598–0.821] ms.

**6. D4 covers both ends.**
- `perf.gate.<case>.rx_cpu_ratio` and `tx_cpu_ratio` are now performance checks in every gate case, the LAN line-rate cases included. They were at most 1.0 until your decisions of 2026-12-18 made D4 per CPU model ("D4").
- Each is the ratio of the medians of the 7 rounds (`cpu_verdict`, `perf.py:30`), as the shaped D4 rows are:
  - rx: our receiving network thread's CPU per KiB against plain picoquic's receiver process;
  - tx: our senders' network threads against plain picoquic's sender processes.
- Profile: a new `gate-profile` job samples the receiver's CPUs and the senders' CPUs with `perf` mid-bulk on the LAN, 8-peer LAN and 50 Mbit/s cases, one round of each stack. It is a profile, never a verdict. It also splits out interrupt work (`handle_softirqs`): the runners have no IRQ time accounting, so packet interrupts land on whichever thread is running.
- What the profiles found and what was fixed:
  - the reassembler's mass release (item 4), `31800cb`;
  - the reader's receive call woke the network thread every time, `31800cb`: now only for a record that ended, progress due before the loop's own wake, or a stream whose peer used half its window;
  - every publish copied the socket names, `31800cb`: now only when the sockets change;
  - a received chunk is now one allocation (`make_shared_for_overwrite`), `31800cb`;
  - futex waits on the stack's lock at 8 peers, 5.5% of the receiver: the lock now spins briefly before it sleeps, as glibc's adaptive mutexes do (`SpinningMutex`, `quic_impl.hpp:57`), `1dc4493`. Futex is 1.7 to 1.8% on x64 after;
  - two clock reads around every source read on the sender, 3.6 to 6.2% against plain picoquic's 1.6 to 2.0%: now one pair per read, `1dc4493`;
  - progress sent about every 0.13 ms on the LAN, the missing 1 ms floor: fixed in `9c744a6` (ledger row 28).
- What the profiles show is left:
  - receiver: our copy of each chunk out of picoquic (3.5 to 8%; plain picoquic's test program discards the bytes), and interrupt work on the LAN at 2 to 9% against plain picoquic's 1 to 3%;
  - sender: staging each send unit (10 to 18%), and interrupt work on the LAN at 24 to 38% against plain picoquic's 21 to 34%, about the same share on both stacks.
- The ratios, and how they are judged now, are in "D4" below.

**7. The budget list is approved as you listed it.** `budgets.py` renders it under "Approved by the user as listed (2026-12-17)". The rows added since are the five for items 2, 5 and 6, each from your decisions of the same day. Since then:
- one bound was tightened, never loosened: `fit.progress.paced` now carries picoquic's 1 ms floor;
- D4's two rows changed by your decisions of 2026-12-18: per CPU model, judged only where the record agrees.

## Needs your decision

Nothing.

## CI run ids

On the commit with this report (the recorded ratios and the agreement rule): ci, quic and a full quic-perf, listed in the PR description.

On `5b958cc` (D4 per CPU model):
- ci 50227643144 and quic 50227642959, green;
- quic-perf 50227670089, 50229659948 and 50231978194 (gate and shaped), green: the recording runs. D4 printed only, as nothing was recorded yet.

On `7227c18` (the progress proof reads like a busy reader):
- quic 50124047561, green: 478 to 483 progress messages;
- ci 50124047618, green after its `compositor` job was rerun: the first attempt failed downloading libdrm from dri.freedesktop.org, before any of our code ran;
- red without the floor: quic 50124040273, on a throwaway branch (since deleted) with the floor taken out: 2,000 messages against a bound of 627 in all four plain-profile jobs.

On `9c744a6` (the progress floor):
- ci 50121307204 and quic 50121307159, green. The proof's first version could not fail yet: 1,999 messages against 2,666;
- quic-perf 50121328521 (full): every delay and goodput check, the extras and the timed proofs pass. D4 failed against the old bound of 1.0, replaced the next day.

On `1dc4493`:
- ci 50115133496 and quic 50115133625, green;
- quic-perf 50115141228 (gate, gate-profile, shaped): every delay and goodput check passes; D4 fails.

On `31800cb`:
- quic 50108777411, green;
- ci 50108777453: the reassembly total-limit test failed on linux, sanitizers and macos (`0 == 90`): its 20-byte record now streamed from its first chunk. Fixed in `1dc4493`;
- quic-perf 50108818996: every delay and goodput check passes; D4 fails.

On `987a609`: ci 50099225391 and quic 50099225493, green; quic-perf 50099225414, the stamp measurement (item 4), red on D4 and the 8-peer p99.

On `0b3f466`: quic 50091705212, green; ci 50091705304 failed only its `comments` job, fixed in `987a609`; quic-perf 50091705240, red, superseded by the next rounds.

On the review fixes: ci 50084602184 and quic 50084602789 on `60b3c2e`, green. The red runs before each fix are under "Review fixes".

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

**Your decisions of 2026-12-17 (`0b3f466`), the measurement round (`987a609`) and the costs found (`31800cb`)**
- `core/src/net/quic/loop.cpp`:
  - `send_pending` marks only the connection picoquic serves next when it has an event staged, and only then cuts the buffer to one packet (F3, item 1);
  - `step` publishes the time the loop next wakes by itself (`loop_wake_us`), and the loop's CPU clock is noted once (`note_loop_clock`) for `totals()` to read from outside;
  - `run` keeps the thread's CPU time when the loop ends.
- `core/src/net/quic/transmit.cpp`: a record's stream gets one record header, then raw bytes to FIN (item 3); `read_settings` reads the connection's settings when it comes up (item 2).
- `core/src/net/quic/wire.cpp`, `core/include/davinci/net/wire.hpp`: `put_record_header` / `get_record_header` (item 3).
- `core/src/net/quic/receive.cpp`:
  - a record stream's one header, and bytes past the record's end, are read and checked (item 3);
  - an event's chunk is stamped when the network thread takes it from picoquic (item 4, bench only);
  - `credit_wanted` and `events_window`; a received chunk is one allocation (`make_shared_for_overwrite`).
- `core/src/net/quic/quic_stack.cpp`:
  - `receive` wakes the network thread only for a record that ended, progress due before the loop's own wake, or a stream whose peer used half its window;
  - `totals` reads the loop's CPU clock from outside; a publish copies socket names only when the sockets change;
  - a FIN before a record's end is a protocol violation (item 3).
- `core/src/net/quic/quic_impl.hpp`: the state for the above; `RxChunk::slab` is `shared_ptr<std::byte[]>`.
- `core/include/davinci/net/quic/quic_stack.hpp`: `events_dscp` defaults to 0 (item 1); `loop_cpu_ns` is read when the totals are taken; new link stats `sends`, `marked_packets`.
- `core/include/davinci/net/quic/quic_testing.hpp`: `EventStamp`, `LoopBusy`, `QuicStackTesting::stamps` (item 4, bench only).
- `core/src/net/reassembly.cpp`, `core/include/davinci/net/reassembly.hpp`: a record too large for the piece limit streams from its first chunk (item 4).
- `tests/quic/fit_test.cpp`: the marking proof (item 1), the settings proof expects DSCP 0 and 0, the empty-record proof bounds the framing (item 3).
- `tests/quic/wire_test.cpp`: the record header round trips and its invalid forms (item 3).
- `tests/net_reassembly_test.cpp`: a record too large for the piece limit holds nothing from its first chunk (item 4).
- `bench/quic/budgets.py`: `GATE_ROUNDS = 7`, the tolerance and its reason, `judge_against` with the tolerance, the rx and tx CPU rows as performance checks (items 5, 6), the approval line (item 7).
- `bench/quic/perf.py`: the gate's CPU verdicts from the medians; `gate-profile` records every CPU from launch to exit and prints each thread by object and by function, own time and with callees, and each side's interrupt work.
- `bench/quic/run.py`: `PICOQUIC_AS_OURS` everywhere plain picoquic runs (item 2); the gate's figures carry the stamp split, the reader's figures and the CPU timelines; `record_cpus` / `stop_recording`.
- `bench/quic/quic_bench.cpp`: the stamp split (item 4); the reader's longest pass and receive call; CPU timelines every 250 ms on both sides; the sender's CPU counted to the receiver's word that it has every byte, as plain picoquic's sender counts, with the settle second reported apart (`settle_cpu_ns`).
- `bench/quic/reference/rt_picoquic.c`: `--train`, `--max-ack-delay-us`, `--pmtud required` (item 2); CPU timelines on both sides.
- `.github/workflows/quic-perf.yml`: the `gate-profile` job (frame pointers, LAN 1 and 8 peers and 50 Mbit/s, both machines); a dispatch can name the jobs to run (`only`).

**The second profile round (`1dc4493`)**
- `core/src/net/quic/quic_impl.hpp`: `SpinningMutex`, the stack's lock, tries 100 times before it sleeps (glibc's adaptive-mutex spin count); `cpu_relax`.
- `core/src/net/quic/transmit.cpp`: the reader times each source read once (`UnlockedReader::read`, `read_unlocked`), and the pick reads that time instead of timing itself.
- `core/src/net/quic/receive.cpp`, `core/src/net/quic/link.cpp`: `send_control` and `grant_credit` take the per-link pass's time.
- `bench/quic/reference/rt_picoquic.c`, `bench/quic/run.py`: each receiver's packets sent (plain picoquic's from its path counters), with ours' progress messages.
- `tests/net_reassembly_test.cpp`: the total-limit test's records now fit a channel's limit, so it still tests the total.

**The progress floor (`9c744a6`) and its proof (`7227c18`)**
- `core/src/net/quic/quic_impl.hpp`: `kAckDelayMinUs` (picoquic's `PICOQUIC_ACK_DELAY_MIN`) and `Link::progress_floor_us`.
- `core/src/net/quic/transmit.cpp`: `read_settings` takes the min_ack_delay this end announced (`picoquic_get_transport_parameters`).
- `core/src/net/quic/receive.cpp`: `progress_due_us` is at least that floor.
- `tests/quic/fit_test.cpp`, `tests/quic/profiles.py`, `bench/quic/budgets.py`: the paced-progress proof sends four records a millisecond and its bound carries the floor; the proof is renamed.
  - `7227c18`: the proof reads every 0.1 ms in a loop of its own, like a busy reader, so it fails without the floor.

**D4 per CPU model (`5b958cc` and the commit with this report)**
- `bench/quic/budgets.py`: `CPU_MARGIN` (10%), `CPU_BASELINES`, `CPU_BOUND` and `D4_RULE`; the D4 rows judge against the recorded ratio (`aggregate="baseline"`); the old at-most-1.0 rows are gone.
- `bench/quic/perf.py`: each job prints its CPU model, and its JSON carries the model, the head and the run id. `cpu_verdict` judges against the same model's recorded ratio, or prints the reason it is not judged. `cpu_table` prints every D4 ratio beside its recorded one.
- `bench/quic/cpu_baselines.py` (new): `model_key` (case and whitespace), `recorded` (the ratio, or the reason none), `judged` (at least two runs within 10%: their median), and `record`, which writes the file from the perf JSON of runs on one head.
- `bench/quic/cpu_baselines.json` (new): the recorded ratios, from quic-perf 50227670089, 50229659948 and 50231978194 on `5b958cc`.

## D4: network-thread CPU against plain picoquic

**The rule (your decisions of 2026-12-18): no regression per CPU model, judged only where the record agrees.**
- Every ratio is computed as before. It is our network thread's CPU per KiB over plain picoquic's, both running with our picoquic settings on the same job, as the ratio of the medians:
  - `perf.gate.<case>.rx_cpu_ratio`: the receiver, 7 rounds;
  - `perf.gate.<case>.tx_cpu_ratio`: the senders, 7 rounds;
  - `perf.<shaped row>.cpu_ratio`: the sender, 5 rounds. The shaped rows measure only the sending side, as before.
- Each job prints its CPU model: lscpu "Model name", the x64 name, or `Neoverse-N2` / `Neoverse-V3` on arm64.
  - Names are compared case-insensitively with whitespace collapsed (`model_key`). The runners report some Intel models in capitals ("INTEL(R) XEON(R) PLATINUM 8573C") and others not, so each spelling of a model is the same model.
- A CPU model × check is judged only when at least two recording runs on one head agree within 10%, (max − min) / min. Its recorded ratio is their median, and a ratio more than 10% above it fails the job.
- Every other pair is printed and never fails, with one of four reasons: "new CPU model" (no recording run drew the model), "no recording run on this check" (runs drew the model, but none recorded this check on it), "one recording run", or "recording runs disagree by N%".
- Every run prints a table with each ratio, its recorded ratio, the change and the result.
- The margin stays 10% and the rounds stay 7. The delay and goodput checks are unchanged, and the absolute µs/KiB figures are still printed.
- Code: `CPU_MARGIN`, `CPU_BASELINES`, `D4_RULE` and the D4 rows in `budgets.py`; `cpu_verdict` and `cpu_table` in `perf.py`; `model_key`, `recorded`, `judged` and `record` in `cpu_baselines.py`.
- Recording uses `cpu_baselines.py --record <perf JSON of the gate and shaped jobs>`. It takes runs on one head only and writes every pair: its ratio in each run, its recorded ratio if judged, and the reason.

**Why a fixed bound did not fit: plain picoquic's own cost depends on the CPU model.**
- The LAN senders' ratio was 1.21 on an EPYC 7763 (quic-perf 50115141228, `1dc4493`) and 1.69 on a Xeon 6975P-C (50121328521, `9c744a6`). The only change between the two is the progress floor, which takes work off our senders, not on.
- The recording runs show the same split on one head: 1.65 and 1.66 on the Xeon 6975P-C, 1.40 on an EPYC 9V45.
- Most of the difference is the reference getting cheaper. Plain picoquic's senders fell from 6.73 to 3.78 µs/KiB (−44%), ours from 8.11 to 6.40 (−21%). On the receiving side the two moved together: 1.10 and 1.07.

**D4 on `9c744a6`** (quic-perf 50121328521, the progress floor; the same stack code as the final head). Ratio of the medians, with the job's CPU model:

| Case | x64 rx | x64 tx | x64 CPU | arm64 rx | arm64 tx | arm64 CPU |
|---|---|---|---|---|---|---|
| Wi-Fi | 1.343 | 1.371 | Xeon 6975P-C | 1.093 | 1.340 | Neoverse-N2 |
| LAN, 1 peer | 1.070 | 1.692 | Xeon 6975P-C | 1.197 | 1.666 | Neoverse-N2 |
| LAN, 8 peers | 1.110 | 1.591 | EPYC 9V74 | 1.228 | 1.574 | Neoverse-V3 |
| 50 Mbit/s × 50 ms | 1.263 | 1.181 | EPYC 7763 | 1.137 | 1.243 | Neoverse-V3 |
| 200 Mbit/s × 150 ms | 1.085 | 1.236 | Xeon 6975P-C | 1.121 | 1.240 | Neoverse-V3 |

| Shaped row (tx) | x64 | x64 CPU | arm64 | arm64 CPU |
|---|---|---|---|---|
| 50 Mbit/s, 10 ms | 1.192 | Xeon 6975P-C | 1.267 | Neoverse-N2 |
| 50 Mbit/s, 50 ms | 1.142 | Xeon 6975P-C | 1.195 | Neoverse-N2 |
| 50 Mbit/s, 150 ms | 1.150 | EPYC 9V74 | 1.258 | Neoverse-N2 |

**Same-model noise.** The same stack code ran in four runs: quic-perf 50121328521 on `9c744a6` and the three recording runs on `5b958cc`. 30 model × check pairs ran on one CPU model in two or more of them:
- x64 models: within 4.0% (12 pairs);
- Neoverse-V3: within 5.7% (5 pairs);
- Neoverse-N2: 2.4% to 14.5% (13 pairs). Four are past 10%, all on N2: LAN 1-peer senders 14.5%, 50 Mbit/s receiver 14.3%, Wi-Fi receiver 13.0%, 50 Mbit/s senders 10.5%. N2's rounds also scatter inside one run: the LAN senders' 7 rounds went from 1.38 to 1.77 in one job.

| CPU model | Check | Ratio in each run (run) | Spread |
|---|---|---|---|
| AMD EPYC 9V74 80-Core Processor | gate.far200.rx | 1.036 (50227670089), 1.029 (50229659948) | 0.7% |
| Neoverse-N2 | gate.far200.rx | 1.270 (50227670089), 1.170 (50229659948), 1.227 (50231978194) | 8.5% |
| AMD EPYC 9V74 80-Core Processor | gate.far200.tx | 1.209 (50227670089), 1.216 (50229659948) | 0.6% |
| Neoverse-N2 | gate.far200.tx | 1.345 (50227670089), 1.276 (50229659948), 1.324 (50231978194) | 5.4% |
| Intel(R) Xeon(R) 6975P-C | gate.lan1g.rx | 1.070 (50121328521), 1.075 (50227670089), 1.057 (50229659948) | 1.7% |
| Neoverse-N2 | gate.lan1g.rx | 1.197 (50121328521), 1.253 (50227670089), 1.222 (50229659948), 1.172 (50231978194) | 7.0% |
| Intel(R) Xeon(R) 6975P-C | gate.lan1g.tx | 1.692 (50121328521), 1.655 (50227670089), 1.660 (50229659948) | 2.2% |
| Neoverse-N2 | gate.lan1g.tx | 1.666 (50121328521), 1.455 (50227670089), 1.643 (50229659948), 1.513 (50231978194) | **14.5%** |
| AMD EPYC 9V74 80-Core Processor | gate.lan1g_8peers.rx | 1.110 (50121328521), 1.096 (50227670089) | 1.3% |
| Neoverse-N2 | gate.lan1g_8peers.rx | 1.322 (50227670089), 1.291 (50231978194) | 2.4% |
| Neoverse-V3 | gate.lan1g_8peers.rx | 1.228 (50121328521), 1.219 (50229659948) | 0.7% |
| AMD EPYC 9V74 80-Core Processor | gate.lan1g_8peers.tx | 1.591 (50121328521), 1.564 (50227670089) | 1.8% |
| Neoverse-N2 | gate.lan1g_8peers.tx | 1.554 (50227670089), 1.624 (50231978194) | 4.5% |
| Neoverse-V3 | gate.lan1g_8peers.tx | 1.574 (50121328521), 1.590 (50229659948) | 1.0% |
| AMD EPYC 7763 64-Core Processor | gate.net50.rx | 1.263 (50121328521), 1.271 (50227670089) | 0.6% |
| Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz | gate.net50.rx | 1.099 (50229659948), 1.133 (50231978194) | 3.1% |
| Neoverse-N2 | gate.net50.rx | 1.056 (50229659948), 1.207 (50231978194) | **14.3%** |
| Neoverse-V3 | gate.net50.rx | 1.137 (50121328521), 1.135 (50227670089) | 0.1% |
| AMD EPYC 7763 64-Core Processor | gate.net50.tx | 1.181 (50121328521), 1.172 (50227670089) | 0.8% |
| Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz | gate.net50.tx | 1.086 (50229659948), 1.126 (50231978194) | 3.7% |
| Neoverse-N2 | gate.net50.tx | 1.242 (50229659948), 1.372 (50231978194) | **10.5%** |
| Neoverse-V3 | gate.net50.tx | 1.243 (50121328521), 1.313 (50227670089) | 5.7% |
| Neoverse-N2 | gate.wifi.rx | 1.093 (50121328521), 1.121 (50227670089), 1.235 (50229659948), 1.194 (50231978194) | **13.0%** |
| Neoverse-N2 | gate.wifi.tx | 1.340 (50121328521), 1.337 (50227670089), 1.313 (50229659948), 1.377 (50231978194) | 4.8% |
| Intel(R) Xeon(R) 6975P-C | shaped50_rtt10.tx | 1.192 (50121328521), 1.240 (50231978194) | 4.0% |
| Neoverse-N2 | shaped50_rtt10.tx | 1.267 (50121328521), 1.218 (50229659948), 1.223 (50231978194) | 4.1% |
| Neoverse-N2 | shaped50_rtt150.tx | 1.258 (50121328521), 1.312 (50227670089), 1.267 (50229659948), 1.331 (50231978194) | 5.9% |
| AMD EPYC 9V74 80-Core Processor | shaped50_rtt50.tx | 1.098 (50227670089), 1.106 (50229659948) | 0.8% |
| Neoverse-N2 | shaped50_rtt50.tx | 1.195 (50121328521), 1.260 (50229659948) | 5.4% |
| Neoverse-V3 | shaped50_rtt50.tx | 1.204 (50227670089), 1.196 (50231978194) | 0.7% |

**The recorded ratios** (`bench/quic/cpu_baselines.json`). Recorded from quic-perf 50227670089, 50229659948 and 50231978194, all on `5b958cc` (the stack code is final there; 50121328521 is on another head, so it is not in the record). The file names the runs and the head. 51 model × check pairs on 8 CPU models:
- **16 are judged**: two or three recording runs agree within 10%;
- **35 print only**: 31 ran on their model in one recording run, and 4, all on Neoverse-N2, have recording runs that disagree by more than 10%.
- A CPU model none of the three runs drew prints "new CPU model"; a check the runs never recorded on a model they did draw prints "no recording run on this check".
- The record uses only the three runs on `5b958cc`, so a spread here can differ from the noise table above, which adds 50121328521.

Judged:

| CPU model | Check | Ratio in each run (run) | Recorded (median) | Runs agree within |
|---|---|---|---|---|
| AMD EPYC 9V74 80-Core Processor | far200.rx | 1.0362 (50227670089), 1.0292 (50229659948) | 1.0327 | 0.7% |
| Neoverse-N2 | far200.rx | 1.2696 (50227670089), 1.1701 (50229659948), 1.2266 (50231978194) | 1.2266 | 8.5% |
| AMD EPYC 9V74 80-Core Processor | far200.tx | 1.2086 (50227670089), 1.2159 (50229659948) | 1.2123 | 0.6% |
| Neoverse-N2 | far200.tx | 1.3448 (50227670089), 1.2757 (50229659948), 1.3238 (50231978194) | 1.3238 | 5.4% |
| Intel(R) Xeon(R) 6975P-C | lan1g.rx | 1.0754 (50227670089), 1.057 (50229659948) | 1.0662 | 1.7% |
| Neoverse-N2 | lan1g.rx | 1.2533 (50227670089), 1.2221 (50229659948), 1.1717 (50231978194) | 1.2221 | 7.0% |
| Intel(R) Xeon(R) 6975P-C | lan1g.tx | 1.6546 (50227670089), 1.6597 (50229659948) | 1.6572 | 0.3% |
| Neoverse-N2 | lan1g_8peers.rx | 1.3218 (50227670089), 1.2913 (50231978194) | 1.3066 | 2.4% |
| Neoverse-N2 | lan1g_8peers.tx | 1.5542 (50227670089), 1.6236 (50231978194) | 1.5889 | 4.5% |
| Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz | net50.rx | 1.0991 (50229659948), 1.1327 (50231978194) | 1.1159 | 3.1% |
| Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz | net50.tx | 1.0863 (50229659948), 1.1261 (50231978194) | 1.1062 | 3.7% |
| Neoverse-N2 | shaped50_rtt10.tx | 1.2175 (50229659948), 1.2229 (50231978194) | 1.2202 | 0.4% |
| Neoverse-N2 | shaped50_rtt150.tx | 1.3118 (50227670089), 1.267 (50229659948), 1.3312 (50231978194) | 1.3118 | 5.1% |
| AMD EPYC 9V74 80-Core Processor | shaped50_rtt50.tx | 1.0978 (50227670089), 1.1062 (50229659948) | 1.102 | 0.8% |
| Neoverse-V3 | shaped50_rtt50.tx | 1.2038 (50227670089), 1.1956 (50231978194) | 1.1997 | 0.7% |
| Neoverse-N2 | wifi.tx | 1.3366 (50227670089), 1.3132 (50229659948), 1.3765 (50231978194) | 1.3366 | 4.8% |

Printed only:

| CPU model | Check | Ratio in each run (run) | Printed only because |
|---|---|---|---|
| Neoverse-N2 | lan1g.tx | 1.4554 (50227670089), 1.6434 (50229659948), 1.5126 (50231978194) | recording runs disagree by 12.9% |
| Neoverse-N2 | net50.rx | 1.0561 (50229659948), 1.2072 (50231978194) | recording runs disagree by 14.3% |
| Neoverse-N2 | net50.tx | 1.242 (50229659948), 1.3722 (50231978194) | recording runs disagree by 10.5% |
| Neoverse-N2 | wifi.rx | 1.1213 (50227670089), 1.2349 (50229659948), 1.1941 (50231978194) | recording runs disagree by 10.1% |
| AMD EPYC 9V45 96-Core Processor | far200.rx | 1.0349 (50231978194) | one recording run |
| AMD EPYC 9V45 96-Core Processor | far200.tx | 1.2057 (50231978194) | one recording run |
| AMD EPYC 9V45 96-Core Processor | lan1g.rx | 1.0051 (50231978194) | one recording run |
| AMD EPYC 9V45 96-Core Processor | lan1g.tx | 1.4004 (50231978194) | one recording run |
| AMD EPYC 9V45 96-Core Processor | lan1g_8peers.rx | 1.0663 (50229659948) | one recording run |
| AMD EPYC 9V74 80-Core Processor | lan1g_8peers.rx | 1.0956 (50227670089) | one recording run |
| INTEL(R) XEON(R) PLATINUM 8573C | lan1g_8peers.rx | 1.2665 (50231978194) | one recording run |
| Neoverse-V3 | lan1g_8peers.rx | 1.2189 (50229659948) | one recording run |
| AMD EPYC 9V45 96-Core Processor | lan1g_8peers.tx | 1.7347 (50229659948) | one recording run |
| AMD EPYC 9V74 80-Core Processor | lan1g_8peers.tx | 1.5639 (50227670089) | one recording run |
| INTEL(R) XEON(R) PLATINUM 8573C | lan1g_8peers.tx | 1.6995 (50231978194) | one recording run |
| Neoverse-V3 | lan1g_8peers.tx | 1.5904 (50229659948) | one recording run |
| AMD EPYC 7763 64-Core Processor | net50.rx | 1.2708 (50227670089) | one recording run |
| Neoverse-V3 | net50.rx | 1.1349 (50227670089) | one recording run |
| AMD EPYC 7763 64-Core Processor | net50.tx | 1.1717 (50227670089) | one recording run |
| Neoverse-V3 | net50.tx | 1.3133 (50227670089) | one recording run |
| AMD EPYC 7763 64-Core Processor | shaped50_rtt10.tx | 1.1613 (50227670089) | one recording run |
| AMD EPYC 9V74 80-Core Processor | shaped50_rtt10.tx | 1.1426 (50229659948) | one recording run |
| Intel(R) Xeon(R) 6975P-C | shaped50_rtt10.tx | 1.2395 (50231978194) | one recording run |
| Neoverse-V3 | shaped50_rtt10.tx | 1.1795 (50227670089) | one recording run |
| AMD EPYC 7763 64-Core Processor | shaped50_rtt150.tx | 1.146 (50231978194) | one recording run |
| AMD EPYC 9V45 96-Core Processor | shaped50_rtt150.tx | 1.0787 (50227670089) | one recording run |
| Intel(R) Xeon(R) 6975P-C | shaped50_rtt150.tx | 1.3393 (50229659948) | one recording run |
| AMD EPYC 9V45 96-Core Processor | shaped50_rtt50.tx | 1.0658 (50231978194) | one recording run |
| Neoverse-N2 | shaped50_rtt50.tx | 1.2602 (50229659948) | one recording run |
| AMD EPYC 9V45 96-Core Processor | wifi.rx | 1.1189 (50231978194) | one recording run |
| AMD EPYC 9V74 80-Core Processor | wifi.rx | 1.1427 (50227670089) | one recording run |
| INTEL(R) XEON(R) PLATINUM 8573C | wifi.rx | 1.2188 (50229659948) | one recording run |
| AMD EPYC 9V45 96-Core Processor | wifi.tx | 1.1856 (50231978194) | one recording run |
| AMD EPYC 9V74 80-Core Processor | wifi.tx | 1.2565 (50227670089) | one recording run |
| INTEL(R) XEON(R) PLATINUM 8573C | wifi.tx | 1.285 (50229659948) | one recording run |

**The profile** (`gate-profile`, quic-perf 50115141228 on `1dc4493`): the interrupt split, and each stack's own time with interrupt work taken out (`own`), against plain picoquic.

| Case | Machine | rx interrupt, ours / plain | rx own | tx interrupt, ours / plain | tx own |
|---|---|---|---|---|---|
| LAN, 1 peer | x64 | 1.7% / 1.1% | 1.00 | 37.5% / 33.9% | 1.83 |
| LAN, 1 peer | arm64 | 3.5% / 1.7% | 1.22 | 32.4% / 27.1% | 1.49 |
| LAN, 8 peers | x64 | 4.8% / 1.7% | 1.13 | 25.6% / 21.5% | 1.66 |
| LAN, 8 peers | arm64 | 9.2% / 3.2% | 1.33 | 23.8% / 21.4% | 1.71 |
| 50 Mbit/s | x64 | 0.1% / 0.1% | 1.04 | 1.8% / 3.9% | 1.14 |
| 50 Mbit/s | arm64 | 0.2% / 0.2% | 1.19 | 1.7% / 2.1% | 1.35 |

The profile is one round of each stack, so its ratios are not the gate's. What is in it is under item 6.

**Packets the receiver sends** (the gate's `receiver_packets`, the first two rounds of each stack):

| Case | Before the floor (`1dc4493`): ours, progress | After the floor (`9c744a6`): ours, progress | Plain picoquic |
|---|---|---|---|
| LAN, 1 peer | 43.6k to 50.0k, 22.2k to 27.1k | 32.7k to 33.0k, 9.4k to 9.6k | 24.9k to 25.0k |
| LAN, 8 peers | 108.6k to 109.5k, 65.2k to 66.3k | 105.0k to 117.5k, 56.8k to 64.3k | 53.6k to 58.1k |
| Wi-Fi | 24.5k to 26.0k, 10.0k to 10.3k | 24.9k to 27.4k, 10.0k to 11.1k | 21.4k to 22.9k |
| 50 Mbit/s | 5.4k, 2.8k | 5.4k, 2.8k | 5.5k to 5.6k |
| 200 Mbit/s | 10.9k to 13.6k, 5.0k | 9.9k to 13.6k, 5.0k | 11.4k to 13.8k |

- The floor took a third off the single-peer LAN receiver's packets.
- With eight peers, each link already sent about one progress message a millisecond, because the loaded round trip put RTT / 4 near 1 ms. So their count barely moved, and our receiver still sends about twice plain picoquic's packets there.
- What is left over plain picoquic is about one progress packet a millisecond per link. It goes as its own packet rather than riding picoquic's acknowledgements.

**The paced-progress proof** (`quic fit: progress goes at most once per picoquic acknowledgement delay…`):
- Its first version polled once a millisecond, so it could not fail without the floor: 1,999 messages against a bound of 2,666 on loopback (quic 50121307159).
- It now sends four records a millisecond and reads every 0.1 ms (`7227c18`):
  - without the floor: 2,000 messages against a bound of 627, red in all four plain-profile jobs (quic 50124040273, a throwaway branch);
  - with it: 478 to 483 messages (quic 50124047561).

## The perf gate

How it runs:
- One receiving `QuicStack` holds every connection, as on the node. Each peer is its own client process. Plain picoquic runs the same layout, with one receiver process holding every connection, and with our picoquic settings (item 2).
- The two stacks take turns, 7 rounds, with the order flipped each round.
- Fail rule: ours is worse on event p50 (added over each link's baseline), on absolute steady p99 of the worst link, or on goodput, and ours's whole [min, max] range lies past plain picoquic's range moved by the tolerance: 0.1 ms on delay, 1% on goodput (item 5).
- `links_done` and `connect_errors` must hold in every round, and D4's two ratios are checked in every case.

The cases:

| Case | Path | Peers | Bulk |
|---|---|---|---|
| Wi-Fi | 100 Mbit/s, 10 ms RTT, 2 ms jitter | 1 | 512 MiB |
| LAN, 1 peer | 1 Gbit/s, 0.5 ms | 1 | 1,024 MiB |
| LAN, 8 peers | 1 Gbit/s, 0.5 ms | 8 | 1,024 MiB split |
| 50 Mbit/s | 50 Mbit/s × 50 ms | 1 | 128 MiB |
| Far node | 200 Mbit/s × 150 ms | 1 | 1,024 MiB |

Every delay and goodput check passes, on both machines, in quic-perf 50108818996 (`31800cb`), 50115141228 (`1dc4493`), 50121328521 (`9c744a6`) and the three recording runs on `5b958cc`. The tables are the `1dc4493` run. Their CPU rows were judged against the old bound of 1.0, which your decisions of 2026-12-18 replaced ("D4").

**x64.** Each cell is the median [min–max] over 7 rounds; the CPU ratios are the ratio of the two medians.

| Gate | Ours | Plain picoquic | Ranges | Result |
|---|---|---|---|---|
| wifi event_p50_added_ms | 6.05 [3.599–8.557] | 3.571 [1.841–4.858] | overlap | pass |
| wifi steady_p99_ms | 28.15 [26.314–29.169] | 27.439 [25.076–28.35] | overlap | pass |
| wifi goodput_mbit | 94.58 [94.38–94.65] | 94.61 [94.55–94.67] | overlap | pass |
| wifi rx_cpu_ratio | 1.2454 [1.2195–1.3054] | 1.0 | — | **FAIL** |
| wifi tx_cpu_ratio | 1.3345 [1.2989–1.4081] | 1.0 | — | **FAIL** |
| lan1g event_p50_added_ms | 1.222 [0.712–1.352] | 1.186 [0.802–1.384] | overlap | pass |
| lan1g steady_p99_ms | 2.236 [1.905–2.287] | 2.645 [2.132–2.845] | overlap | pass |
| lan1g goodput_mbit | 938.68 [937.9–941] | 933.1 [931.45–938.02] | overlap | pass |
| lan1g rx_cpu_ratio | 1.0983 [1.0651–1.1134] | 1.0 | — | **FAIL** |
| lan1g tx_cpu_ratio | 1.2061 [1.175–1.2354] | 1.0 | — | **FAIL** |
| lan1g_8peers event_p50_added_ms | 2.351 [2.286–2.396] | 2.311 [2.268–2.412] | overlap | pass |
| lan1g_8peers steady_p99_ms | 4.606 [4.481–5.537] | 4.437 [4.077–5.059] | overlap | pass |
| lan1g_8peers goodput_mbit | 946.32 [945.32–946.93] | 945.88 [944.89–947.52] | overlap | pass |
| lan1g_8peers rx_cpu_ratio | 1.1014 [1.088–1.1104] | 1.0 | — | **FAIL** |
| lan1g_8peers tx_cpu_ratio | 1.3121 [1.2975–1.3974] | 1.0 | — | **FAIL** |
| net50 event_p50_added_ms | 0.904 [0.859–0.991] | 0.648 [0.598–0.821] | worse, within tolerance | pass |
| net50 steady_p99_ms | 39.363 [38.959–39.941] | 40.169 [39.534–47.091] | overlap | pass |
| net50 goodput_mbit | 44.61 [44.33–44.79] | 44.95 [44.54–45.49] | overlap | pass |
| net50 rx_cpu_ratio | 1.2636 [1.229–1.2866] | 1.0 | — | **FAIL** |
| net50 tx_cpu_ratio | 1.185 [1.1597–1.2057] | 1.0 | — | **FAIL** |
| far200 event_p50_added_ms | 7.171 [5.585–9.78] | 14.261 [12.951–16.005] | better | pass |
| far200 steady_p99_ms | 129.128 [126.023–135.08] | 151.095 [142.006–171.528] | better | pass |
| far200 goodput_mbit | 186.46 [186.37–186.83] | 186.61 [184.38–187.09] | overlap | pass |
| far200 rx_cpu_ratio | 1.1156 [1.0913–1.1548] | 1.0 | — | **FAIL** |
| far200 tx_cpu_ratio | 1.294 [1.24–1.3214] | 1.0 | — | **FAIL** |

**arm64.** Each cell is the median [min–max] over 7 rounds; the CPU ratios are the ratio of the two medians.

| Gate | Ours | Plain picoquic | Ranges | Result |
|---|---|---|---|---|
| wifi event_p50_added_ms | 5.351 [2.872–8.158] | 3.605 [1.812–8.041] | overlap | pass |
| wifi steady_p99_ms | 27.604 [25.506–29.455] | 27.432 [25.865–29.234] | overlap | pass |
| wifi goodput_mbit | 94.62 [94.55–94.69] | 94.59 [94.42–94.64] | overlap | pass |
| wifi rx_cpu_ratio | 1.152 [1.0568–1.2399] | 1.0 | — | **FAIL** |
| wifi tx_cpu_ratio | 1.4278 [1.3375–1.4682] | 1.0 | — | **FAIL** |
| lan1g event_p50_added_ms | 0.74 [0.727–0.847] | 0.756 [0.705–0.781] | overlap | pass |
| lan1g steady_p99_ms | 1.601 [1.328–1.891] | 1.644 [1.397–1.762] | overlap | pass |
| lan1g goodput_mbit | 932.59 [932.3–949.4] | 939.71 [931.78–940.51] | overlap | pass |
| lan1g rx_cpu_ratio | 1.1564 [1.1096–1.2733] | 1.0 | — | **FAIL** |
| lan1g tx_cpu_ratio | 1.5866 [1.4299–1.717] | 1.0 | — | **FAIL** |
| lan1g_8peers event_p50_added_ms | 2.336 [2.291–2.403] | 2.33 [2.246–2.376] | overlap | pass |
| lan1g_8peers steady_p99_ms | 4.361 [4.099–4.699] | 4.294 [4.094–4.912] | overlap | pass |
| lan1g_8peers goodput_mbit | 946.53 [938.01–947.01] | 947.54 [946.96–947.73] | overlap | pass |
| lan1g_8peers rx_cpu_ratio | 1.3015 [1.2586–1.404] | 1.0 | — | **FAIL** |
| lan1g_8peers tx_cpu_ratio | 1.8284 [1.6478–1.9488] | 1.0 | — | **FAIL** |
| net50 event_p50_added_ms | 0.882 [0.845–0.957] | 0.69 [0.555–5.231] | overlap | pass |
| net50 steady_p99_ms | 39.179 [38.615–40.312] | 41.428 [40.041–80.507] | overlap | pass |
| net50 goodput_mbit | 44.81 [44.73–45.09] | 45.31 [44.98–46.18] | overlap | pass |
| net50 rx_cpu_ratio | 1.1036 [0.976–1.1446] | 1.0 | — | **FAIL** |
| net50 tx_cpu_ratio | 1.3122 [1.2413–1.3551] | 1.0 | — | **FAIL** |
| far200 event_p50_added_ms | 8.174 [5.768–10.509] | 14.302 [12.658–15.711] | better | pass |
| far200 steady_p99_ms | 132.403 [122.309–141.231] | 151.901 [145.045–165.939] | better | pass |
| far200 goodput_mbit | 186.67 [186.46–187.03] | 186.39 [185.86–187.24] | overlap | pass |
| far200 rx_cpu_ratio | 1.1436 [1.0534–1.1576] | 1.0 | — | **FAIL** |
| far200 tx_cpu_ratio | 1.3911 [1.3562–1.4513] | 1.0 | — | **FAIL** |

Every case also passed `links_done` and `connect_errors` in every round.

**Gate history.** Before your decisions the gate ran 5 rounds against plain picoquic with its own defaults. It failed on goodput at 50 Mbit/s in every run, on Wi-Fi and 8-peer goodput, on the 8-peer p99, and on near-equal arm64 LAN checks (quic-perf 50046146410, 50049058353, 50051131383, 50054294020, 50056340530; the tables are in this report at `60b3c2e`). With like for like, one header per record stream, 7 rounds with the tolerance and the stall fixed, every one of those checks passes.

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

- **D4:** judged per CPU model only where two recording runs agree within 10%. 35 of the 51 recorded pairs print only, and four Neoverse-N2 pairs are too noisy from run to run to judge (10.1% to 14.3%).
- **The 8-peer p99:** what is left is before the receiver takes the event, 4 to 7 ms, the size of plain picoquic's whole p99: eight senders share two CPUs (item 4).
- **x64 50 Mbit/s event p50:** 0.9 against 0.65 ms, inside the 0.1 ms tolerance only because the ranges are wide; the one check on `1dc4493` that uses it.
- **LAN goodput:** both stacks land at about 930 or about 947 Mbit/s from round to round; with 7 rounds and the 1% tolerance it no longer flips the gate.
- **EF honoured strictly** (D2 turned on, the bench's `_dscp` rows, quic-tracked 50055378285): bulk falls by half or more, and the 150 ms row's transfer does not finish. D2 is off by default.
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
| `perf.gate.<case>.{rx,tx}_cpu_ratio` | none | performance: at most 10% over the same CPU model's recorded ratio, judged where two recording runs agree; else printed only | D4 on both ends (12-17), per CPU model (12-18): plain picoquic's own cost depends on the CPU model |
| `perf.<shaped row>.cpu_ratio` | performance, ≤ 1.0 over plain picoquic with its own defaults | over plain picoquic with our settings, at most 10% over the same CPU model's recorded ratio, judged where two recording runs agree; else printed only | Like with like (12-17); per CPU model (12-18) |
| `fit.streams.memory_growth` | none | < 256 MiB | New with D1 |
| `fit.progress.paced` | none | ≤ span / (0.8 × max(min(RTT / 4, 10 ms), 1 ms)) + 2 | New: paced progress had no test of its rate; the 1 ms floor added with `9c744a6` |
| `perf.resume.resume_ms` | ≤ 600 ms | ≤ 600 ms, unchanged | The reading was fixed, which removed the bimodal 215 / 620 |
| Datagram proof on plain and rtt20 (unnamed check) | `datagrams_lost == 0` | `datagrams_lost <= spurious_losses` | `max_ack_delay` 1 ms lets picoquic declare spurious losses; a real loss still fails |
| Reset stream and churn proofs (unnamed checks) | an abort of the failed record | the reset handed up, and the record not completed | A reset drops bytes the receiver had not read, so the reader may never have seen the record; the abort only applies to one it saw |
| `fit.small_values.data_ahead` | none | ≤ 1,500 bytes | New with review F2: one packet at most goes ahead of a staged value |
| `fit.small_values.sent_after_replaced` | none | 0 | New with F2: a replaced value is never sent |
| `fit.small_values.handed_up` | none | ≥ 90% of 120 | New with F2 |
| `fit.stopped_reader.held` | none | ≤ `chunk_bytes_per_link / 2` | New with review F4: the bound in bytes whatever records_per_link is |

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

The table from `N1-DECISIONS-LEDGER.md`, filled at the final head.
- Lines are at the final head, the commit with this report.
- CI run ids:
  - quic 50227642959 and ci 50227643144 are on `5b958cc`. The final head changes only how D4 judges (`bench/quic`), adds the recorded ratios and updates this report;
  - perf is quic-perf 50121328521 on `9c744a6`, the same stack and bench code, for the extras, the timed proofs and the gate's delay and goodput checks;
  - D4 is the recording runs on `5b958cc`, quic-perf 50227670089, 50229659948, 50231978194;
  - tracked is quic-tracked 50055378285.
  - The final head's own runs are in the PR description.
- Test names are shortened to their unique start.
- Nothing approved is left unbuilt. The rows marked "later" are outside this PR, and the three without a test (22, 33, 34) say so.

| # | Decision or planned fix | Source | Status | Where coded (file:line) | Test that proves it | CI run |
|---|---|---|---|---|---|---|
| 1 | picoquic on every machine | user 12-14 "yes" | coded (node); iPad N2 | `loop.cpp:156` (`picoquic_create`). The iPad is N2 and not in this PR | `quic: a dialer and a listener connect…` (`basic_test.cpp:28`), and every quic test | quic 50227642959 |
| 2 | Own UDP socket and event loop | user 12-14, R11c design change 3 | coded | `loop.cpp:278` (`epoll_pwait2`), `udp.cpp:111` (`UdpSocket::open`) | `quic fit: a loop that times its waits through a timer descriptor…` (`fit_test.cpp:1113`); `udp: a train of segments arrives as separate datagrams…` (`udp_test.cpp:38`) | quic 50227642959 |
| 3 | Cancel mapping (RESET_STREAM) | R11c design change 4 | coded, changed with D1 | `transmit.cpp:367` (`reset_record_stream`, RESET_STREAM_AT), `transmit.cpp:390` (`cancel_record`), `loop.cpp:193` (`is_reset_stream_at_enabled`) | `quic fit: reset stream` (`fit_test.cpp:189`), `reset in band` (`:156`), `a latest-only value replaced in flight…` (`:272`) | quic 50227642959 |
| 4 | Progress message ("handed up", never a transport ack) and draining failures | R11c design change 5, doc | coded | `receive.cpp:525` (`send_control`), `receive.cpp:521` (`progress_due_us`), `quic_stack.cpp:264` (`pop_failure` drained into statuses) | `quic fit: progress goes at most once…` (`fit_test.cpp:852`), `quic fit: resume` (`:394`), `quic fit: max streams` (`:247`, record failures reported) | quic 50227642959 |
| 5 | UDP blocked: fail and say so, no TCP fallback | user 12-13 | coded | `link.cpp:235` (`LinkError::Unreachable`), `link.cpp:234` (`last_failure`). No TCP path exists | `quic reach: a network that answers nothing fails clearly…` (`reach_test.cpp:326`); `perf.unreachable.error_after_ms` | quic 50227642959, perf 50121328521 |
| 6 | No relay, nothing paid in the path | user 12-13 | coded | `link.cpp:286` (`start_dial` dials the peer itself). No relay code exists | `quic: a dialer and a listener connect…` (`basic_test.cpp:28`) connects directly; proven by absence, as no relay exists to test | quic 50227642959 |
| 7 | Batching that never waits | user 12-13, doc | coded | `loop.cpp:475` (`send_pending`: sends what is ready at once, in trains, for at most `kSendSliceUs` 200 µs, `loop.cpp:24`) | `quic fit: batching never waits` (`fit_test.cpp:524`) | quic 50227642959, perf 50121328521 (timed) |
| 8 | Any record size, chunks, no payload copies | user 12-13, N0 | coded (N0) | `scheduler.cpp:490` (`read_payload`: a chunk is a view from the source), `scheduler.cpp:346` (`chunk_of`) | `a record larger than the window and the queue limits arrives whole…` (`tests/net_test.cpp:155`); `quic fit: memory stays bounded while a record far larger than it streams through` (`fit_test.cpp:662`) | ci 50227643144, quic 50227642959 |
| 9 | Events first with a bounded budget; DRR with weights for the rest | R14, doc | coded; dedup per step-back C | `scheduler.cpp:512` (event turn), `transmit.cpp:186` (transport budget, kept: not a duplicate, see step-back C), `quic_impl.hpp:38` (events at priority 2) | `quic fit: sched` (`fit_test.cpp:51`), `overtake` (`:103`), `an event flood leaves the data its share` (`:1146`) | quic 50227642959, perf 50121328521 (timed) |
| 10 | Latest-only small values as datagrams, never waiting behind bulk | doc | coded; corrected after the review (F2). Before, datagrams sat at priority 9 behind the streams at 8, and replaced values were still sent | `loop.cpp:185` (datagram priority 7), `quic_impl.hpp:39` (`kDatagramPriority`), `transmit.cpp:485` (`picoquic_mark_datagram_ready`), `transmit.cpp:537` (`drop_released_datagrams`), `transmit.cpp:547` (`on_prepare_datagram`), `receive.cpp:431` (`on_datagram`) | `quic fit: small latest-only values at 60 Hz pass a bulk record…` (`fit_test.cpp:336`); `quic fit: datagram` (`:301`); `the newest value of a latest-only key survives a lost datagram` (`:989`); the settings test (`:754`, `datagram_priority == 7`) | quic 50227642959 |
| 11 | Sessions (epoch) and resume where the receiver handed up | doc | coded; the resume reading fixed in the rebuild | `quic_stack.cpp:127` (the epoch), `link.cpp:321` (sent in the hello), `receive.cpp:531` (Resume in `send_control`), `receive.cpp:141` (`apply_resume`) | `quic fit: resume` (`fit_test.cpp:394`); `quic reach: a dialer that restarts is a new session…` (`reach_test.cpp:630`); `perf.resume.resume_ms` | quic 50227642959, perf 50121328521 |
| 12 | Sends refused while a link is down (no outbox for events) | user 12-13, doc "Links" | coded | `quic_stack.cpp:301` (`SendCode::LinkDown`) | `quic reach: a network that answers nothing…` (`reach_test.cpp:326`, its send gets `LinkDown`) | quic 50227642959 |
| 13 | Reachability: dial-out, IPv6, PCP / NAT-PMP / UPnP, host names | coverage table | coded | `link.cpp:286` (dial), `port_mapping.cpp:185` (`PortMapper`: PCP / NAT-PMP / UPnP), `resolver.cpp:31` (`Resolver`) | `reach_test.cpp:272` (IPv6), `:284` (PCP and NAT-PMP), `:304` (UPnP IGD), `:397` (host names) | quic 50227642959 |
| 14 | Hole-punching hooks (non-QUIC packet hook, send_probe) for N3 | R11c design fit | coded | `quic_stack.hpp:50` (`on_probe_packet`), `quic_stack.cpp:80` (`send_probe`) | `quic fit: socket` (`fit_test.cpp:470`) | quic 50227642959 |
| 15 | Network changes: migration, else resume | coverage table | coded; the migration reading fixed in the rebuild | `link.cpp:358` (`follow_network`), `link.cpp:374` (`track_path`), `link.cpp:342` (`picoquic_probe_new_path`) | `quic reach: a connection moves to a new path…` (`reach_test.cpp:554`); `perf.migrate.server_new` | quic 50227642959, perf 50121328521 |
| 16 | Node to node over the same transport | coverage table | coded | `quic_stack.cpp:66` (one `send` for dialed and accepted links) | `quic reach: two nodes dial each other over the same stack…` (`reach_test.cpp:688`) | quic 50227642959 |
| 17 | D1: a stream per record; events on one ordered top-priority stream | user 12-15, 12-16 | rebuild: coded; corrected after the review (F5), and one header per record stream (item 3). Before, an empty record or a reset that starts a record could ride the previous record's stream | `transmit.cpp:291` (`open_tx_stream`), `transmit.cpp:305` (priorities), `scheduler.cpp:353` (`head_fits`), `receive.cpp:187` (`read_preface`), `wire.cpp:108` (`put_preface`), `wire.cpp:223` / `:227` (the one record header) | `wire: a stream preface carries…the record's place` (`wire_test.cpp:80`); `wire: a record's stream carries one header…` (`:167`); `quic fit: an empty record goes on a stream of its own…` (`fit_test.cpp:220`); `quic fit: a latest-only value replaced in flight…` (`:272`); `quic: events and big records cross…` (`basic_test.cpp:43`); `quic fit: overtake` (`fit_test.cpp:103`) | quic 50227642959 |
| 18 | D1: initial_max_streams_uni 65,536, with memory measured | user 12-16 | rebuild: coded; corrected after the review (F4): the bytes held by parked streams were unbounded | `loop.cpp:192`; `receive.cpp:66` (`initial_window`: each record's first window at most `chunk_bytes_per_link / 2 / records_per_link`), `quic_stack.cpp:22` (the start check) | `quic fit: 65,536 records wait on streams…` (`fit_test.cpp:695`), 81 to 83 MiB; `quic fit: a stopped reader holds at most the link's credit budget…` (`:586`); the settings test (`:754`, `max_streams_uni=65536`) | quic 50227642959 |
| 19 | D1: same-priority channels round-robin, one record in progress per channel | user 12-16 | rebuild: coded | `quic_impl.hpp:40` (`kChannelPriority` 8, even, so picoquic's round-robin), `transmit.cpp:293` (one stream per channel slot) | `quic fit: sched` (`fit_test.cpp:51`, shares within 15%), `quic fit: max streams` (`:247`) | quic 50227642959, perf 50121328521 (timed) |
| 20 | D2: event packets marked DSCP EF, data unmarked | user 12-15; off by default since 12-17 (item 1) | rebuild: coded; off by default, and F3 fixed: with marking on, only the connection with an event staged is marked and cut to one packet | `quic_stack.hpp:59` (`events_dscp = 0`), `loop.cpp:475` (`send_pending`: `picoquic_get_earliest_cnx_to_wake` at `:491`, the mark at `:507-508`) | the settings test (`fit_test.cpp:754`, `events_dscp == 0` at `:778`); `quic fit: with event marking turned on…` (`:782`); `udp: the type of service set on a send reaches the receiver` (`udp_test.cpp:72`) | quic 50227642959, tracked |
| 21 | D3: BBR with option R (do_rapid_start off) | user 12-16 | rebuild: coded | `loop.cpp:168` (`bbr`), `loop.cpp:174` (option R) | the settings test (`fit_test.cpp:754`: `bbr`, `R`) | quic 50227642959 |
| 22 | D3: InflightCap and its setting deleted | user 12-15 / 12-16 | rebuild: coded | Deleted: `inflight_cap.hpp`, `QuicConfig::inflight_cap*`, `net_cap_test.cpp`, and the cap proofs and budgets. `git grep -i 'inflight_cap\|in_flight_over_cap'` in core, tests and bench finds nothing | None: nothing is left to test. The budgets job would fail if a check were still marked with a removed row | quic 50227642959 (budgets) |
| 23 | 1.25 configurable cap factor | user 12-15 | superseded by #22 | — | — | — |
| 24 | D4: network-thread CPU against plain picoquic, same job, on both ends; since 12-18 no regression per CPU model: a model × check is judged only where at least two recording runs on one head agree within 10%, and fails above +10% over their median; every other pair prints its reason and never fails; model names compared case-insensitively | user 12-15, 12-17, 12-18 | rebuild: coded; recorded from three runs on `5b958cc`: 16 pairs judge, 35 print only | `budgets.py:37` (`CPU_MARGIN`), `budgets.py:40` (`D4_RULE`), `budgets.py:185` (shaped rows), `budgets.py:337` (gate rows), `perf.py:30` (`cpu_verdict`), `perf.py:48` (`cpu_table`), `cpu_baselines.py:21` (`model_key`), `cpu_baselines.py:29` (`recorded`), `cpu_baselines.py:40` (`judged`: two runs within 10%), `cpu_baselines.py:49` (`record`), `bench/quic/cpu_baselines.json` | Every D4 check, in the recording runs and on the final head (tables under "D4") | D4 50227670089, 50229659948, 50231978194; the final head's quic-perf in the PR description |
| 25 | Keep round-3 diagnostics (last_close facts, keys_undecided) | user 12-15 | coded (390c7cb); survived the rebuild | `link.cpp:167` (`last_close` facts), `quic_stack.hpp:161` (`keys_undecided`) | Printed by `quic fit: a slow reader on six channels…` (`fit_test.cpp:940`) and `quic reach: a first dial whose listener's first datagram is lost…` (`reach_test.cpp:380`) | quic 50227642959 |
| 26 | Padding fix in the DDI-droid/picoquic fork, pinned; no upstream report | user 12-15 | coded; pin verified | `.gitmodules:21` (`https://github.com/DDI-droid/picoquic.git`); `third_party/picoquic` at `bf761e12cbaf8e557f8218cdc690c5073d33b2a7`, the head of `davinci/pad-initial` | `quic reach: a first dial whose listener's first datagram is lost…` (`reach_test.cpp:380`) | quic 50227642959, perf 50121328521 |
| 27 | Padding proof bound 750 ms | user 12-15 | coded (112cf5a); survived | `budgets.py:287` (`< 750`) | `reach_test.cpp:380`: median 503 / 504 ms (one arm64 round 766) | perf 50121328521 (timed) |
| 28 | Paced progress, the only rule, following picoquic's own acknowledgement timing: RTT / 4, at most 10 ms, at least the announced min_ack_delay (1 ms); no setting | user 12-17 | rebuild: coded; the 1 ms floor added after the packet counts of quic-perf 50115141228 | `receive.cpp:521` (`progress_due_us`), `transmit.cpp:106` (the floor, from `picoquic_get_transport_parameters`), `loop.cpp:265` (the timer wakes for it). No setting exists | `quic fit: progress goes at most once per picoquic acknowledgement delay…` (`fit_test.cpp:852`): 478 to 483 messages against 627 on loopback; 2,000 without the floor (quic 50124040273) | quic 50227642959 |
| 29 | Packet trains stay on | user 12-17 | coded (keep) | `loop.cpp:179` (`picoquic_set_packet_train_mode`), `quic_stack.hpp:57` | the settings test (`fit_test.cpp:754`, `train=1`) | quic 50227642959 |
| 30 | max_ack_delay 1 ms | user 12-17 | rebuild: coded | `loop.cpp:197` | the settings test (`fit_test.cpp:754`, 1,000 µs on both ends) | quic 50227642959 |
| 31 | PMTUD "required" | user 12-17 | rebuild: coded | `loop.cpp:184` | the settings test (`fit_test.cpp:754`, `pmtud_required=1`) | quic 50227642959 |
| 32 | 32 MB socket buffers (FORCE where permitted), warn when less is granted; setup command for the user | user 12-16 | rebuild: coded | `quic_stack.hpp:61`, `udp.cpp:133` (FORCE, else plain), `loop.cpp:59` (one warning); the command is in this report | `quic reach: socket buffers the system grants at less than asked…` (`reach_test.cpp:740`) | quic 50227642959 |
| 33 | ECN off | user 12-17 | coded (current) | Not set anywhere: no ECN call in `core/src/net/quic`, and TOS = DSCP << 2 (`loop.cpp:508`) leaves the ECN bits 00 | None: no test reads the ECN bits on the wire. Proven by absence | — |
| 34 | Send quantum stays 64 KiB | user 12-17 | coded (default) | Not set anywhere: no quantum call in `core/src/net/quic`, so picoquic's default holds | None: no test reads the quantum. Proven by absence | — |
| 35 | Permanent perf gate, normal use only, product layout, ours never worse than plain picoquic | user 12-16 / 12-17 | rebuild: coded; 7 rounds and the tolerance (item 5); every delay and goodput check passes | `perf.py:99` (`gate`), `perf.py:144` (`gate_profile`), `budgets.py:34` (`GATE_ROUNDS`), `budgets.py:430` (`judge_against`), `run.py:377` / `:423`, `.github/workflows/quic-perf.yml:68` / `:116` | The gate job: 5 cases × 2 machines × 7 rounds (tables above) | perf 50121328521, D4 50227670089, 50229659948, 50231978194 |
| 36 | Budgets never loosened after a failure; those tied to the cap move to the relative gate, listed old → new | standing rule | rebuild: coded; approved as listed (2026-12-17, item 7); D4's rows changed by your decision of 12-18 | `budgets.py:345` (`REBUILD`) | The `budgets` job (every marked check matches a row, and the reverse) | quic 50227642959 |
| 37 | Step-back A: credit machinery replaced by picoquic windows where D1 makes it redundant; idle credit returned | step-back, planned | rebuild: idle credit coded; machinery kept, not replaced; corrected after the review (F4) | `receive.cpp:66` (`initial_window`), `receive.cpp:170` (`finish_rx_stream`), `receive.cpp:641` (`grant_credit`), `quic_stack.hpp:123` (`credit_held_bytes`). Not replaced: picoquic's windows slide on data received, so they cannot bound memory by what the reader took (see step-back A) | `quic fit: a stopped reader holds at most the link's credit budget…` (`fit_test.cpp:586`); `a finished record's stream gives its credit back…` (`:630`); `credit follows what the receiver takes` (`:563`) | quic 50227642959 |
| 38 | Step-back F: timing proofs on veth, not on a shared-queue `lo` | step-back, planned | rebuild: coded | `tests/quic/profiles.py:60` (the two namespaces and their veth pair), `bench/quic/run.py:73` (`ns`) | The `between-namespaces` jobs (quic) and `timed-proofs` jobs (perf) | quic 50227642959, perf 50121328521 |
| 39 | Known bugs: migration server_new, handshake under loss, lossy slow reader, resume bimodal, flood stall | N1 report "Not done" | rebuild: done | Migrate and resume: the bench readings (`run.py:581` `resume_row`, `run.py:598` `migrate_row`, `server_new` at `:675`); the other three did not reproduce. See "Known" | `perf.migrate.server_new`; `perf.handshakes_*` (never_up 0); `fit_test.cpp:940` on lossy; `perf.resume.resume_ms` (≤ 600); `fit_test.cpp:1146` | perf 50121328521, quic 50227642959 |
| 40 | "Design changes" section in the PR, item by item | standing rule | rebuild: done | PR #30 description, "Design changes in the N1 rebuild" (R1 to R36), with the old items the rebuild replaced marked | — | — |
| 41 | Links: Close waits until nothing is held, Abandon cancels and reports; a peer that dials again replaces its connection | doc "Links" | coded; corrected after the review (F1, F6) | `link.cpp:153` (`on_connection_end` points the callback at `default_binding`, `:155`), `link.cpp:79-86` (`bind_inbound` ends and closes the replaced connection), `link.cpp:477` (`teardown_retired`) | `quic: an inbound link the upper stack ends is freed safely…` (`basic_test.cpp:106`; closed and abandoned; ASan and TSan); `quic: a peer that dials again with the same key replaces its inbound connection…` (`:120`); `quic: a close waits for the records…` (`:92`) | quic 50227642959 |
| — | Version and config handshake | user 12-15 | later (connection step), not built | — | — | — |
| — | Input merging (where, or whether) | user 12-13, open | later (N5), not built | — | — | — |
| — | iPad: picoquic, DSCP, settings | user 12-14 | later (N2), not built | — | — | — |
| — | fq_codel 16–32-peer worst-link tail | user 12-17: rare case, accepted | known, not chased | — | — | — |

Rows 25, 26 and 27 survived the rebuild, confirmed above:
- **25:** `last_close` and `keys_undecided` are still printed by the slow-reader and first-dial proofs.
- **26:** the submodule is still pinned to the fork's `bf761e1`.
- **27:** the bound is still 750 ms.

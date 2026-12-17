# N1 settings audit

- **Branch:** `pi/N1-settings`, from `pi/N1` at `564c313`. Measurement only; it is never to be merged.
- **picoquic:** pinned at `bf761e1` (DDI-droid/picoquic `davinci/pad-initial`).
- **Commits:** all as DDI-droid.
  - Wave 1: `415db76`, `073eda1`, `c206589`, `6146b14`.
  - Wave 2: `9174551`.
  - Wave 3: `ade7c31`.
  - Wave 4: `58effa5`.
  - Report: `7421279`.
  - Wave 5: `a7fdddb` (smoke), `b6a5b49`, `fbb2600`.
  - Wave 6: `b6a5b49`.
  - Wave 7: `c2d6dc7`.
  - Report updates: `22186c5`, `161ddea`.
  - Round 8: wave 8 `23f9d4f`, step 4 `d424dde`, wave 9 `e496b01`.
  - Wave 10: `064032b`, `60463ea`, `ca24282`, `7ce3816`; report `4107af7`.
  - Wave 11: `ba9033e`; side run: `a5e738a`; report `21b75c7` and the final pick.
- **Runs:** all green, 5 repeats per row on x64 and arm64.

| Name used below | Run | Jobs |
|---|---|---|
| **R1** | 49745800853 | 29 |
| **R2** | 49746541584 | 20 |
| **R3** | 49747923583 | 10 |
| **R4** | 49760227241 | 10 |
| **R5** | 49769474346 | 10 |
| **R6** | 49769312531 | 46 |
| **R7** | 49781299959 | 16 |
| **R8** (wave 8) | 49791255328 | 8 |
| **R8b** (step 4) | 49803650453 | 18 |
| **R9** | 49808153173 | 12 |
| **R10** | 49867019933 | 16 |
| **R11** (wave 11) | 49981541419 | 18 |
| **R12** (side run) | 49982739919 | 4 |

The runs 49745189980, 49745427748 and 49745589245 were cancelled on purpose when rows were added, and so were 49864946793, 49865856873 and 49866193678 (earlier pushes of wave 10). Run 49769312461 (wave 5 at `b6a5b49`) was cancelled on purpose when a counter was added; R5 replaced it. The wave 5 smoke run 49767047696 (one run per case) is not used for any verdict.

A job is named by its group and runner; for example "R2 w2_lanmax" is the artifact `settings2-w2_lanmax-<arch>`.

**Reading the numbers:**

- A pair "a → b" is the median of 5 repeats: the setting as it is, then the candidate value.
- x64 comes first, arm64 second.
- **Moved** means the 5-repeat ranges [min, max] do not overlap. That is the flip rule.
- "Limiting" is said only where something moved.

## The final pick

This is the last measurement round. It rests on these runs:

| Run | Id | Commit | Jobs |
|---|---|---|---|
| Wave 11 (R11) | 49981541419 | `ba9033e` | 18 of 18 green |
| Side run (R12) | 49982739919 | `a5e738a` | 4 of 4 green |
| Wave 10 (R10) | 49867019933 | | |
| Wave 9 (R9) | 49808153173 | | |

All runs had 0 failed repeats. Every figure below is the median of 5 repeats with [min–max] over those repeats. "Moved" means the 5-run ranges do not overlap, and comparisons are made only inside one job, on one CPU.

### The pick

**D3 plus paced progress, with train mode left on.** It is one behaviour change on top of D3 and needs no new setting. Nothing else changes.

| # | Change | What it is | Where it comes from | Evidence (run, job, median [range]) |
|---|---|---|---|---|
| 1 | **Paced progress** replaces progress per read | The receiver writes progress at most once per min(rtt/4, 10 ms) after its last write. As the default and only rule it needs no setting | picoquic's own ACK delay rule (`frames.c:3065–3082`, `picoquic_compute_ack_delay_max`), adopted in our code (`receive.cpp` `progress_due_us`, `send_control`; a loop timer in `loop.cpp`). It is new to our stack. It removes something of ours (a write per read) that plain picoquic does not do | **FIFO, 32 peers**, R11 `w11_fifo32` x64 (Xeon 8573C):<br>• ev p50 67.1 [24.4–73.8] → 10.6 [10.1–16.7] ms<br>• worst link, absolute p99, 111 → 62.2 ms<br>• bucket p99 84.8 → 67.8 ms<br>• goodput 380 → 410 Mbit/s<br>All moved. Plain picoquic: 33.6 / 91.5 / 73.4 ms.<br>**R9:** the bucket p99 fell in all four FIFO jobs (79–89 → 65–73 ms).<br>**fq_codel+ECN**, R12, all four jobs: bucket p99 75–94 → 59.7–61.4 ms, moved (plain picoquic 65.0–66.3).<br>**Sender CPU per KiB:** −5% to −21%, moved in 11 of 22 jobs and never up |
| 2 | **Train mode stays on** | `picoquic_set_packet_train_mode(quic, 1)`, as today | Our setting (A1). picoquic's default is off, and ours clearly wins, so picoquic's default is not taken | Train off with paced progress, against paced progress, R11:<br>• 50 Mbit/s x64: ev p50 0.92 → 4.43 ms, absolute p99 38.9 → 58.4 ms<br>• FIFO 8 peers x64: ev p50 2.25 → 40.6 ms<br>• FIFO 32 peers x64: ev p50 10.6 → 40.3 ms<br>• Wi-Fi: ev p50 2.57 → 12.3 and 4.36 → 13.8 ms<br>• stack CPU per KiB +19% to +225% (moved in 20 of 22 jobs)<br>The delay figures all moved. What it buys:<br>• goodput +4% at 50 Mbit/s (44.6 → 46.5)<br>• +0.4% on Wi-Fi (arm64)<br>• +3% at 32 peers behind fq_codel (x64, R12) |
| 3 | **D3 as decided** | Rapid start off (`R`), no in-flight cap | User decisions | R1 (rapid start); R3–R5 and D3 (the cap) |
| 4 | **Socket buffers** (proposal 1) | CAP_NET_ADMIN, or `rmem_max` ≥ 32 MiB and `wmem_max` ≥ 8 MiB, and a warning when the kernel clips | The measurement | +11.8% / +18.6% at 4–7 Gbit/s (R2, R3). Not re-measured in R11/R12 |

**Why not the other candidates:**

- **Today (per-read progress).** It overfills a shared FIFO when its receivers bunch ACKs:
  - FIFO, 32 peers, Xeon 8573C (R11): 67 ms median against paced progress's 10.6;
  - FIFO, 8 peers: `one` reached a bucket p99 of 80.3 ms against 62.9 with paced progress (R10);
  - fq_codel: it holds a 16–33 ms higher bucket p99 than paced progress in all four R12 jobs.
- **Train off, alone** (R12, fq_codel only). It wins only goodput, +1–5%:
  - `one_notrain` against `one`: 377 against 358 Mbit/s on the Neoverse-N2, and 369 against 364 on the EPYC 7763, both moved.
  - It costs +13% to +40% stack CPU (moved in all four jobs).
  - It leaves the bucket p99 as high as today's: 76–94 against plain picoquic's 65–66 ms, worse and moved.
  - Its single-link and FIFO costs are measured with paced progress (row 2) and in R1 and R7.
- **Paced progress plus train off.**
  - Behind fq_codel it is no better than paced progress on any delay. Ranges overlap, and it is worse on ev p50 and queue p50 on the Neoverse-N2 (R12).
  - On every other link it carries train off's costs (row 2).

**The ACK clock at a 1/N share (R12).** Paced progress does not coarsen the ACK clock that picoquic's congestion controller hears; it removes the sub-millisecond bunching.

| Peers | Measure | Per-read progress (`one`) | Paced progress | Plain picoquic |
|---|---|---|---|---|
| 32 | Data packets per ACK frame heard, median link | 8.3–8.4 | 8.3–8.4 | 9.6 |
| 32 | ACK arrivals under 1 ms apart | 38.8–44.0% | 9.1–9.2% | 4.5–4.7% |
| 32 | Median gap between arrivals | 1 ms | 4 ms | 4 ms |
| 16 | Data packets per ACK frame heard | 15.1–15.4 | 15.0–15.2 | 17.5–17.6 |

### Against plain picoquic, per link type, for the pick

| Link type | Job | Pick against plain picoquic |
|---|---|---|
| FIFO, 8 peers | R11 `w11_fifo8` | **Better.**<br>• ev p50: 1.82 against 45.6 ms (Neoverse-N2); x64 2.25 against 20.0, ranges overlap<br>• worst link absolute p99: 43.5 against 102 and 63.1 against 89.3 ms, both moved<br>• no drops for either |
| FIFO, 16 peers | R9 `w9_fifo16` | **Better.** ev p50 1.83–2.29 against 34.9–36.6 ms, and bucket p99 65.7–68.8 against 71.5–73.5 ms |
| FIFO, 32 peers | R11 `w11_fifo32` | **Better.**<br>• ev p50: 1.88 against 43.2 and 10.6 against 33.6 ms<br>• worst link absolute p99: 49.5 against 99.6 and 62.2 against 91.5 ms<br>All moved |
| fq_codel+ECN, 8 peers | R10 `w10_fqe8` | **No worse.** No range was apart against it; better on bucket p99 and max |
| fq_codel+ECN, 16 and 32 peers | R11, R12 | **Mixed.**<br>• Better on ev p50 (e.g. 1.56 against 1.83 ms on the Neoverse-N2), and on bucket p99 and max in every job (59.4–61.4 against 64.6–67.1 ms, moved)<br>• **Worse** on the worst link's tail and on lone stalls (see below)<br>• Goodput: ranges overlap in all 8 jobs |
| 50 Mbit/s × 50 ms | R11 `w11_net50` | **Better on delay, worse on goodput.**<br>• ev p50 0.91–0.92 against 2.22–11.3 ms<br>• absolute p99 38.9–39.2 against 66.2–78.6 ms<br>• bucket p99 30–31 against 62–72 ms<br>• goodput 44.6 against 46.7 Mbit/s, −4.5%, moved |
| Wi-Fi 100 Mbit/s × 10 ms | R11 `w11_wifi` | **Better at the median, equal at the worst link.**<br>• ev p50 2.57–4.36 against 13.4 ms<br>• absolute p99 26.3–27.1 against 26.6–27.5 ms, ranges overlap<br>• goodput 94.1–94.2 against 94.6, −0.4%, moved on x64 |
| 200 Mbit/s × 150 ms | R11 `w11_f200` | **Better or equal.** ev p50 7.79–10.2 against 13.1–15.6 ms, and absolute p99 134 against 154 ms on the Neoverse-N2, moved. Goodput equal |
| 500 Mbit/s × 300 ms | R11 `w11_n500` | **Equal.**<br>• absolute p99 224–225 against 227–228 ms (ours better, moved)<br>• ev p50 3.91–3.96 against 3.36–3.4 ms (+0.5 ms, moved on x64; absolute steady p50 156 against 156)<br>• goodput 440–441 against 447–449, ranges overlap |
| 1 Gbit/s LAN | R11 `w11_lan1g` | **Equal.** One move against us: steady p50 1.2 against 1.05 ms on the Neoverse-N2. Goodput 935–936 against 930–931 |
| Unshaped LAN, 4–5 Gbit/s | R9 `w9_lanmax` | **Equal to d3.** Nothing moved with paced progress. Plain picoquic is ahead on one runner (4,158 against 4,037 Mbit/s) and behind on the other (4,190 against 4,908) |

### Known, not chased

What the pick still leaves worse than plain picoquic, and why another round is not worth it.

1. **fq_codel+ECN, 16–32 peers: the worst link's tail.** Added p99 of the worst link, 65,536 buckets:

   | Job | Paced progress | Plain picoquic (`raw_pp`) | Moved |
   |---|---|---|---|
   | R11, Neoverse-N2, 32 peers | 44.2 [35.6–56.3] | 8.92 [8.04–10.4] | yes |
   | R12, Neoverse-N2, 32 peers | 88.8 [56.7–206] | 10.5 [8.71–12.9] | yes |
   | R11, Xeon 6975P, 32 peers | 23.8 | 8.72 | yes |
   | R11, Xeon 6975P, 16 peers | 26.2 | 7.47 | yes |
   | R11, Neoverse-V3, 16 peers | 10.8 | 11.0 | no |
   | R12, Xeon 6975P, 32 peers | 21.7 | 9.24 | no |
   | R12, Neoverse-V3, 16 peers | 15.2 | 8.21 | no |
   | R12, EPYC 7763, 16 peers | 91.7 | 8.39 | no |

   - Absolute p99, R12 Neoverse-N2 at 32 peers: 117 against 45.7 ms.
   - Per-read progress has the same gap, only smaller: 20.0 against 10.5 ms on the same job.
   - **On the Neoverse-N2 at 32 peers, paced progress makes it worse than per-read progress:** 88.8 against 20.0 ms, moved (R12). Wave 10 shows the same direction with ranges overlapping (97.2 against 47.7 ms absolute). On the other three R12 jobs the ranges overlap; on the Xeon 6975P the median favours paced progress (50.0 against 84.9 ms absolute).
   - **Does it close with 65,536 buckets? No.** All the figures above already use 65,536 buckets.
   - **Does it close with train off? No.** Train off alone gave 25.2 against `one`'s 20.0 ms, ranges overlap. Paced progress plus train off gave 99.5 against paced progress's 88.8 ms (R12, Neoverse-N2, 32 peers).
   - **Cause: unknown.**
   - **The receiver layouts, as facts, not as the cause:**
     - `one` runs 32 separate receiver stacks on one thread;
     - `raw_pp` runs 32 receiver processes;
     - neither is the product layout, which is one stack holding every connection.
   - **Why not chased:**
     - no setting tried closes it (65,536 buckets, train off, no ECN in R10);
     - the router queue it sits behind is lower with the pick than with plain picoquic;
     - the measurement that would settle it is listed under "Not measured".

2. **fq_codel+ECN: lone stalls** (one link over 100 ms).

   | Stack | Repeats with a lone stall |
   |---|---|
   | Ours, 65,536 buckets (R10–R12) | 16 of 160 |
   | Ours, train on | 11 of 100 |
   | Ours, train off | 5 of 60 |
   | Plain picoquic with a port per peer | 0 of 60 |

   - Ours also had one paired stall with train off, and plain picoquic had none.
   - **65,536 buckets** remove the paired stalls (R10: 6 of 20 → 0 of 20), not the lone ones. **Train off** does not remove them either.
   - **Cause: unknown.** The receiver layouts are as in (1), and neither is the product layout.
   - **Why not chased:** no setting tried changes them. The measurement that would settle it is listed under "Not measured".

3. **Goodput on shaped single links**, from leaving the link idle more often:

   | Link | Pick | Plain picoquic | Gap |
   |---|---|---|---|
   | 50 Mbit/s | 44.6 | 46.7 Mbit/s | −4.5% |
   | Wi-Fi | 94.2 | 94.6 Mbit/s | −0.4% |
   | 500 Mbit/s × 300 ms | 441 | 449 Mbit/s | −1.8%, ranges overlap |

   - **The fix exists and is rejected:** train off recovers it (46.5 Mbit/s) at up to 5× the event p50 and +43–50% absolute p99 on the same link (row 2).
   - **Why not chased:** for a design whose events must arrive first, the idle moments are what keep the queue empty: bucket p99 30 against 62–72 ms.

4. **Event p50 where the queue is near empty.**
   - At 500 Mbit/s × 300 ms, ours adds +0.5 ms against plain picoquic: 3.91–3.96 against 3.36–3.4 ms (absolute steady p50 156 against 156).
   - On the 1 Gbit/s LAN, +0.15 ms absolute: 1.2 against 1.05 ms on the Neoverse-N2.
   - Paced progress itself adds +0.1 to +0.35 ms against per-read progress on near-empty queues: 50 Mbit/s 0.80 → 0.91 ms (R11, not moved; R9 moved); fq_codel 1.09 → 1.42 ms (R12 EPYC 7763, moved).
   - **Why not chased:** at or under 0.5 ms.

5. **Wi-Fi, against d3 on one runner.** Paced progress's absolute p99 is 26.3 against 24.1 ms (+2.2 ms, R11 x64, moved); the Neoverse-N2 did not move.
   - **Why not chased:** under 10% of a 24 ms tail, and still no worse than plain picoquic (27.5 ms).

### The four held settings

None of them was flipped in R11 or R12, so their evidence is as before:

| Setting | Status | Evidence |
|---|---|---|
| PMTUD `required` | On hold, awaiting the user | After a reset, packets 1,252 / 1,330 → 1,471 B, goodput +9.2% / +4.6%, CPU −9% / −5% (R3). No cost on 14 link types (R6) |
| `max_ack_delay` 1 ms | On hold, awaiting the user | A lone lost event on a 0.5 ms LAN: p99 11.2 / 11.9 → 2.25 / 2.23 ms (R4, R6). Cost: 128–132 spurious retransmissions per run on the LAN |
| 256 KiB send quantum | Not recommended | +2–8% goodput on unshaped LANs only, +1.3 ms event p50 on every LAN (R6) |
| ECN on | On hold, awaiting the user | Drops → 0 behind an ECN-marking fq_codel (R5, R6); no cost moved. Every fq_codel case in R10–R12 ran with ECN on; lost packets were 0 at the median in every one of those jobs. A path that clears ECT(0) was not measured |

### Where to check the headline numbers

Every figure is in the job's summary file, `<artifact>/bench-out/summary-<group>-<arch>.json`, one row per case and repeat.

**Fields:**

| Figure | Field |
|---|---|
| ev p50 | `ev_p50_median_ms` |
| Worst link, added p99 | `ev_p99_worst_ms` |
| Worst link, absolute p99 | `ev_steady_p99_ms` |
| Per-link p99s | `ev_p99_links_ms` |
| Bucket p99 | `q_p99_ms_all` |
| Goodput | `goodput_mbit` |
| Lost packets | `lost_packets` |
| Stalls | `stalled_links` |
| Stack CPU | `tx_stack_cpu_us_per_kib` |
| ACK clock (R12 only) | `link_data_per_ack`, `link_ack_gap_p50_us`, `link_ack_lt1ms_pct` |

**Artifacts:**

| Run | Artifact |
|---|---|
| R11 (49981541419) | `settings11-w11_<group>-<arch>` |
| R12 (49982739919) | `settings12-w12_<group>-<arch>` |
| R9 (49808153173) | `settings9-w9_<group>-<arch>` |
| R10 (49867019933) | `settings10-w10_<group>-<arch>` |

### Wave 11 and side run tables

Candidates and plain picoquic per job. "Better / worse than T" marks ranges apart from today's case. "Better / worse than R" marks ranges apart from plain picoquic. Lost packets equal the bottleneck's drops on this bench. In R11 the FIFO jobs' "today" is d3, which runs a receiver thread per peer; in R12 it is `one`.

#### w11_fifo8, arm64 (Neoverse-N2; fast500_rtt50_s, 8 peers; settings11-w11_fifo8-arm64/bench-out/summary-w11_fifo8-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 1.77 [1.42–1.97] **better than R** | 51.0 [45.1–61.4] **better than R** | 22.7 [16.9–33.1] **better than R** | 0,0,0,0,0 | 66.1 [63.1–67.7] **better than R** | 402 [379–426] | 0 [0–0] | 7.31 [6.87–8.01] |
| paced (`one_paced`) | 1.82 [1.69–2.06] **better than R** | 43.5 [42.5–52.8] **better than R** | 15.4 [14.4–24.6] **better than R** | 0,0,0,0,0 | 63.0 [62.9–63.2] **better than R** | 390 [377–406] | 0 [0–0] | 6.63 [6.23–7.32] |
| paced + train off (`one_paced_notrain`) | 25.9 [16.9–43.6] **worse than T** | 90.1 [65.5–92.2] **worse than T, better than R** | 62.0 [37.3–64.1] **worse than T** | 0,0,0,0,0 | 63.9 [61.7–65.2] **better than R** | 414 [396–430] **better than R** | 0 [0–0] | 12.5 [12.2–13.7] **worse than T** |
| plain picoquic (`raw`) | 45.6 [36.5–52.0] **worse than T** | 102 [93.7–110] **worse than T** | 72.8 [64.1–75.8] **worse than T** | 0,0,0,0,0 | 74.0 [69.7–77.2] **worse than T** | 302 [291–396] | 0 [0–0] | - |

#### w11_fifo8, x64 (Intel(R) Xeon(R) 6975P-C; fast500_rtt50_s, 8 peers; settings11-w11_fifo8-x64/bench-out/summary-w11_fifo8-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 1.92 [1.62–3.4] | 45.0 [40.6–50.6] **better than R** | 16.7 [12.4–22.3] **better than R** | 0,0,0,0,0 | 65.6 [63.5–68.2] **better than R** | 399 [396–415] | 0 [0–0] | 4.44 [4.19–4.63] |
| paced (`one_paced`) | 2.25 [1.73–7] | 63.1 [44.9–73.0] **better than R** | 35.0 [16.7–44.8] **better than R** | 0,0,0,0,0 | 62.5 [61.4–64.7] **better than R** | 412 [380–424] | 0 [0–0] | 3.94 [3.74–4.01] **better than T** |
| paced + train off (`one_paced_notrain`) | 40.6 [30.4–53.1] **worse than T** | 95.7 [88.1–121] **worse than T** | 67.6 [60.0–93.3] **worse than T** | 0,0,0,0,0 | 68.0 [64.0–79.3] | 420 [408–431] | 0 [0–0] | 7.12 [6.69–7.19] **worse than T** |
| plain picoquic (`raw`) | 20.0 [0.39–33.0] | 89.3 [80.5–104] **worse than T** | 58.1 [50.8–74.0] **worse than T** | 0,0,0,0,0 | 69.3 [68.5–76.2] **worse than T** | 394 [312–418] | 0 [0–0] | - |

#### w11_fifo32, arm64 (Neoverse-N2; fast500_rtt50_s, 32 peers; settings11-w11_fifo32-arm64/bench-out/summary-w11_fifo32-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 1.65 [1.58–1.74] **better than R** | 43.6 [32.8–47.9] **better than R** | 15.1 [4.18–19.4] **better than R** | 0,0,0,0,0 | 70.9 [53.2–77.8] | 360 [357–398] | 0 [0–0] | 18.0 [16.9–18.0] |
| paced (`one_paced`) | 1.88 [1.8–2] **worse than T, better than R** | 49.5 [43.0–62.5] **better than R** | 21.2 [14.8–34.1] **better than R** | 0,0,0,0,0 | 64.6 [64.5–66.2] **better than R** | 388 [375–397] | 0 [0–0] | 14.5 [14.1–15.4] **better than T** |
| paced + train off (`one_paced_notrain`) | 13.5 [1.91–26.5] **worse than T, better than R** | 68.7 [41.3–83.5] **better than R** | 40.4 [13.0–55.4] **better than R** | 0,0,0,0,0 | 66.0 [65.7–66.5] **better than R** | 404 [395–409] | 0 [0–0] | 17.9 [17.4–18.2] |
| plain picoquic (`raw`) | 43.2 [28.7–54.1] **worse than T** | 99.6 [94.9–109] **worse than T** | 69.3 [65.7–78.9] **worse than T** | 0,0,0,0,0 | 75.1 [72.6–79.7] | 410 [379–423] | 0 [0–0] | - |

#### w11_fifo32, x64 (INTEL(R) XEON(R) PLATINUM 8573C; fast500_rtt50_s, 32 peers; settings11-w11_fifo32-x64/bench-out/summary-w11_fifo32-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 67.1 [24.4–73.8] | 111 [87.1–115] | 82.2 [58.7–87.0] | 0,0,0,0,0 | 84.8 [74.4–87.8] | 380 [373–395] **worse than R** | 0 [0–0] | 10.9 [10.8–11.1] |
| paced (`one_paced`) | 10.6 [10.1–16.7] **better than T, better than R** | 62.2 [52.4–68.0] **better than T, better than R** | 34.0 [24.1–39.7] **better than T, better than R** | 0,0,0,0,0 | 67.8 [66.5–68.5] **better than T, better than R** | 410 [398–414] **better than T** | 0 [0–0] | 8.57 [8.4–8.61] **better than T** |
| paced + train off (`one_paced_notrain`) | 40.3 [37.3–56.3] **worse than R** | 104 [101–113] **worse than R** | 75.4 [72.3–85.4] **worse than R** | 0,0,0,0,0 | 72.8 [72.0–75.7] | 415 [396–420] **better than T** | 0 [0–0] | 11.8 [11.7–11.9] **worse than T** |
| plain picoquic (`raw`) | 33.6 [23.7–37.2] | 91.5 [85.6–97.8] | 61.7 [56.4–68.1] | 0,0,0,0,0 | 73.4 [72.0–74.9] | 416 [398–421] **better than T** | 0 [0–0] | - |

#### w11_fqe16, arm64 (Neoverse-V3; fast500_rtt50_fqce_s_f64k, 16 peers; settings11-w11_fqe16-arm64/bench-out/summary-w11_fqe16-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| paced (`one_paced`) | 1.51 [1.41–1.61] | 38.7 [38.2–148] | 10.8 [10.2–120] | 1,0,0,0,0 | 60.8 [58.6–61.8] **better than R** | 377 [368–383] | 0 [0–0] | 3.47 [3.45–3.51] |
| paced + train off (`one_paced_notrain`) | 1.67 [1.25–1.73] | 41.0 [39.2–94.8] | 12.9 [11.1–66.7] | 0,0,0,0,0 | 62.3 [59.1–62.5] **better than R** | 381 [368–388] | 0 [0–0] | 5.03 [5–5.16] |
| plain picoquic (`raw_pp`) | 1.8 [1.54–1.93] | 44.6 [42.2–47.0] | 11.0 [6.82–11.5] | 0,0,0,0,0 | 67.1 [66.0–68.2] | 383 [380–392] | 0 [0–0] | - |

#### w11_fqe16, x64 (Intel(R) Xeon(R) 6975P-C; fast500_rtt50_fqce_s_f64k, 16 peers; settings11-w11_fqe16-x64/bench-out/summary-w11_fqe16-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| paced (`one_paced`) | 1.23 [1.14–1.38] **better than R** | 54.4 [39.0–299] | 26.2 [10.9–270] **worse than R** | 0,0,0,1,0 | 60.1 [59.5–60.9] **better than R** | 365 [352–388] | 0 [0–0] | 6.03 [5.8–6.16] |
| paced + train off (`one_paced_notrain`) | 1.47 [1.05–1.52] **better than R** | 41.2 [40.8–335] | 13.1 [12.6–307] **worse than R** | 0,0,0,1,0 | 61.8 [61.2–63.2] **better than R** | 382 [373–385] | 0 [0–0] | 8.14 [7.97–8.4] |
| plain picoquic (`raw_pp`) | 1.74 [1.66–1.97] | 42.9 [41.5–44.1] | 7.47 [6.35–8.28] | 0,0,0,0,0 | 65.7 [64.7–66.5] | 380 [376–409] | 0 [0–0] | - |

#### w11_fqe32, arm64 (Neoverse-N2; fast500_rtt50_fqce_s_f64k, 32 peers; settings11-w11_fqe32-arm64/bench-out/summary-w11_fqe32-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| paced (`one_paced`) | 1.59 [1.41–1.64] **better than R** | 72.4 [64.0–84.7] **worse than R** | 44.2 [35.6–56.3] **worse than R** | 0,0,0,0,0 | 60.3 [59.7–61.0] **better than R** | 365 [358–386] | 0 [0–0] | 14.8 [14.2–15.8] |
| paced + train off (`one_paced_notrain`) | 1.81 [1.63–1.86] | 82.5 [67.6–240] **worse than R** | 54.1 [39.2–212] **worse than R** | 0,0,1,0,0 | 62.0 [60.3–62.9] **better than R** | 377 [372–399] | 0 [0–1] | 18.4 [18.1–18.7] |
| plain picoquic (`raw_pp`) | 1.86 [1.78–1.89] | 44.5 [43.5–45.5] | 8.92 [8.04–10.4] | 0,0,0,0,0 | 64.6 [63.0–66.2] | 386 [382–394] | 0 [0–0] | - |

#### w11_fqe32, x64 (Intel(R) Xeon(R) 6975P-C; fast500_rtt50_fqce_s_f64k, 32 peers; settings11-w11_fqe32-x64/bench-out/summary-w11_fqe32-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| paced (`one_paced`) | 1.78 [1.72–1.82] | 52.0 [46.1–61.2] | 23.8 [18.0–33.0] **worse than R** | 0,0,0,0,0 | 59.4 [58.9–60.2] **better than R** | 375 [368–384] | 0 [0–0] | 8.37 [8.07–8.52] |
| paced + train off (`one_paced_notrain`) | 1.84 [1.69–2.01] | 54.0 [40.2–71.4] | 26.0 [12.0–43.3] | 0,0,0,0,0 | 60.9 [60.4–62.9] **better than R** | 393 [381–398] | 0 [0–0] | 11.2 [10.8–11.3] |
| plain picoquic (`raw_pp`) | 1.84 [1.77–1.94] | 44.5 [42.1–48.0] | 8.72 [6.68–12.7] | 0,0,0,0,0 | 65.5 [64.6–66.5] | 389 [382–394] | 0 [0–0] | - |
#### w12_fqe32, arm64 (Neoverse-N2; fast500_rtt50_fqce_s_f64k, 32 peers; settings12-w12_fqe32-arm64/bench-out/summary-w12_fqe32-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`one`) | 1.66 [1.57–1.8] | 48.4 [42.9–58.3] | 20.0 [14.6–30.0] **worse than R** | 0,0,0,0,0 | 75.3 [70.8–77.2] **worse than R** | 358 [352–363] **worse than R** | 0 [0–0] | 16.9 [15.5–17.4] |
| paced (`one_paced`) | 1.56 [1.44–1.61] **better than R** | 117 [85.0–235] **worse than T, worse than R** | 88.8 [56.7–206] **worse than T, worse than R** | 1,0,0,0,0 | 59.7 [58.6–60.7] **better than T, better than R** | 364 [353–398] | 0 [0–0] | 15.2 [14.7–16.0] |
| train off (`one_notrain`) | 1.63 [1.6–1.74] | 53.7 [47.7–117] | 25.2 [19.3–88.4] **worse than R** | 0,0,0,0,0 | 75.9 [69.4–81.0] **worse than R** | 377 [364–381] **better than T** | 0 [0–0] | 19.1 [18.8–19.8] **worse than T** |
| paced + train off (`one_paced_notrain`) | 1.76 [1.71–1.82] | 128 [121–185] **worse than T, worse than R** | 99.5 [92.9–157] **worse than T, worse than R** | 0,0,2,0,1 | 60.3 [60.0–61.9] **better than T, better than R** | 389 [374–415] **better than T** | 3 [0–25.0] | 18.1 [17.7–18.5] **worse than T** |
| plain picoquic (`raw_pp`) | 1.83 [1.64–1.88] | 45.7 [44.2–48.3] | 10.5 [8.71–12.9] **better than T** | 0,0,0,0,0 | 65.5 [64.6–66.7] **better than T** | 378 [372–389] **better than T** | 0 [0–0] | - |

#### w12_fqe32, x64 (Intel(R) Xeon(R) 6975P-C; fast500_rtt50_fqce_s_f64k, 32 peers; settings12-w12_fqe32-x64/bench-out/summary-w12_fqe32-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`one`) | 1.45 [1.3–1.53] **better than R** | 84.9 [44.3–185] | 56.5 [16.0–157] | 0,0,1,0,0 | 85.7 [80.2–91.0] **worse than R** | 366 [360–375] | 0 [0–0] | 9.65 [9.42–9.84] |
| paced (`one_paced`) | 1.71 [1.65–1.81] **worse than T** | 50.0 [43.4–260] | 21.7 [15.1–232] | 0,0,0,1,0 | 60.6 [60.4–61.5] **better than T, better than R** | 375 [370–378] | 0 [0–0] | 8.67 [8.23–8.7] **better than T** |
| train off (`one_notrain`) | 1.43 [1.32–1.57] **better than R** | 70.6 [42.2–258] | 42.3 [14.0–230] | 1,0,0,0,0 | 87.0 [83.7–91.3] **worse than R** | 375 [373–379] | 0 [0–0] | 12.4 [12.1–12.6] **worse than T** |
| paced + train off (`one_paced_notrain`) | 1.79 [1.62–2] **worse than T** | 51.0 [41.0–97.2] | 22.7 [12.9–68.9] | 0,0,0,0,0 | 61.6 [60.9–62.5] **better than T, better than R** | 387 [380–394] **better than T** | 0 [0–0] | 11.0 [11.0–12.5] **worse than T** |
| plain picoquic (`raw_pp`) | 1.91 [1.64–1.97] **worse than T** | 44.4 [43.2–73.5] | 9.24 [8.44–38.7] | 0,0,0,0,0 | 65.3 [64.3–68.2] **better than T** | 395 [367–413] | 0 [0–0] | - |

#### w12_fqe16, arm64 (Neoverse-V3; fast500_rtt50_fqce_s_f64k, 16 peers; settings12-w12_fqe16-arm64/bench-out/summary-w12_fqe16-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`one`) | 1.24 [1.07–1.4] | 48.8 [41.5–52.8] | 20.8 [13.5–24.7] | 0,0,0,0,0 | 93.9 [91.0–95.0] **worse than R** | 370 [363–372] | 0 [0–0] | 4.29 [4.2–4.31] |
| paced (`one_paced`) | 1.58 [1.32–1.66] | 43.3 [38.1–72.7] | 15.2 [10.0–44.7] | 0,0,0,0,0 | 61.4 [60.2–61.7] **better than T, better than R** | 371 [358–382] | 0 [0–0] | 3.78 [3.75–3.81] **better than T** |
| train off (`one_notrain`) | 1.45 [1.18–1.59] | 44.2 [41.0–68.6] | 16.2 [13.0–40.6] | 0,0,0,0,0 | 94.2 [92.4–96.7] **worse than R** | 377 [370–380] | 0 [0–0] | 5.99 [5.9–6.13] **worse than T** |
| paced + train off (`one_paced_notrain`) | 1.66 [1.14–1.75] | 60.9 [39.5–99.8] | 32.9 [11.4–71.8] | 0,0,0,0,0 | 61.7 [60.8–62.7] **better than T, better than R** | 381 [368–391] | 0 [0–0] | 5.33 [5.25–5.37] **worse than T** |
| plain picoquic (`raw_pp`) | 1.79 [1.39–1.94] | 43.6 [42.4–54.6] | 8.21 [7.37–18.9] | 0,0,0,0,0 | 66.3 [64.5–70.6] **better than T** | 375 [371–394] | 0 [0–0] | - |

#### w12_fqe16, x64 (AMD EPYC 7763 64-Core Processor; fast500_rtt50_fqce_s_f64k, 16 peers; settings12-w12_fqe16-x64/bench-out/summary-w12_fqe16-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`one`) | 1.09 [1.06–1.18] **better than R** | 98.5 [43.0–111] | 70.3 [15.1–82.4] | 0,0,0,0,0 | 88.5 [86.3–92.2] **worse than R** | 364 [354–366] **worse than R** | 0 [0–0] | 11.6 [11.4–11.6] |
| paced (`one_paced`) | 1.42 [1.36–1.56] **worse than T** | 120 [39.9–233] | 91.7 [11.8–205] | 1,0,1,0,0 | 59.8 [58.5–59.9] **better than T, better than R** | 359 [354–372] | 0 [0–0] | 10.8 [10.3–10.8] **better than T** |
| train off (`one_notrain`) | 1.32 [1.04–1.34] **better than R** | 58.0 [41.9–162] | 29.9 [13.7–134] | 0,0,0,1,0 | 92.4 [87.0–93.2] **worse than R** | 369 [368–380] **better than T** | 0 [0–0] | 15.8 [15.6–16.2] **worse than T** |
| paced + train off (`one_paced_notrain`) | 1.51 [1.35–1.58] **worse than T** | 54.9 [38.5–65.2] | 26.8 [10.4–37.0] | 0,0,0,0,0 | 59.2 [57.5–60.0] **better than T, better than R** | 377 [369–383] **better than T** | 0 [0–0] | 14.9 [14.6–15.1] **worse than T** |
| plain picoquic (`raw_pp`) | 1.61 [1.53–1.83] **worse than T** | 44.0 [40.5–60.9] | 8.39 [6–25.5] | 0,0,0,0,0 | 65.0 [64.3–67.8] **better than T** | 377 [368–388] **better than T** | 0 [0–0] | - |
#### w11_net50, arm64 (Neoverse-N2; shaped50_rtt50_s, 1 peers; settings11-w11_net50-arm64/bench-out/summary-w11_net50-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 0.8 [0.76–0.86] **better than R** | 39.1 [38.8–39.7] **better than R** | 10.8 [10.6–11.5] **better than R** | 0,0,0,0,0 | 53.9 [50.7–54.6] | 44.7 [44.6–44.7] **worse than R** | 0 [0–0] | 8.34 [8.22–8.41] |
| paced (`paced`) | 0.91 [0.83–0.94] **better than R** | 39.2 [38.7–39.8] **better than R** | 10.9 [10.4–11.6] **better than R** | 0,0,0,0,0 | 31.0 [28.6–34.6] **better than T, better than R** | 44.6 [44.5–44.7] **worse than R** | 0 [0–0] | 7.19 [6.83–7.34] **better than T** |
| paced + train off (`paced_notrain`) | 1.31 [1.14–9.27] **worse than T** | 56.0 [42.2–65.6] **worse than T** | 27.8 [14.0–37.4] **worse than T** | 0,0,0,0,0 | 43.9 [39.2–47.0] **better than T** | 46.5 [46.5–46.5] **better than T, worse than R** | 0 [0–0] | 11.7 [11.6–12.1] **worse than T** |
| plain picoquic (`raw`) | 2.22 [0.95–9.26] **worse than T** | 66.2 [56.0–96.8] **worse than T** | 30.1 [19.9–60.8] **worse than T** | 0,0,0,0,0 | 62.4 [47.0–69.7] | 46.7 [46.7–46.7] **better than T** | 0 [0–0] | - |

#### w11_net50, x64 (AMD EPYC 9V74 80-Core Processor; shaped50_rtt50_s, 1 peers; settings11-w11_net50-x64/bench-out/summary-w11_net50-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 0.8 [0.77–0.87] **better than R** | 39.5 [38.9–40.3] **better than R** | 11.3 [10.7–12.1] **better than R** | 0,0,0,0,0 | 52.5 [49.9–57.4] | 44.7 [44.5–44.8] **worse than R** | 0 [0–0] | 5.8 [5.73–5.98] |
| paced (`paced`) | 0.92 [0.87–0.98] **better than R** | 38.9 [37.7–40.1] **better than R** | 10.7 [9.51–11.9] **better than R** | 0,0,0,0,0 | 30.0 [26.4–33.2] **better than T, better than R** | 44.6 [44.5–44.7] **worse than R** | 0 [0–0] | 4.98 [4.9–5.14] **better than T** |
| paced + train off (`paced_notrain`) | 4.43 [2.54–7.33] **worse than T, better than R** | 58.4 [57.4–73.0] **worse than T** | 30.1 [29.3–44.9] **worse than T** | 0,0,0,0,0 | 41.7 [38.3–50.9] | 46.5 [46.4–46.6] **better than T** | 0 [0–0] | 9.95 [9.75–10.2] **worse than T** |
| plain picoquic (`raw`) | 11.3 [7.89–13.0] **worse than T** | 78.6 [60.2–101] **worse than T** | 42.6 [24.3–65.1] **worse than T** | 0,0,0,0,0 | 71.8 [50.3–78.5] | 46.7 [46.4–46.8] **better than T** | 0 [0–0] | - |

#### w11_wifi, arm64 (Neoverse-N2; wifi100_rtt10_s, 1 peers; settings11-w11_wifi-arm64/bench-out/summary-w11_wifi-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 3.59 [2.06–4.33] **better than R** | 24.2 [23.2–24.8] **better than R** | 16.0 [15.1–16.7] **worse than R** | 0,0,0,0,0 | 18.2 [17.9–18.8] **better than R** | 94.0 [93.9–94.1] | 0 [0–0] | 6.4 [6.3–6.54] |
| paced (`paced`) | 2.57 [2.31–4.59] **better than R** | 27.1 [24.1–28.3] | 18.9 [15.9–20.2] **worse than R** | 0,0,0,0,0 | 20.8 [20.5–22.0] **worse than T** | 94.1 [93.8–94.2] | 0 [0–0] | 5.63 [5.49–5.78] **better than T** |
| paced + train off (`paced_notrain`) | 12.3 [11.8–15.2] **worse than T** | 25.8 [25.0–27.4] **worse than T** | 17.6 [16.9–19.3] **worse than T, worse than R** | 0,0,0,0,0 | 20.0 [19.1–21.2] **worse than T** | 94.4 [94.2–94.4] **better than T** | 0 [0–0] | 13.5 [13.3–13.9] **worse than T** |
| plain picoquic (`raw`) | 13.4 [12.4–14.7] **worse than T** | 26.6 [26.0–28.3] **worse than T** | 10.4 [9.72–12.0] **better than T** | 0,0,0,0,0 | 21.2 [19.9–22.4] **worse than T** | 94.6 [94.1–94.6] | 0 [0–0] | - |

#### w11_wifi, x64 (Intel(R) Xeon(R) 6975P-C; wifi100_rtt10_s, 1 peers; settings11-w11_wifi-x64/bench-out/summary-w11_wifi-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 3.32 [2.11–4.03] **better than R** | 24.1 [23.2–25.7] **better than R** | 15.9 [15.1–17.7] **worse than R** | 0,0,0,0,0 | 18.1 [17.1–19.5] **better than R** | 94.2 [94.1–94.2] **worse than R** | 0 [0–0] | 3.07 [2.91–3.27] |
| paced (`paced`) | 4.36 [2.29–7.55] **better than R** | 26.3 [26.1–27.3] **worse than T** | 18.1 [18.0–19.1] **worse than T, worse than R** | 0,0,0,0,0 | 20.0 [19.7–21.3] **worse than T** | 94.2 [94.2–94.3] **worse than R** | 0 [0–0] | 2.69 [2.43–2.95] |
| paced + train off (`paced_notrain`) | 13.8 [12.7–14.8] **worse than T** | 27.1 [26.4–28.6] **worse than T** | 18.9 [18.2–20.4] **worse than T, worse than R** | 0,0,0,0,0 | 21.2 [20.1–22.0] **worse than T** | 94.2 [94.2–94.4] | 0 [0–0] | 7.77 [7.39–7.85] **worse than T** |
| plain picoquic (`raw`) | 13.4 [8.71–14.4] **worse than T** | 27.5 [27.0–29.3] **worse than T** | 11.1 [10.6–12.9] **better than T** | 0,0,0,0,0 | 21.4 [21.2–22.9] **worse than T** | 94.6 [94.4–94.6] **better than T** | 0 [0–0] | - |

#### w11_f200, arm64 (Neoverse-N2; fast200_rtt150_s, 1 peers; settings11-w11_f200-arm64/bench-out/summary-w11_f200-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 9.49 [4.95–11.3] **better than R** | 136 [120–141] **better than R** | 53.6 [38.2–58.4] | 0,0,0,0,0 | 68.9 [54.2–70.9] **better than R** | 185 [183–186] | 856 [622–1022] | 3.81 [3.79–3.88] |
| paced (`paced`) | 7.79 [6.08–11.2] **better than R** | 134 [131–136] **better than R** | 51.2 [48.0–53.2] **better than R** | 0,0,0,0,0 | 67.9 [64.5–68.7] **better than R** | 186 [185–186] | 650 [1–947] | 3.63 [3.54–3.75] **better than T** |
| paced + train off (`paced_notrain`) | 9.1 [8.11–11.2] **better than R** | 137 [130–148] | 54.9 [47.5–66.0] | 0,0,0,0,0 | 68.0 [60.7–79.5] | 185 [185–185] | 811 [1–901] | 9.22 [9.19–9.38] **worse than T** |
| plain picoquic (`raw`) | 13.1 [11.8–15.8] **worse than T** | 154 [145–157] **worse than T** | 64.1 [55.7–67.0] | 0,0,0,0,0 | 87.0 [72.9–93.9] **worse than T** | 186 [184–187] | 696 [622–1144] | - |

#### w11_f200, x64 (AMD EPYC 9V45 96-Core Processor; fast200_rtt150_s, 1 peers; settings11-w11_f200-x64/bench-out/summary-w11_f200-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 9.26 [5.06–10.9] **better than R** | 153 [128–219] | 70.3 [45.8–136] | 0,0,1,0,1 | 82.3 [64.5–136] | 185 [184–185] | 750 [497–957] | 1.58 [1.55–1.76] |
| paced (`paced`) | 10.2 [5.17–10.8] **better than R** | 150 [132–327] | 67.3 [49.2–244] | 0,1,0,0,0 | 90.3 [69.0–221] | 185 [183–185] | 823 [626–1022] | 1.52 [1.49–1.83] |
| paced + train off (`paced_notrain`) | 10.2 [8.4–10.8] **better than R** | 140 [132–162] | 57.3 [49.9–80.1] | 0,0,0,0,0 | 92.0 [76.7–127] | 185 [184–185] | 712 [4–1097] | 4.94 [4.86–4.97] **worse than T** |
| plain picoquic (`raw`) | 15.6 [13.8–19.6] **worse than T** | 162 [151–181] | 72.6 [60.7–91.5] | 0,0,0,0,0 | 111 [96.2–145] | 185 [183–186] | 1096 [765–1665] | - |

#### w11_n500, arm64 (Neoverse-V3; net500_rtt300_s, 1 peers; settings11-w11_n500-arm64/bench-out/summary-w11_n500-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 3.75 [3.74–4.06] **worse than R** | 225 [224–226] **better than R** | 68.0 [67.0–68.5] **worse than R** | 0,0,0,0,0 | 174 [170–188] | 444 [440–446] | 10721 [10418–13481] | 2.01 [2–2.02] |
| paced (`paced`) | 3.91 [3.54–4.04] | 224 [224–225] **better than R** | 67.0 [66.6–67.8] **worse than R** | 0,0,0,0,0 | 175 [165–184] | 440 [439–445] | 10907 [10322–11041] | 2.02 [2–2.02] |
| paced + train off (`paced_notrain`) | 3.91 [3.55–4.05] | 224 [223–225] **better than R** | 66.6 [66.0–67.9] **worse than R** | 0,0,0,0,0 | 169 [128–176] | 446 [439–450] | 10592 [5768–10812] | 3.55 [3.52–3.56] **worse than T** |
| plain picoquic (`raw`) | 3.36 [3.3–3.56] **better than T** | 228 [227–229] **worse than T** | 63.2 [62.1–64.0] **better than T** | 0,0,0,0,0 | 170 [165–193] | 447 [445–455] | 10553 [2812–10863] | - |

#### w11_n500, x64 (INTEL(R) XEON(R) PLATINUM 8573C; net500_rtt300_s, 1 peers; settings11-w11_n500-x64/bench-out/summary-w11_n500-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 3.85 [3.83–4.13] **worse than R** | 226 [225–226] **better than R** | 68.4 [67.7–68.9] **worse than R** | 0,0,0,0,0 | 171 [137–190] | 444 [441–452] | 10289 [7023–11701] | 3.45 [3.42–3.64] |
| paced (`paced`) | 3.96 [3.81–4.14] **worse than R** | 225 [225–225] **better than T, better than R** | 67.5 [67.5–67.6] **better than T, worse than R** | 0,0,0,0,0 | 168 [137–185] | 441 [439–449] | 10482 [6993–11251] | 3.49 [3.36–3.76] |
| paced + train off (`paced_notrain`) | 3.95 [3.72–4.26] **worse than R** | 224 [224–225] **better than R** | 67.3 [66.8–67.8] **worse than R** | 0,0,0,0,0 | 166 [160–178] | 439 [438–448] | 10485 [9837–10773] | 5.72 [5.49–6.09] **worse than T** |
| plain picoquic (`raw`) | 3.4 [3.22–3.58] **better than T** | 227 [227–228] **worse than T** | 62.6 [61.9–62.8] **better than T** | 0,0,0,0,0 | 173 [162–197] | 449 [442–451] | 11148 [2812–11993] | - |

#### w11_lan1g, arm64 (Neoverse-N2; lan1g_rtt0.5_s, 1 peers; settings11-w11_lan1g-arm64/bench-out/summary-w11_lan1g-arm64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 0.81 [0.71–0.89] | 1.65 [1.49–2.33] | 0.92 [0.73–1.67] | 0,0,0,0,0 | 1.43 [1.28–1.81] | 936 [929–946] | 0 [0–0] | 5.86 [5.54–5.94] |
| paced (`paced`) | 0.7 [0.66–0.86] | 1.83 [1.67–2.13] | 1.1 [1–1.5] | 0,0,0,0,0 | 1.48 [1.41–1.66] | 935 [931–943] | 0 [0–0] | 5.25 [4.99–5.48] **better than T** |
| paced + train off (`paced_notrain`) | 0.74 [0.69–0.83] | 1.71 [1.6–2.03] | 1.08 [0.94–1.36] | 0,0,0,0,0 | 1.48 [1.16–2.36] | 930 [923–936] | 0 [0–0] | 5.81 [5.13–6.01] |
| plain picoquic (`raw`) | 0.72 [0.66–0.73] | 1.5 [1.29–2.09] | 1.11 [0.89–1.68] | 0,0,0,0,0 | 1.4 [1.35–1.71] | 930 [929–948] | 0 [0–1] | - |

#### w11_lan1g, x64 (Intel(R) Xeon(R) 6975P-C; lan1g_rtt0.5_s, 1 peers; settings11-w11_lan1g-x64/bench-out/summary-w11_lan1g-x64.json)

| candidate (case) | ev p50 | event p99, worst link (absolute) | worst-link p99 (added) | stalls | queue p99 | goodput | lost packets | tx CPU µs/KiB |
|---|---|---|---|---|---|---|---|---|
| today (`d3`) | 0.85 [0.7–0.91] | 1.88 [1.82–1.92] | 1.08 [1.06–1.17] | 0,0,0,0,0 | 1.31 [1.28–1.41] **better than R** | 936 [933–937] **better than R** | 0 [0–0] | 6.51 [6.34–6.78] |
| paced (`paced`) | 0.89 [0.65–0.97] | 1.91 [1.7–2.01] | 1.15 [0.88–1.25] | 0,0,0,0,0 | 1.33 [1.13–1.57] | 936 [936–936] **better than R** | 0 [0–0] | 6.45 [6.28–6.75] |
| paced + train off (`paced_notrain`) | 0.79 [0.66–0.92] | 1.88 [1.49–1.93] | 1.05 [0.68–1.13] | 0,0,0,0,0 | 1.3 [0.92–1.4] **better than R** | 936 [936–937] **better than R** | 0 [0–0] | 6.53 [6.34–6.93] |
| plain picoquic (`raw`) | 0.98 [0.71–1.02] | 2.32 [1.69–2.52] | 1.66 [1.13–1.94] | 0,0,0,0,0 | 1.79 [1.42–2.03] **worse than T** | 931 [930–932] **worse than T** | 0 [0–1] | - |

## The answer

Ten settings limit the design somewhere in the range, by the flip rule. Three of them (train mode, GSO and our in-flight cap) are trade-offs, so turning them the other way costs something measurable too. Rapid start (`R`), already decided in D3, was confirmed. Every other setting in the inventory either never binds in the range or was measured and did not limit.

Three later sections add to this. "Many peers: cause" (R5) finds where the 32-peer delay comes from. "Many peers: our stack vs plain picoquic" (R7) finds which of our settings adds to it and what the excess losses are. "Full impact of proposed changes" (R6) measures four proposed changes on every link type. "Many peers: status" (R8–R11) finds that our receivers' per-read progress writes raise our sender's bandwidth estimate and overfill a shared FIFO. It tests paced progress as the fix. With paced progress, ours is no worse than plain picoquic or d3 in these cases:
- on the FIFO at 8–32 peers;
- behind fq_codel at 8 peers;
- on Wi-Fi, on absolute delays.

Two gaps remain against plain picoquic, measured fairly:
- behind fq_codel at 16–32 peers, ours' worst link waits longer, and ours has lone stalls that plain picoquic does not;
- ours' goodput is 0.5–5% lower on every shaped single link, where ours leaves the link idle more often (likely the cause).

Plain picoquic stalls behind fq_codel too, so stalls are not ours alone. Wave 11 (R11) and the side run (R12) turned train mode off with paced progress: train off buys back some goodput at several times the event delay and CPU, so train mode stays on. "The final pick" (above) closes the audit: D3 plus paced progress.

**Limiting, proven by a flip** (x64 / arm64 medians):

1. **Our in-flight cap being off (D3) when many peers share one FIFO bottleneck** (E2).
   - **32 peers, 500 Mbit/s × 50 ms:** events wait +55 to +80 ms at the median in all four runs. With the cap on, the median falls to +19 to +22 ms: R3 56.6 → 22.4 / 79.7 → 19.6, R4 75.9 → 22.3 / 75.0 → 19.3. The worst link's p99 goes from 85–126 to 22–24 ms. Goodput does not move.
   - **32 peers on a 1 Gbit/s LAN:** bucket drops go from 3,033 / 767 to 0, the worst p99 from 271 / 135 to 15 / 12 ms, and goodput rises 3.9% / 2.2%.
     - That gain is likely the test's receivers instead: with 2 receiver processes and no cap there were 0 drops and a worst p99 of 7.7 / 6.5 ms (R5).
   - **Where the delay comes from (R5):** queue in the deep FIFO bucket.
     - picoquic's BBR builds it without our stack, and our stack builds more.
     - Behind fq_codel the median is +1.5 ms without the cap. There the cap adds queue and drops, and it stalled one link in 5 of 20 runs.
   - **The cap's own cost:**
     - one link at 50 Mbit/s × 150 ms: ev p99 +7.6 / +9.8 ms, and x64 ev p50 4.1 → 35.2 ms;
     - 8 peers: arm64 ev p50 1.8 → 12.2 ms;
     - an unshaped LAN with 32 peers: x64 goodput −17%.
2. **The stock kernel buffer limit, 212,992 B, when the node lacks CAP_NET_ADMIN** (E7, H1).
   - On an unshaped LAN at 4–7 Gbit/s, goodput fell 10.6% / 15.7% (R2) and 13.0% / 9.9% (R3), with 229–653 receive drops per run.
   - Nothing moved at 1 Gbit/s or at 500 Mbit/s.
3. **The 64 KiB cap on BBR's send quantum** on one link at 4–7 Gbit/s (C8).
   - 256 KiB gave +11.5% / +5.9% goodput (R1), and +2.0% / +7.6% in R6.
   - Cost: +1.3 / +1.3 ms event p50 on a 1 Gbit/s LAN (R6, moved on both), and +1.0 ms p50 and +1.8 ms p99 on arm64 in R1.
   - No effect with 8 or 32 peers, or on any shaped link (R6).
4. **BBR's 1 ms send quantum with 32 peers** (C8). The sender's one thread is CPU-bound there.
   - 4 ms raised unshaped-LAN goodput 19% / 62% (R3) and 18% / 55% (R4).
   - Together with the cap: events +18 ms instead of +76 at 500 Mbit/s, CPU −15% / −21%, and arm64 unshaped-LAN goodput +39%.
   - Without the cap it costs +57 / +70 ms at 8 peers.
5. **The path MTU reset with picoquic's default PMTUD policy `basic`** (B4, A5, B3).
   - After burst drops, packets stay at 1,252–1,330 B for the rest of the connection.
   - `required` restores 1,471 B: goodput +9.2% / +4.6% and CPU −9% / −5%.
   - At 3% random loss on a LAN, `required` raises packets from 1,181 / 1,153 to 1,274 / 1,274 B, with no goodput move (R6).
   - R6 found no cost on any of 14 link types.
6. **picoquic's 10 ms `max_ack_delay` inside the loss timers** (B11).
   - A lone lost event on a 0.5 ms LAN waits 11.2 / 11.9 ms at p99; with 1 ms, 2.25 / 2.23 ms.
   - On 10 ms Wi-Fi the gain is only 2.4 / 2.9 ms.
   - Cost: 128–132 spurious retransmissions per run on the LAN; goodput and CPU unchanged.
   - R6 repeated it (11.3 → 2.35 / 11.9 → 2.22 ms) and found no other move on 14 link types.
7. **Train mode** (A1, a known cost). It costs 3.8–4.5% goodput at 50 Mbit/s, but turning it off made event delay and CPU worse everywhere at ≤150 ms. **Keep it.**
   - With 32 peers on a FIFO bottleneck it makes most of our extra queue over plain picoquic (R7): off, ev p50 86.3 → 67.1 / 67.1 → 36.0 ms and goodput +9% / +12% (moved), at +74% / +33% stack CPU.
8. **Initial cwnd of 10 packets** (B7). Small: t90 1,510 → 1,210 ms on arm64 at 50 Mbit/s × 300 ms; x64's ranges touch, and 500 Mbit/s × 300 ms did not move.
9. **Our stack's ECN being off** (F30). It sends Not-ECT and hands picoquic no ECN bits, so BBR's reaction to CE never fires.
   - Behind an ECN-marking fq_codel at 500 Mbit/s × 300 ms, turning it on cut the event p99 from 297 / 291 to 67 / 67 ms and the losses from 2,995 / 2,937 to 1 / 1 (R6, moved).
   - That 500 Mbit/s × 300 ms gain is likely mostly a bench artifact (R7 Q3). The bench's CoDel drops a whole GSO train of up to 33 packets at once; with single-packet drops (GSO off) the same link gives 66.8 / 66.6 ms without ECN. Drops → 0 on every row still stands.
   - Nothing moved against it on any row.
   - This setting was missing from the first inventory; the many-peer follow-up found it.
10. **GSO** (E13), with 32 peers on a FIFO bottleneck. Off, the extra queue is gone: ev p50 86.3 → 2.8 / 67.1 → 1.4 ms (R7, moved).
    - Likely because the sender becomes CPU-bound: the stack thread goes from 0.38 to 0.71 and from 0.67 to 0.92 of a core.
    - Plain picoquic keeps GSO and a small queue, so this is a trade-off, not a candidate. **Keep it.**

**Confirmed, already decided:** without `R` (rapid start on), events wait +57 to +59 ms at 200 Mbit/s × 150 ms and +133 to +145 ms at 500 Mbit/s × 300 ms (R1).

**Measured, not limiting:**

| Setting | Result |
|---|---|
| ACK frequency, and its gap | No move |
| BBR flags E, H, L, A | No move |
| BBR flag D | Turning it off is far worse: +184 to +189 ms at 150 ms |
| Wi-Fi shadow RTT | Worse |
| picoquic's Hystart start-up above 250 ms | BBR start-up there is slower: t90 +830 to +1,300 ms |
| 64 MiB stream window, 128 MiB connection window, 1 MiB first window | No move at 500 Mbit/s × 300 ms, clean or at 1% loss |
| `max_train_packets` 32 | 44 no move; 8 costs 16–33% |
| Padding | No move |
| Timer slack | No move |
| 32 MiB socket buffer itself | 4 and 128 MiB: no move |
| Preemptive repeat at 1% and 3% | No move |
| Send stalls | None in any run |
| MTU 1500 itself | Reached on every clean row |

### The open items, settled

**1. 32 peers at 500 Mbit/s × 50 ms, events +72–75 ms: stack, picoquic or test?**

- **Answered by R5; see "Many peers: cause".** It is queue in the deep FIFO bucket:
  - picoquic's BBR builds it without our stack: plain picoquic's events wait +57–62 ms, and its bucket p99 reaches 70–79 ms;
  - our stack builds more: +78–90 against +22–47 ms with equal receivers (moved on both runners in one job, on x64 in the other);
  - fq_codel removes it: +81 → +1.5 ms, with goodput unchanged (moved).
- **The test is not the cause at 500 Mbit/s × 50 ms.** Two receiver processes cut the receivers' run-queue wait 4–9× and left the delay as it was. On the 1 Gbit/s LAN, though, the receivers do cause the tail and the drops.
- **Our cap removes it on the FIFO bucket** (R3, R4: +55–80 → +19–22 ms, bucket p99 82–93 → 23–30 ms). Behind fq_codel the cap is not needed; there it adds queue and drops, and it stalled one link in 5 of 20 runs.
- **Not the per-link send unit:** `q4` alone moved the median only on arm64 (79.7 → 57.8 ms).
- **R7, with the same measure and the same receivers for both stacks:** our stack still builds more queue at 16 and 32 peers on the FIFO (moved).
  - Train mode makes most of it; with plain picoquic's values the gap is no longer measurable by the flip rule.
  - What remains is likely our receive path or our sender's per-send work. See "Many peers: our stack vs plain picoquic".
- **R8 qualifies R7.** Part of R7's queue was the bench's: its bottleneck queued whole GSO trains. On the split bench the rest closes when progress is paced, because per-read progress writes raise our sender's bandwidth estimate (the flip is proven; the chain in between is likely). See "Many peers: status".

**2. PMTUD `required`: does it restore the packet size, and at what cost?**

- **Yes.** With both buffers clipped, packets went from 1,252 / 1,330 B (basic) to 1,471 / 1,471 B (required), and goodput 4,783 → 5,223 / 3,702 → 3,874 Mbit/s (R3 w3_lanmax, moved).
- **Cost: none measured.** On 7 groups without a reset, `pmtud_req` moved no goodput, event delay or CPU on either runner. The only move was one job's bucket drops (long500 arm64, 251 → 420).
- The drops themselves remain, so required recovers about half of the clip's loss.
- **R6, on 14 link types:** no cost moved on both runners. At 3% loss on a LAN it raised packets from 1,181 / 1,153 to 1,274 / 1,274 B (moved), with no goodput move.

**3. The socket-buffer clip on arm64.** It limits on arm64 as on x64:

| Job (arm64) | Buffers clipped | Goodput, Mbit/s |
|---|---|---|
| R2 w2_lanmax (Neoverse-V3) | both | 5,268 → 4,443 (−15.7%) |
| R3 w3_lanmax (Neoverse-N2) | both | 4,107 → 3,702 (−9.9%) |
| R1 lanmax | receive only | 4,066 → 3,657 (−10.1%) |

All three moved. At 1 Gbit/s (R1 lan1g, R2 w2_lan1g) and with 8 or 32 peers at 500 Mbit/s, nothing moved.

**4. Hystart above 250 ms.** Not limiting; picoquic's choice is the better one. Forcing BBR's own start-up at 300 ms (`longrtt`) was worse on every long group, both runners (all moved):

| Group | t90, ms | Goodput, Mbit/s |
|---|---|---|
| long50 | 1,500 → 2,340 / 1,510 → 2,340 | 44.3 → 43.5 / 44.4 → 43.7 |
| long500 | 2,460 → 3,410 / 2,100 → 3,400 | 443 → 433 / 447 → 433 |
| long500loss | | 385 → 365 / 397 → 350 |

**5. The tail-loss extra 10 ms.** Limiting on a LAN, as item 6 above.

- **What it is:** the 10 ms is the peer's `max_ack_delay`, which picoquic adds to both the PTO and the RACK timer (timing.c:282–283; loss_recovery.c:586).
- **Measured** (R4, 3% loss so the p99 falls among lost events):
  - LAN: 11.2 / 11.9 → 2.25 / 2.23 ms with 1 ms;
  - Wi-Fi: 32.8 / 33.1 → 30.4 / 30.2 ms.
- **R6 repeated it** on 14 link types: 11.3 → 2.35 / 11.9 → 2.22 ms on the LAN, with no other move.

**6. BBR's send unit at ≥5 Gbit/s.** Limiting, as items 3 and 4 above.

- One link, 64 KiB → 256 KiB: +11.5% / +5.9% goodput (R1 lanmax, 7,211 → 8,037 / 4,066 → 4,304).
- 32 peers: the 1 ms ratio leaves the sender CPU-bound (1.5 packets per send at 500 Mbit/s; 4.0 µs/KiB × 2 Gbit/s ≈ one core on arm64). 4 ms relieves it (+19% / +62% on the unshaped LAN, R3).
- The 10 Gbit/s case itself was not reached; see "Not measured".


## Part 1 and Part 2: the inventory, with final verdicts

The link range is the one in the brief:

- **Wired LAN:** 1–10 Gbit/s at under 1 ms.
- **Wi-Fi:** 50–600 Mbit/s at 2–10 ms, with jitter and ACK aggregation.
- **Internet:** 10–500 Mbit/s at 50–300 ms, clean and at 1% loss.
- **Many links:** 8 and 32 peers.
- **Record mix:** events, small state, 4 KiB, 64 KiB, 1 GiB.

The numbers used throughout:

| Quantity | Value |
|---|---|
| Packet at a 1500-byte MTU | 1472 B of UDP payload (IPv4) |
| Packet rate at 10 Gbit/s | 833 k packets/s |
| Packet rate at 1 Gbit/s | 83 k packets/s |
| Largest bandwidth-delay product (BDP) in the range | 500 Mbit/s × 300 ms = 18.75 MB (12,700 packets) |
| Largest Wi-Fi BDP | 600 Mbit/s × 10 ms = 0.75 MB |
| Largest LAN BDP | 10 Gbit/s × 1 ms = 1.25 MB |

**Final verdicts:**

- **L**: limiting, proven by a flip; the row says where and by how much.
- **NM**: measured, not limiting. The candidate did not move the result, or moved it the wrong way.
- **N**: never binds in the range; the arithmetic is in the row.
- **K**: a known cost, measured in an earlier run (cited).
- **U**: may bind, but not measured; the reason is in the row, and any cause is only "likely".
- **X**: also an experiment or work-in-progress flag upstream.

A row that only points to another row carries that row's verdict, named.

"Ours" is what `pi/N1` sets. "pq" is picoquic's own default.

### A. picoquic calls (every `picoquic_set_*`, `picoquic_enable_*` and related entry point in `picoquic.h`)

| # | Setting | Ours / pq default | What it limits | Binds when | Source | Final verdict and proof |
|---|---|---|---|---|---|---|
| A1 | `picoquic_set_packet_train_mode` | on / off | The pacer releases a train only once the bucket holds min(bucket_max, 10 packet-times) | Always | picoquic.h:658; pacing.c:80–88; loop.cpp:177 | **L, a trade-off: keep it on.** With trains off, goodput at 50 Mbit/s rose 3.8–4.5% (moved). R1 figures: trains50 44.9 → 46.9 / 45.0 → 46.9; trains150 44.8 → 46.8 / 45.1 → 46.8; long50 44.3 → 46.2 / 44.4 → 46.1. **Turning trains off made events worse** (moved): trains150 ev p99 33.5 → 55.9 / 33.8 → 58.2; trains50 11.7 → 26.1 / 10.9 → 37.2; wifi100 ev p50 3.0 → 11.5 / 2.5 → 14.1; hub8 ev p50 2.5 → 48.9 / 1.7 → 47.4. CPU rose ×1.2–2.7 everywhere. At 200 Mbit/s × 150 ms it went the other way: trains cost events (arm64 ev p50 8.8 → 4.7 with trains off, moved; x64 not moved) and gained goodput (186 → 180 / 186 → 183 off, moved). **R7:** with 32 peers on a FIFO bottleneck, off cut ev p50 86.3 → 67.1 / 67.1 → 36.0 ms, the worst p99 123 → 79.3 / 87.2 → 69.8 ms, and raised goodput 371 → 404 / 354 → 397 Mbit/s (all moved), at 0.38 → 0.66 / 0.67 → 0.89 cores of stack CPU. It is most of our extra queue over plain picoquic. |
| A2 | `picoquic_set_default_congestion_algorithm(_by_name/_ex)`, options | BBR, "" (D3: "R") / newreno | Start-up, re-probing, queue | Rapid start's quick re-probe after start-up | loop.cpp:167–175; bbr.c:493–610 | **L, known; already removed by D3's `R`.** Without R (row `rapid`, R1): trains200 ev p50 8.7 → 65.5 / 8.8 → 67.4 and goodput 186 → 182 / 186 → 181; long500 ev p50 3.7 → 149 / 3.8 → 137 (all moved). Not moved at 50 Mbit/s (trains50, trains150, long50, trains10). Earlier run: N1-queue 49718763938. X |
| A3 | `picoquic_set_max_data_control` | 128 MiB / 0 | Connection credit, sliding (re-granted at 3/4 used) | 128 MiB < 2–4 × BDP | loop.cpp:180; sender.c:3076–3082 | **N:** 134 MB / 18.75 MB = 7.2 × the largest BDP. **NM:** 512 MiB (`win256`, R1 long500, long500loss) moved no goodput: 443 → 444 / 447 → 446 and 385 → 395 / 397 → 393. |
| A4 | `picoquic_set_mtu_max` | 1500 / 0 (probe to 1440) | Largest packet 1472 B; no jumbo frames (B1) | A 9000-byte LAN | loop.cpp:181; sender.c:1270–1309 | **NM for 1500 itself:** path MTU discovery reaches 1,472 B on every clean row. **Packet-size slope**, from `mtu1280` (1,252 B) in R1: lanmax goodput 7,211 → 6,439 / 4,066 → 3,672 (−10.7%, not beyond the spread / −9.7%, moved); lan1g x64 945 → 936 (moved). Jumbo frames: U (B1), likely a gain at ≥4 Gbit/s. |
| A5 | `picoquic_set_default_pmtud_policy` | not called / basic | Whether 1472 B is re-reached after a reset (B4). Under basic, our callback streams leave `nb_bytes_queued` at 0, so a probe goes only when nothing waits | A transfer that loses its MTU | sender.c:1312–1352, 2711–2722; streams.c:412 | **L after a reset.** With clipped buffers (R3 w3_lanmax), basic leaves 1,252 / 1,330 B per packet. `required` restores 1,471 / 1,471 B and goodput 4,783 → 5,223 (+9.2%) / 3,702 → 3,874 (+4.6%), both moved. **Without a reset:** `pmtud_req` moved no goodput or event delay in R1 lan1g, lanmax, trains150, trains200, long500, long500loss or loss50. The only move was long500 arm64 bucket drops, 251 → 420. **R6, against D3 on 14 link types:** no cost moved on both runners; at 3% loss on a LAN, 1,181 → 1,274 / 1,153 → 1,274 B per packet and 8% / 11% fewer packets (moved). |
| A6 | `picoquic_set_default_padding` / `picoquic_set_padding_policy` | not called / multiple 0, minimum 39 | A short packet ends a GSO train | Short packets in a burst | quicctx.c:699; sender.c:179–199, 3845–3858 | **NM:** `pad` (R1 lan1g, lanmax) moved no goodput, delay or CPU on either runner. |
| A7 | `picoquic_set_cwin_max` | not called / UINT64_MAX | — | — | quicctx.c:1001–1005 | **N** |
| A8 | `picoquic_set_priority_limit_for_bypass` | 0 (off) / off | Streams below the limit skip cwnd and pacer | When set | link.cpp:99, 296 | **K:** +105 ms median at 50 ms, −20 to −33% goodput (N1-controllers 49524113351). X |
| A9 | `picoquic_set_default_datagram_priority` | not called / 9 | Datagrams and channels take turns | — | picoquic.h:1603–1622 | **N:** a datagram waits at most one channel packet (12 µs at 1 Gbit/s, 240 µs at 50 Mbit/s). |
| A10 | `picoquic_set_stream_priority` / `picoquic_set_default_priority` | control 0, events 2, channels 9 FIFO / 9 | Order, not rate | FIFO at 9 | link.cpp:324; quic_impl.hpp:35–36 | **K:** FIFO serialises channels (N1-d1check 49577510213). **N** for rate. |
| A11 | `picoquic_set_preemptive_repeat_policy` | not called / off | No early resend of data still in flight | A tail loss | picoquic.h:1791–1794 | **NM at 1%:** `repeat` moved nothing in R1 loss50 or long500loss, nor in R2 w2_wifiloss. At 3%, `tl_repeat` (R4 w4_lanloss, w4_wifiloss) moved neither lone-event delay (11.2 → 11.2 / 11.9 → 11.3 ms on the LAN) nor goodput. |
| A12 | `picoquic_set_feedback_loss_notification` | not called / off | — | — | picoquic.h:1929 | **N** |
| A13 | `picoquic_set_default_idle_timeout` | 30 s / 30 s | Liveness | — | loop.cpp:178 | **N** |
| A14 | `picoquic_enable_keep_alive` | 10 s | One packet per 10 s | — | link.cpp:130 | **N** |
| A15 | `picoquic_set_default_handshake_timeout` | 5 s (bench 4 s) / 30 s | Give-up time of a dial | Handshake > 5 s | loop.cpp:179 | **N:** 300 ms × 2 RTT = 0.6 s; three Initial losses in a row at 1% is 1e-6. |
| A16 | `picoquic_set_cookie_mode` | 2 / 0 | — | — | loop.cpp:176 | **N** |
| A17 | `picoquic_set_max_half_open_retry_threshold` | not called / 64 | A Retry RTT past 64 half-open | >64 dials at once | picoquic_internal.h:100 | **N:** 32 peers < 64. |
| A18 | `picoquic_create` max connections / `picoquic_adjust_max_connections` | max(2 × max_links + 8, 256) | Connection table | >124 links | loop.cpp:20, 155 | **N:** 32 peers < 124. |
| A19 | `picoquic_set_default_crypto_epoch_length` / `picoquic_set_crypto_epoch_length` | not called / 2^22 packets | Key update interval | — | picoquic_internal.h:97 | **N:** one update every 5 s at 10 Gbit/s. |
| A20 | `picoquic_set_optimistic_ack_policy` | not called / one skipped number per 256 | — | — | quicctx.c:711 | **N** |
| A21 | `picoquic_set_default_bdp_frame_option` | not called / off | Careful resume; needs session tickets, which we don't store | — | bbr.c:2230–2237 | **N** in our use (a design option for reconnects). |
| A22 | `picoquic_set_default_multipath_option` | 0 | — | — | frames.c:3046 | **N** |
| A23 | spin-bit policy | default | — | — | — | **N** |
| A24 | `picoquic_set_default_lossbit_policy` | default | — | — | quicctx.c:1455 | **N** |
| A25 | `picoquic_set_default_address_discovery_mode` | 0 | — | — | — | **N** |
| A26 | connection-ID length and TTL | 8 B / unlimited | — | — | — | **N** |
| A27 | `picoquic_set_default_stateless_reset_min_interval` | 100 ms | — | — | picoquic_internal.h:90 | **N** |
| A28 | `picoquic_set_cipher_suite` / `picoquic_set_key_exchange` | AES-128-GCM first | CPU per KiB | — | — | **N:** the fastest with AES hardware, which both runners have. |
| A29 | `picoquic_set_random_initial` | 1 | — | — | — | **N** |
| A30 | `picoquic_set_accept_0rtt` | on, unused | — | — | — | **N** |
| A31 | `picoquic_set_default_tp` | ours | See B39–B44 | | loop.cpp:182–196 | Points to B39–B44: **N and K** |
| A32 | `picoquic_enable_path_callbacks(_default)` | on | — | — | loop.cpp:162 | **N** |
| A33 | `picoquic_set_client_authentication` | on | Handshake bytes | — | loop.cpp:165 | **N** |
| A34 | `picoquic_set_verify_certificate_callback` | our hook, ≤5 ms | Handshake time | — | tls.cpp:58–61 | **N:** at most +5 ms per handshake. |
| A35 | `picoquic_enforce_client_only` | when no listen address | — | — | loop.cpp:166 | **N** |
| A36 | `picoquic_open_flow_control` / `picoquic_set_app_flow_control` | our credit | See F21–F25 | | receive.cpp | Points to F21–F25: **NM and N** |
| A37 | `picoquic_mark_active_stream(_v2)` / `picoquic_mark_datagram_ready(_path)` | our data path; staging runs in the prepare callback | — | — | transmit.cpp:425–476 | **N:** "credit held" was 0.00 on every row in R1–R3. |
| A38 | `picoquic_request_forced_probe_up` / `picoquic_subscribe_pacing_rate_updates` | unused | — | — | picoquic.h:1955, 1989 | **N** |
| A39 | `picoquic_set_app_wake_time` | unused | — | — | picoquic.h:1053 | **N** |
| A40 | not-coalesced, direct-receive and high-priority stream marks | unused | — | — | picoquic.h:1479, 1547, 1587 | **N** |
| A41 | 36 entry points that size or time nothing (list below) | — | — | — | picoquic.h | **N** |

A41 covers these 36 entry points:

- **Logging:** `set_fuzz`, `set_log_level`, `use_unique_log_names`, `enable_sslkeylog`, `set_key_log_file(_from_env)`, `set_max_simultaneous_logs`.
- **TLS material:** `set_ticket_key`, `set_tls_certificate_chain`, `set_tls_root_certificates`, `set_null_verifier`, `set_client_cert_verification_policy`, `set_tls_key`, `set_use_exporter`.
- **ALPN, versions and callbacks:** `set_alpn_select_fn(_v2)`, `set_default_callback`, `set_desired_version`, `set_rejected_version`, `set_callback`.
- **Contexts and paths:** `set_app_path_ctx`, `set_app_stream_ctx`, `set_stream_path_affinity`, `set_path_status`, `subscribe_new_path_allowed`, `set_first_if_index`, `subscribe_to_quality_update(_per_path)`, `set_socket_fn`, `set_local_addr`.
- **Transport parameter plumbing:** `set_default_tp_value`, `set_transport_parameters`.
- **Others:** `disable_port_blocking`, `set_low_memory_mode` (a no-op), per-connection `set_congestion_algorithm(_ex)`, `disable_keep_alive`.

### B. picoquic constants (`#define PICOQUIC_*` that size or time anything) and default transport parameters

| # | Setting | Value | What it limits | Binds when | Source | Final verdict and proof |
|---|---|---|---|---|---|---|
| B1 | `PICOQUIC_MAX_PACKET_SIZE` | 1536 | No jumbo frames | A 9000-byte LAN | picoquic_internal.h:36 | **U:** a compile-time buffer size used everywhere. The slope (A4: 15% smaller packets cost ~10% at 4–7 Gbit/s) makes a jumbo gain likely on a jumbo LAN. |
| B2 | `PICOQUIC_PRACTICAL_MAX_MTU` | 1440 | Default TP and probe | — | picoquic_internal.h:42 | **N:** overridden by mtu_max 1500. |
| B3 | `PICOQUIC_INITIAL_MTU_IPV4/IPV6` | 1252 / 1232 | Packet size until PMTUD succeeds, and after a reset | After B4 | picoquic.h:152–153 | **L, with B4 and A5:** the size kept after a reset (R3 w3_lanmax: 1,252 / 1,330 B, against 1,471 with `required`). |
| B4 | `PICOQUIC_MTU_LOSS_THRESHOLD` and the timer reset | 10 | Path MTU back to 1252 after >10 full-size losses with no full-size ACK between, or after any PTO | Burst drops | loss_recovery.c:874–893; frames.c:3964–3969 | **L (seen directly):** in R2 w2_lanmax `sock208k_both`, repeat 0, payload per packet was 1,434 B until the receive drops, then 1,210 B to the end. Medians: R2 1,279 / 1,263 B; R3 1,252 / 1,330 B. Start-up overflow at 150 ms (`d3`, 271–806 drops) did not trigger it: 1,462 / 1,470 B. **Random loss of 3% does trigger it:** every row in R4 w4_lanloss and w4_wifiloss averaged 1,143–1,290 B per packet, against 1,449–1,459 B at 1% (R1, R2). **R6:** `required` raised the LAN rows to 1,274 / 1,274 B (from 1,181 / 1,153, moved), with 8% / 11% fewer packets and no goodput or delay move. The Wi-Fi rows stayed at 1,290 B with either policy. |
| B5 | `PICOQUIC_ENFORCED_INITIAL_MTU` | 1200 | Handshake padding | — | picoquic_internal.h:39 | **N** |
| B6 | `PICOQUIC_MIN_STREAM_DATA_FRAGMENT` | 512 | Smallest tail fragment | — | frames.c:2325 | **N:** at most 512 of 1,472 B, and only at a stream's end. |
| B7 | `PICOQUIC_CWIN_INITIAL` | 10 × 1536 | Start-up from 15 KB | Long paths | picoquic_internal.h:92 | **L on one runner, small.** `cwin32` (R1 long50, 50 Mbit/s × 300 ms): t90 1,500 → 1,210 ms (ranges touch) / 1,510 → 1,210 ms (moved). At 500 Mbit/s × 300 ms (long500): 2,460 → 2,060 / 2,100 → 1,720, not beyond the spread. Event delay and goodput did not move. |
| B8 | `PICOQUIC_CWIN_MINIMUM` | 2 × 1536 | Floor | — | picoquic_internal.h:93 | **N** |
| B9 | `PICOQUIC_INITIAL_RTT`, `INITIAL_RETRANSMIT_TIMER` | 250 ms | PTO before the first RTT sample | A lost Initial | picoquic_internal.h:55, 58 | **N** (handshake only) |
| B10 | `INITIAL_MAX_`, `LARGE_` and `MIN_RETRANSMIT_TIMER` | 1 s, 2 s, 50 ms | `MIN_` is never used | — | picoquic_internal.h:59–61 | **N** |
| B11 | PTO and RACK include the peer's `max_ack_delay` | TP 10 ms (`PICOQUIC_ACK_DELAY_MAX`) | A lone lost packet waits for a timer that includes +10 ms | A loss with nothing behind it (events between bursts) | timing.c:282–283; loss_recovery.c:575–590 | **L on a LAN; small on Wi-Fi.** In R4 (3% loss, 3,600 lone events, `--max-ack-delay-us 1000` against `tl_d3`): on a 1 Gbit/s × 0.5 ms LAN (w4_lanloss), a lost event's p99 delay fell from 11.2 / 11.9 to 2.25 / 2.23 ms (moved). On Wi-Fi at 100 Mbit/s × 10 ms (w4_wifiloss) it fell from 32.8 / 33.1 to 30.4 / 30.2 ms (moved); there the jitter term dominates (likely). Goodput and CPU did not move. Cost on the LAN: spurious retransmissions rose from 0–1 to 128–132 per run. **R6 repeated it on 14 link types:** 11.3 → 2.35 / 11.9 → 2.22 ms on the LAN and 32.8 → 30.5 / 33.2 → 30.2 ms on Wi-Fi (moved). Spurious retransmissions rose 0 → 126 / 140 at 3% loss on the LAN, and nothing else moved. |
| B12 | `PICOQUIC_ACK_DELAY_MAX` (local ACK delay) | 10 ms | ACK delay = min(RTT/4, 10 ms) | RTT > 40 ms | frames.c:3065–3082; timing.c:199 | **N** for rate: 10 ms ≪ the RTT where it caps. Its effect on the timers is B11. |
| B13 | ACK gap (frames.c) | packets in window / 4, … ≤ 64 | Fewer ACKs | Wi-Fi aggregation | frames.c:2992–3063 | **NM:** `noackfreq` (R1 wifi600, wifi100) moved no goodput or delay; the gap went from 135–142 to 64. |
| B14 | TP `min_ack_delay` | 1 ms | Turns ACK-frequency negotiation on | Always | quicctx.c:1456 | **NM:** as B13. |
| B15 | `PICOQUIC_BANDWIDTH_MEDIUM` | 16 Mbit/s | ACK-gap minimum | — | frames.c:3033 | **N** |
| B16 | `PICOQUIC_RACK_DELAY` | 10 ms | RACK reorder wait | — | loss_recovery.c:563–590 | Points to B11 |
| B17 | `PICOQUIC_TIMER_GRANULARITY` | 1 ms | — | — | picoquic_internal.h:65 | **N** |
| B18 | `PICOQUIC_PERSISTENT_CONGESTION_THRESHOLD` | 3 | Window collapse after 3 PTOs of loss | — | picoquic_internal.h:66 | **N** at ≤1% random loss |
| B19 | `PICOQUIC_SPURIOUS_RETRANSMIT_DELAY_MAX` | 1 s | — | — | picoquic_internal.h:84 | **N** |
| B20 | `MICROSEC_SILENCE_MAX` / `HANDSHAKE_MAX` / `WAIT_MAX` | 120 s / 30 s / 10 s | — | — | picoquic_internal.h:86–88 | **N** |
| B21 | `PICOQUIC_CID_REFRESH_DELAY` | 5 s | — | — | picoquic_internal.h:72 | **N** |
| B22 | `PICOQUIC_BANDWIDTH_ESTIMATE_MAX` | 80 Gbit/s | — | — | picoquic_internal.h:75 | **N** |
| B23 | `MAX_BANDWIDTH_TIME_INTERVAL_MIN/MAX` | 1 / 15 ms | Peak-rate sampling | — | pacing.c:215–221 | **N** |
| B24 | `PICOQUIC_MINRTT_THRESHOLD` / `MARGIN` | 128 µs | Delay signals off below it | rtt_min < 128 µs | picoquic_internal.h:81–82 | **N:** our LAN is ≥0.5 ms. |
| B25 | `TARGET_RENO_RTT` / `TARGET_SATELLITE_RTT` | 100 / 610 ms | Long-RTT start window | — | bbr.c:2137–2144 | Points to C12: **NM** |
| B26 | `PICOQUIC_MAX_PACKETS_IN_POOL` | 0x2000 | Free-list size, not a cap | >8,192 in flight | sender.c:233–247 | **N** for rate. At 500 Mbit/s × 300 ms goodput was 443–451 Mbit/s against raw picoquic's 449–454 (R1/R2 long500). |
| B27 | `PICOQUIC_SACK_LIST_PN_MAX_RANGES` | 128 | Oldest ranges forgotten | rate × RTT > 9.4 MB at 1% | sacks.c:226–241 | **U, likely not binding** (compile-time, the same in raw picoquic). Spurious retransmissions had a median of 1 per run at 500 Mbit/s × 300 ms × 1% (R1 long500loss). |
| B28 | `MAX_ACK_RANGE_REPEAT` / `MIN` | 4 / 2 | — | — | picoquic_internal.h:124–125 | **N** |
| B29 | `PICOQUIC_ACK_GAPS_MAX`, `ACK_ELICITING_SCAN_MAX` | 4, 16 | — | — | picoquic_internal.h | **N** |
| B30 | `MAX_PENDING_STATELESS_PACKETS` | 32 | — | — | picoquic_internal.h:102 | **N** |
| B31 | path, tuple and stored-IP targets | 8 / 8 / 2 / 16 | — | — | picoquic_internal.h:48–52 | **N** |
| B32 | `PICOQUIC_MAX_CRYPTO_BUFFER_GAP` | 16384 | — | — | picoquic.h:157 | **N** |
| B33 | `DATAGRAM_QUEUE_CAUTIOUS_LENGTH` | 1200 | — | — | frames.c:5440 | **N:** our datagrams are ≤1,200 B. |
| B34 | `DEFAULT_0RTT_WINDOW`, `INCOMING_NOT_DECRYPTED_MAX` | 12,000 B, 10 | 0-RTT unused | — | picoquic_internal.h | **N** |
| B35 | logs, challenges, retired CIDs, shared CID tuples | 32, 3, 8, 16 | — | — | picoquic_internal.h | **N** |
| B36 | Hystart exit test | 7 samples > min + max(min/4, packet time) | Long-RTT start-up exit | RTT > 250 ms | cc_common.c:167–208 | Points to C12: **NM** |
| B37 | `SMOOTHED_LOSS_*`, other Hystart++ constants | | CUBIC and C4 only | — | cc_common.h:29–54 | **N** |
| B38 | `PICOQUIC_DEFAULT_CONGESTION_ALGORITHM` | newreno | Overridden | — | — | **N** |
| B39 | TP `initial_max_data` | 128 MiB | Points to A3 | | loop.cpp:189 | **N** (A3) |
| B40 | TP `initial_max_stream_data_uni` | `initial_window()` (bench 1 MiB) | First channel credit | | loop.cpp:190 | Points to F21: **NM** |
| B41 | TP `initial_max_streams_uni` | slots + 8 (D1 decided 65,536) / pq 512 | Streams open at once | A stream per record | loop.cpp:191 | **K:** 512 caps a stream-per-record design (N1-d1check 49577510213). **N** for today's stream per channel. |
| B42 | TP `initial_max_streams_bidi` | 0 | — | — | loop.cpp:192 | **N** |
| B43 | TP `max_idle_timeout`, `active_connection_id_limit`, `ack_delay_exponent`, time stamps, BDP frame | 30 s, 8, 3, 0, 0 | — | — | quicctx.c:1440–1459 | **N** |
| B44 | TP `max_datagram_frame_size` | 1500 | — | — | loop.cpp:194 | **N** |

### C. BBR (`bbr.c`): experiment flags, options and constants

| # | Setting | Value | What it limits | Binds when | Source | Final verdict and proof |
|---|---|---|---|---|---|---|
| C1 | `R` `do_rapid_start` | on (off in D3) | Quick re-probe after start-up | After every start-up | bbr.c:1695–1715 | **L, known; removed by D3.** Proof as A2. X |
| C2 | `E` `do_early_exit` | on | Early start-up exit | Jittery or lossy start-ups | bbr.c:497, 512 | **NM:** `bbr_E` (E turned off; R2 w2_trains150, w2_long500, w2_lan1g) moved nothing. X |
| C3 | `H` `do_handle_suspension` | on | Handling after a PTO | After a PTO | bbr.c:896 | **NM:** `bbr_H` (R2 w2_wifi600, w2_wifi100, w2_wifiloss) moved nothing. X |
| C4 | `L` `do_control_lost` | on | Reaction to losses | Any loss | bbr.c:2520 | **NM:** `bbr_L` (R2 w2_loss50, w2_long500loss, w2_wifiloss) moved no goodput or delay. X |
| C5 | `D` `do_exit_probeBW_up_on_delay` | on | Probe-up ends on a delay rise | Delay noise | bbr.c:1938 | **NM: keep it on.** With D off, events got much worse (moved): w2_trains150 ev p50 3.9 → 188 / 4.0 → 193; w2_wifi100 4.3 → 21.3 / 3.7 → 21.8; w2_wifi600 7.8 → 11.7 / 7.4 → 11.7; w2_lan1g 1.0 → 1.7 / 1.2 → 1.7. X |
| C6 | `A` `do_enter_probeBW_after_limited` | on | Straight to probe-bandwidth after app-limited | Second bursts | bbr.c:1814 | **NM:** `bbr_A` (R2 w2_trains150, w2_long500, w2_wifi600, w2_wifi100) moved nothing. X |
| C7 | `T<µs>` `wifi_shadow_rtt` | 0 | In-flight × shadow/min_rtt | Wi-Fi aggregation | bbr.c:995–997 | **NM:** T = 10 ms made events worse at 600 Mbit/s × 4 ms: ev p99 8.0 → 19.2 / 8.6 → 19.0 (moved). Nothing moved at 100 Mbit/s (R1 wifi600, wifi100). |
| C8 | `Q<ratio>` `quantum_ratio` (0.001), and the 64 KiB cap on `send_quantum` | 1 ms of rate; cap 0x10000 | Burst per pacing release (≥2 MTU); bucket depth quantum/rate | Cap: >524 Mbit/s. Ratio: low per-link rates (many peers) | bbr.c:644, 1035–1051 | **L, two ways.** **(1) The 64 KiB cap at 4–7 Gbit/s on one link** (`q256k`, R1 lanmax): goodput 7,211 → 8,037 (+11.5%) / 4,066 → 4,304 (+5.9%), both moved. Cost on arm64: ev p50 0.46 → 1.44 and ev p99 1.10 → 2.94 ms (moved); x64 not moved. **(2) The 1 ms ratio with 32 peers** (`q4` = 4 ms, R3): unshaped LAN goodput 2,921 → 3,484 (+19%) / 2,038 → 3,304 (+62%) and CPU 2.73 → 2.31 / 4.00 → 2.47 µs/KiB; at 500 Mbit/s, arm64 363 → 401 (+10%, moved), x64 not moved. Cost at 8 peers, 500 Mbit/s: ev p50 16.1 → 73.3 / 1.8 → 72.1 (moved). **With the cap on as well** (`capq4`, R4), the 8-peer cost mostly goes: ev p50 13.5 → 15.5 / 1.9 → 16.3 ms (arm64 moved), against +57 / +70 without the cap. At 32 peers and 500 Mbit/s, ev p50 was 75.9 → 18.4 / 75.0 → 18.2 ms and CPU −15% / −21% (moved). On the unshaped LAN with 32 peers, goodput was 3,375 → 3,029 / 1,970 → 2,731 (x64 −10%, arm64 +39%, both moved) and worst p99 325 → 7.5 / 214 → 4.8 ms. **R6, 256 KiB against D3 on 14 link types:** unshaped LAN goodput +2.0% / +7.6% and CPU −6% / −8% (moved). Cost: event p50 on a 1 Gbit/s LAN 0.99 → 2.25 / 1.10 → 2.38 ms (moved on both). No move with 8 or 32 peers or on any shaped link. |
| C9 | Start-up pacing and cwnd gains | 2.77 / 2.0 | Start-up overshoot | Buffer < ~1.77 × BDP | bbr.c:114–115 | **K:** start-up drops of 93–552 per run (N1-queue), and here 271–806 at 150 ms (R1 trains150, trains200). They do not trigger B4 (packets stay 1,462–1,470 B). |
| C10 | ProbeBW gains | 0.9 / 1.0 / 1.25 pacing, 2.25 cwnd | Probe-up queue | Each probe-up | bbr.c:122–129 | **N** on one link (the design target). Many flows: see E2. |
| C11 | `BBRRenoProbeRoundLimit` | 63 | Probe-up interval | Short RTT | bbr.c:130 | **N:** every ~21 ms at 1 Gbit/s × 0.5 ms; LAN ev p99 stayed 1.4–1.6 ms (R1 lan1g). |
| C12 | `BBRLongRttThreshold` | 250 ms | Above it, start-up is Hystart from 10 × 1536 × rtt/100 ms, exiting on RTT > min + min/4; ProbeRTT interval 100 × min_rtt; probe wait 8–12 × min_rtt | min_rtt > 250 ms | bbr.c:135, 1386, 1695, 2131–2228 | **NM: Hystart is the better choice here.** `longrtt` (BBR start-up at 300 ms, R1) was worse (moved): long50 t90 1,500 → 2,340 / 1,510 → 2,340 ms and goodput 44.3 → 43.5 / 44.4 → 43.7; long500 t90 2,460 → 3,410 / 2,100 → 3,400 and goodput 443 → 433 / 447 → 433; long500loss goodput 385 → 365 / 397 → 350. Its only gain was fewer bucket drops (long50 1,388 → 336 / 1,131 → 384). |
| C13 | `BBRMinRTTFilterLen`, ProbeRTT interval, duration, gain | 10 s, 5 s, 200 ms, 0.5 | ~2% of time at half in-flight | — | bbr.c:107–111 | **K/N:** a ProbeRTT share of 0 at 150 ms (N1-queue). |
| C14 | `BBRLossThresh` / `Beta` / `Headroom` / `StartupFullLossCnt` | 2% / 0.7 / 0.15 / 6 | Loss response | Loss > 2% per round | bbr.c:98–101 | **K:** at 1% our goodput is within 2–15% of raw picoquic's (R1 long500loss 385–397 against 404–412; loss50 24 against 27–28). `bbr_L` moved nothing (C4). |
| C15 | Floors, margins, ECN threshold, filter lengths, resume gains | 4 MSS, 1%, 5%, 0.2, … | — | — | bbr.c:96–137 | **N** for the floors and resume (A21). The ECN threshold acts once our stack sends ECT (F30); see "Many peers: cause", Q3. |
| C16 | `S<seed>` | random | Test determinism | — | bbr.c:546–566 | **N** |

### D. Pacing (`pacing.c`)

| # | Setting | Value | What it limits | Binds when | Source | Final verdict and proof |
|---|---|---|---|---|---|---|
| D1 | Bucket depth | quantum/rate | Burst size, lost credit on a late wake | (C8) | pacing.c | Points to C8: **L** |
| D2 | Train mode's full-bucket wait | min(bucket_max, 10 × packet_time) | (A1) | | pacing.c:80–88 | Points to A1: **L, a trade-off** |
| D3 | `next_pacing_time` resolution | 1 µs | — | — | pacing.c | **N** |
| D4 | packet_time cap | ≤ RTT | — | — | pacing.c | **N** |
| D5 | Non-BBR pacing window | cwnd/4, 2–16 MTU | CUBIC and newreno only | — | pacing.c | **N:** we run BBR. |

### E. Our `QuicConfig` (quic_stack.hpp)

| # | Setting | Default | What it limits | Binds when | Source | Final verdict and proof |
|---|---|---|---|---|---|---|
| E1 | `congestion`, `congestion_options` | Bbr, "" | (A2, C1) | | quic_stack.hpp | Points to A2: **L, known** (R in D3) |
| E2 | `inflight_cap`, `inflight_cap_factor` | true, 1.25 (D3: off) | In flight ≤ 1.25 × BDP | Many flows on one bottleneck; long RTT | transmit.cpp:12 | **L either way: a design decision.** **With many peers, cap off (D3) is limiting.** Cap on (`d3cap`, R3) at 32 peers, 500 Mbit/s × 50 ms: ev p50 56.6 → 22.4 / 79.7 → 19.6, worst p99 100 → 23.9 / 101 → 23.5, queue p99 87.5 → 29.6 / 92.8 → 29.4 ms; goodput not moved. At 32 peers on a 1 Gbit/s LAN: bucket drops 3,033 → 0 / 767 → 0, worst p99 271 → 14.9 / 135 → 12.2 ms, goodput 883 → 917 / 917 → 937 (all moved). At 8 peers: worst p99 39.9 → 13.7 / 20.4 → 12.9 (moved), but arm64 ev p50 1.8 → 12.2 (moved worse). **On one link at 150 ms, cap on costs** ev p99 33.5 → 41.1 / 33.8 → 43.6 (R1 trains150 `today`, moved). The ~36 ms allowance is also in N1-step1 49737317240. **R4 repeats it:** at 32 peers ev p50 75.9 → 22.3 / 75.0 → 19.3 ms and worst p99 126 → 24.2 / 85.2 → 22.1 ms. At 8 peers only the queue moved (p99 71.9 → 16.4 / 71.7 → 14.8 ms). On the unshaped LAN with 32 peers, the cap cost x64 goodput 3,375 → 2,816 (−17%, moved); arm64 1,970 → 1,650 did not move. **R5, behind fq_codel:** the median is +1.5 ms without the cap. With it, the queue median rose from 1.2 / 1.4 to 4.3 / 4.0 ms and CoDel's drops from 245 / 209 to 1,953 / 785 (moved), and one link stalled in 5 of 20 runs, against 0 of 20 without the cap and 0 of 90 on the FIFO in R3–R4. The R3 LAN gain is likely the test's receivers: with 2 receiver processes and no cap, R5 saw 0 drops and a worst p99 of 7.7 / 6.5 ms. |
| E3 | `bypass_priority_limit` | 0 | (A8) | | | Points to A8: **K** |
| E4 | `probe`, `first_window_bytes` | false, 0 | First credit (F21) | | | **N** / points to F21: **NM** |
| E5 | `packet_train_mode` | true | (A1) | | | Points to A1: **L, a trade-off** |
| E6 | `events_dscp`, `data_dscp` | 0, 0 | One marked packet per send call | Many marked packets | loop.cpp:446, 466 | **N:** events are 64 B. |
| E7 | `socket_buffer_bytes` (receive); send = a quarter | 32 MiB, 8 MiB | Without CAP_NET_ADMIN both clip to the stock 212,992 (416 KiB granted) | Loop wake lateness > buffer time | loop.cpp; udp.cpp | **L when clipped, on an unshaped LAN at 4–7 Gbit/s.** Both buffers clipped (`sock208k_both`): R2 w2_lanmax 5,730 → 5,123 (−10.6%) / 5,268 → 4,443 (−15.7%); R3 w3_lanmax 5,498 → 4,783 (−13.0%) / 4,107 → 3,702 (−9.9%), all moved. Receive drops 229–653 per run, packets fall to 1,252–1,330 B (B4). Receive buffer only clipped (`sock208k`, R1 lanmax): 7,211 → 6,681 (not beyond the spread) / 4,066 → 3,657 (−10.1%, moved). **No move at 1 Gbit/s** (R1 lan1g, R2 w2_lan1g) or at 8 and 32 peers at 500 Mbit/s (R1 hub8, hub32; R2 w2_hub32). **The 32 MiB default itself is NM:** 4 MiB and 128 MiB moved nothing on arm64. x64 lanmax 128 MiB went 7,211 → 7,508, moved, but `d3` sat below every other row on that runner: likely noise. |
| E8 | `stream_window_bytes` | 64 MiB | Credit of one channel stream | < 2.25 × BDP clean, 3–4 × lossy | quic_stack.hpp:63 | **NM:** 256 MiB (`win256`, R1) moved no goodput: long500 443 → 444 / 447 → 446; long500loss 385 → 395 / 397 → 393. "Credit held" was 0.00. The only moves were worse arm64 delay under loss (first-burst p99 118 → 215, queue p99 139 → 200). |
| E9 | `connection_window_bytes` | 128 MiB | (A3) | | | Points to A3: **N/NM** |
| E10 | `handshake_timeout_ms`, `idle_timeout_ms` | 5000, 30000 | (A15, A13) | | | **N** |
| E11 | `reconnect_min_ms` / `reconnect_max_ms` | 250 / 5000 | First redial after a drop | Every reconnect | link.cpp:228–252 | **N** for rate; +250 ms to each resume, by design. |
| E12 | `max_train_packets` | 32 | GSO segments per send (44 fit in 64 KB) | CPU at ≥1 Gbit/s | loop.cpp:198 | **NM: 32 is right.** 44 (`train44`) moved nothing. 8 (`train8`) cut goodput at 4–7 Gbit/s, 7,211 → 4,797 / 4,066 → 3,421, and raised CPU (moved). It cut 1 Gbit/s event delay by only ~0.3 ms: ev p50 1.01 → 0.81 / 1.24 → 0.87 (R1 lan1g, lanmax). |
| E13 | `gso`, `gro` | on, on | GSO sends a train of packets in one system call | 32 peers on a FIFO bottleneck | udp.cpp | **L, a trade-off: keep it on.** R7, 32 peers at 500 Mbit/s × 50 ms on the FIFO bucket: GSO off cut ev p50 86.3 → 2.8 / 67.1 → 1.4 ms and the all-sending queue 77.6 → 4.4 / 62.5 → 0.9 ms (moved). That is likely the sender becoming CPU-bound: the stack thread went from 0.38 to 0.71 and from 0.67 to 0.92 of a core. Plain picoquic keeps GSO with a 31–35 ms queue at a third of a core. Behind fq_codel with ECN no median moved. At 500 Mbit/s × 300 ms it changes the loss count (R7 Q3). |
| E14 | `epoll_pwait2` | true | — | — | loop.cpp:254–272 | **N** |
| E15 | `own_thread`, `watch_network`, `port_mapping`, `alpn` | | — | — | | **N** |
| E16 | Audit-only fields on this branch: `mtu_max`, `pmtud_policy`, `padding_multiple`, `preemptive_repeat`, `min_ack_delay_us`, `max_ack_delay_us`, `send_buffer_bytes` | defaults = today | The switches | | pi/N1-settings | Not counted |

### F. Our stack's constants (`core/src/net/quic/*.cpp`)

| # | Setting | Value | What it limits | Binds when | Source | Final verdict and proof |
|---|---|---|---|---|---|---|
| F1 | `kMinConnectionTable` | 256 | (A18) | | loop.cpp:20 | **N** |
| F2 | `kNetworkSettleUs` | 150 ms | Wait after an address change | Migration only | loop.cpp:21 | **N** |
| F3 | `kPublishEveryUs` | 2 ms | Counter publishing | — | loop.cpp:22 | **N** |
| F4 | `kStalledWaitUs` | 1 ms | Sleep after EAGAIN or ENOBUFS | Send buffer < 1 ms of rate | loop.cpp:23 | **NM:** zero `SndbufErrors` in every run, including both clipped send buffers (R2, R3 `sock208k_both`). |
| F5 | `kSendSliceUs` + 256 trains per pass | 200 µs | Yield to read; no sleep | — | loop.cpp:24, 448–450 | **N** |
| F6 | `kPacketBytes` | 1500 | (A4) | | quic_impl.hpp:33 | Points to A4: **NM** |
| F7 | `kDatagramBudget` | 1200 | Larger latest-only records go on streams | — | quic_impl.hpp:34 | **N** |
| F8 | `kControlPriority`, `kEventPriority` | 0, 2 | (A10) | | quic_impl.hpp:35–36 | Points to A10: **K/N** |
| F9 | Longest sleep: `step(100000)`, then 1 s or 20 ms | | picoquic's wake time rules | — | loop.cpp:237, 248–249 | **N** |
| F10 | epoll events per wait | 16 | — | — | loop.cpp:257–272 | **N** |
| F11 | Reads per wake: 8 × recvmmsg(16) | 128 datagrams | Level-triggered, so the rest is read next pass | — | loop.cpp:381; udp.cpp:29 | **N:** no receive drops at the default buffer in any run. |
| F12 | `kControlBytes`, `kPlainBuffer`, `kGroBuffer` | 256, 2048, 65536 | — | — | udp.cpp:30–32 | **N** |
| F13 | GSO error handling | EINVAL/EIO/EOPNOTSUPP turn GSO off; ENOBUFS drops the train | A dropped train is a burst loss | Send buffer full | udp.cpp | **NM:** no send errors in any run (F4). |
| F14 | `IP_MTU_DISCOVER = PMTUDISC_PROBE` | | — | — | udp.cpp | **N** |
| F15 | `kCapSettleUs` | 1 s | Cap latch | | transmit.cpp:12 | Points to E2: **L either way, a design decision** |
| F16 | `kSlowSourceUs`, `kUnlockAfterUs`, `kSlowSourcesKept` | 1 ms, 200 µs, 1024 | Source read accounting | A blocking source | transmit.cpp:13–15 | **N** for memory sources |
| F17 | `room_ceiling` | 4 × max_send_unit (4.8 KB) per stream | Staged bytes per stream; staging runs inside prepare | — | quic_stack.cpp:52–54; transmit.cpp | **N:** our single-link goodput matched or beat raw picoquic's at 4–7 Gbit/s (R1 lanmax 7,211 vs 2,921 x64; 4,066 vs 4,085 arm64). |
| F18 | 4096-iteration guards | 4096 | — | — | transmit.cpp:205, 217 | **N** |
| F19 | Datagram watch | resend after max(250 ms, 4 × RTT) | A lost small-state datagram waits ≥250 ms unless replaced | Lossy link, state slower than 4 Hz | transmit.cpp:280–290 | **U:** the bench has no latest-only records. Likely p99 staleness of small state on lossy links. |
| F20 | receive.cpp bookkeeping caps | 38, 128, 4096, … | — | — | receive.cpp:11–14 | **N** |
| F21 | `kMinimumWindow`, `initial_window()` | 1 MiB (bench) | First channel credit | Credit doubling lags start-up | receive.cpp:15 | **NM:** 64 MiB first window (`open`, R1 long500, long500loss) moved nothing (long500 goodput 443 → 449 / 447 → 446). |
| F22 | Window growth rule | double when used and read | Reaches 64 MiB in 6 doublings | — | receive.cpp | **K/N:** "credit held" 0.00 on every row (N1-queue too). |
| F23 | Control and events windows | | Events are 64 B | — | receive.cpp | **N** |
| F24 | "Not worth a frame" grant rule | | — | — | receive.cpp | **N** |
| F25 | Per-link channel credit budget | data.chunk_bytes_per_link / 2 | Sum of channel windows | chunk_bytes_per_link < ~2 × needed window | receive.cpp | **N** in the bench (128 MiB budget). A requirement on N7: chunk_bytes_per_link ≥ 150 MB for the range. |
| F26 | link.cpp grace and tracking times | 3 s, 20 ms, 3 s, 50 ms | — | — | link.cpp:18–20, 252 | **N** |
| F27 | tls.cpp hook limits | 5 ms, 30 s, 256 | (A34) | | tls.cpp:58–61 | **N** |
| F28 | port_mapping and netwatch timeouts | 2 s, 3.5 s, 30 s; 8 KiB | — | — | port_mapping.cpp:27–30 | **N** |
| F29 | quic_stack.cpp checks | unit ≤1200, factor in [1, 4], datagram guard | — | — | quic_stack.cpp:52, 95, 108 | **N** |
| F30 | ECN codepoint sent, and ECN bits handed to picoquic | Not-ECT (TOS = DSCP << 2); `received_ecn` 0 | BBR's CE reaction (C15) never fires; an ECN-marking router drops our packets instead of marking them | An ECN-marking AQM on the path | loop.cpp:465, 393–394 | **L behind an ECN-marking AQM.** `--ecn on` (R6, behind fq_codel with ECN): at 500 Mbit/s × 300 ms, event p99 297 → 67 / 291 → 67 ms and first-burst p99 413 → 232 / 386 → 290 ms; drops fell to 0, and losses to 0–1, on every row where the bottleneck dropped (all moved); no cost moved. At 32 peers (R5), marks replaced drops one for one and nothing else moved. This row was missing from the first inventory; the many-peer follow-up found it. **R7:** the 500 Mbit/s × 300 ms delay gain is likely mostly the bench's whole-train CoDel drops; with GSO off, the same link gives 66.8 / 66.6 ms without ECN. |

### G. Scheduler and queue limits (`stack.hpp`, `scheduler.cpp`; caller-set)

| # | Setting | Bench value | What it limits | Binds when | Source | Final verdict and proof |
|---|---|---|---|---|---|---|
| G1 | `max_links` | 10 (hub runs 40) | Links per stack | Peers > max_links | stack.hpp:123 | **N:** the caller sizes it; 32 peers ran at 40. |
| G2 | `max_send_unit_bytes` | 1200 | DRR quantum | — | scheduler.cpp:289–290 | **N** |
| G3 | `min_unit_cost` | 256 | Small units charged as 256 B | Tiny records | scheduler.cpp | **N** for rate (order only) |
| G4 | `max_events_per_round` | 4 | Events per data turn | Bursts > 4 per packet turn | scheduler.cpp:503 | **N:** data ahead of an event was ≤1 packet (hub `data_ahead_of_event_max` 1,441 B). |
| G5 | `max_status_events` | 64 | Status queue | — | stack.hpp | **N** |
| G6 | `data.*` record and byte limits | 64/32/128, 8/64/256 MiB, … | Refuses, does not slow | Caller exceeds them | stack.hpp; scheduler.cpp:53–79 | **N** for rate; sized by N7 |
| G7 | `events.*` limits | 8192/16384, 4/16 MiB | Same | — | stack.hpp | **N** |
| G8 | `kMaxChannelSlots`, `kMaxLinks` | 2^24, 2^20 | — | — | stack.hpp:134; scheduler.cpp:49 | **N** |

### H. Operating system

| # | Setting | Value | What it limits | Binds when | Source | Final verdict and proof |
|---|---|---|---|---|---|---|
| H1 | `net.core.rmem_max` / `wmem_max` | stock 212,992; the bench sets 128 MiB and uses `SO_*BUFFORCE` | Clips E7 without CAP_NET_ADMIN | (E7) | udp.cpp; run.py:111 | **L, the same as E7:** −9.9% to −15.7% at 4–7 Gbit/s. |
| H2 | GSO/GRO on the device | off on the bench veths; the kernel splits a GSO send only after the queue, so the bucket sees each send as one packet | — | — | run.py:79 | **N** (bench construction). R7 Q3: where the tbf burst exceeds a train (500 Mbit/s × 300 ms), one drop or CE mark takes the whole train. |
| H3 | MTU 1500 vs jumbo | 1500 | (A4, B1) | | | Points to B1: **U** |
| H4 | UDP receive drops | counted in every run | Drops look like loss to BBR and trigger B4 | (E7) | settings.py | **L where E7 is clipped** (229–653 per run); **0 in every other run.** |
| H5 | Timer slack | 50 µs per thread | `epoll_pwait2` lateness | Bucket depth < slack | prctl(2) | **NM:** 1 ns (`slack1`, R1 lanmax, lan1g, hub8, hub32) moved no goodput or delay on arm64. x64 lanmax 7,211 → 7,578 moved, but `d3` sat below every other row on that runner: likely noise. x64 lan1g CPU rose 1.69 → 1.89. |
| H6 | UDP GSO segment limit | 64 KB per send | 44 × 1472 at most | — | kernel | Points to E12: **NM** |

### Counts

The inventory has 165 rows (E16, the audit-only fields, is not counted):

| Section | Rows |
|---|---|
| A, picoquic calls | 41 (A41 groups 36 entry points that size or time nothing) |
| B, constants and transport parameters | 44 |
| C, BBR | 16 |
| D, pacing | 5 |
| E, `QuicConfig` | 15 |
| F, stack constants | 30 |
| G, scheduler limits | 8 |
| H, OS | 6 |

17 rows point to another row and carry its verdict: A31, A36, B16, B25, B36, B40, D1, D2, E1, E3, E5, E9, F6, F8, F15, H3, H6. The other 148 rows have these final verdicts, counted by their first verdict:

| Verdict | Rows | Which |
|---|---|---|
| **L**, limiting by a flip | 15 | A1, A2, A5, B3, B4, B7, B11, C1, C8, E2, E7, E13, F30, H1, H4 |
| **NM**, measured, not limiting | 18 | A4, A6, A11, B13, B14, C2–C7, C12, E8, E12, F4, F13, F21, H5 |
| **N**, never binds in the range | 105 | the rest |
| **K**, a known cost from an earlier run | 7 | A8, A10, B41, C9, C13, C14, F22 |
| **U**, not measured, likely only | 3 | B1, B27, F19 |

The 15 L rows are eleven distinct settings: the ten in the answer, plus rapid start, which D3 already removed. They are:

- our in-flight cap;
- the socket buffers under the stock kernel limit;
- BBR's send-quantum cap;
- BBR's send-quantum ratio;
- the PMTUD policy with the MTU reset;
- `max_ack_delay`;
- train mode;
- GSO;
- the initial cwnd;
- our ECN codepoint and received ECN bits;
- rapid start.

8 rows are also experiment flags (X): A2, A8, C1–C6.


## Part 3: the measurements

### Method

**The bench.** Each row runs between two network namespaces joined by veth.

- The link is shaped by netem (delay and jitter) with a token bucket below it (the rate).
- Loss, where used, is a random iptables drop.
- veth GSO/GRO is off. The bucket still sees each GSO send as one kernel packet, because the kernel splits it only after the queue. Where the tbf burst exceeds a train (500 Mbit/s × 300 ms), one drop or CE mark takes the whole train (R7 Q3).
- The bucket's backlog is sampled every 200 ms.
- The sender's UDP counters (`/proc/net/snmp`) are read in both namespaces.

**The scenario.** "Events behind bulk": 64-byte events at 120 Hz on their own stream, sent behind one bulk record, with a second burst after 2.5 s idle where shown.

- "ev" is the events' added one-way delay in the steady part of the bulk, measured against the 3 s baseline before it.
- In the hub rows, one sender stack sends to 8 or 32 receiver processes through the same bottleneck. "ev p50" there is the median over links, and "worst ev p99" is the worst link.
- Raw picoquic (`rt_picoquic_select`: BBR, no cap of ours, our 32 MiB buffer and windows) runs in every single-link job.

**The base row** is `d3`, as decided: BBR, `R`, our cap off, trains on, probe on. Every candidate changes one thing from it. In R4's loss groups the base is `tl_d3`, the same with a 30 s events-only baseline.

**Patched builds of the same pin.** Each was flipped by a one-line `sed` in the workflow, and each job saved its non-empty diff in the artifact:

- `longrtt`: the long-RTT start-up test `> BBRLongRttThreshold` becomes `> 2 s`;
- `cwin32`: `PICOQUIC_CWIN_INITIAL` 10 → 32 packets;
- `q256k`: the send-quantum cap 64 KiB → 256 KiB.

**The runners.** The GitHub runners differ from job to job (several Xeon and EPYC models on x64; Neoverse-N2 or V3 on arm64). So compare rows only within one job, which is what the tables do. Absolute rates differ between jobs.

**Arithmetic for the candidates:**

- clipped buffer: 416 KiB at 5 Gbit/s = 0.67 ms of traffic;
- quantum cap: 64 KiB at 5 Gbit/s = 105 µs of credit;
- at 32 peers on 500 Mbit/s, each link's 1 ms quantum is 1.95 KB, under the 2-packet floor.

**Reading the tables.** A cell is "x64 as-is → candidate / arm64 as-is → candidate", each a median of 5 repeats. **↑/↓** marks a move beyond the repeat-to-repeat spread (the ranges do not overlap). Columns that were identical everywhere in a group are left out.

Notes on some columns:

- B/pkt moves of 1–5 B are packet mix (ACK-only packets), not packet size.
- Negative "ev" values on lossy links mean the baseline's own lost-event tail exceeded the loaded one.

**Results, by group.**

Groups without a prefix are R1. Prefixes w2_, w3_ and w4_ are R2, R3 and R4.

**hub32** (fast500_rtt50, 32 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB |
|---|---|---|---|---|---|
| d3_notrain | 80.0 → 59.6 / 72.3 → 61.9 | 107 → 77.4 **↓** / 89.9 → 81.0 | 367 → 407 **↑** / 366 → 387 | 96.2 → 68.0 / 78.1 → 72.5 | 9.71 → 15.9 **↑** / 15.3 → 18.2 **↑** |
| slack1 | 80.0 → 77.5 / 72.3 → 77.7 | 107 → 94.1 / 89.9 → 93.9 | 367 → 381 / 366 → 367 | 96.2 → 83.6 / 78.1 → 85.8 | 9.71 → 10.5 / 15.3 → 15.3 |
| sock128 | 80.0 → 83.3 / 72.3 → 65.6 | 107 → 119 / 89.9 → 84.9 | 367 → 365 / 366 → 363 | 96.2 → 105 / 78.1 → 76.9 | 9.71 → 9.84 / 15.3 → 15.4 |
| sock208k | 80.0 → 81.7 / 72.3 → 77.1 | 107 → 117 / 89.9 → 91.6 | 367 → 363 / 366 → 359 | 96.2 → 107 / 78.1 → 81.3 | 9.71 → 9.79 / 15.3 → 15.3 |

**hub8** (fast500_rtt50, 8 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB |
|---|---|---|---|---|---|
| d3_notrain | 2.49 → 48.9 **↑** / 1.74 → 47.4 **↑** | 17.1 → 71.6 **↑** / 20.9 → 67.3 **↑** | 404 → 411 / 405 → 423 | 64.3 → 84.5 **↑** / 71.1 → 84.3 **↑** | 4.98 → 8.96 **↑** / 6.24 → 11.8 **↑** |
| slack1 | 2.49 → 12.9 / 1.74 → 3.20 | 17.1 → 24.5 / 20.9 → 20.1 | 404 → 423 / 405 → 412 | 64.3 → 50.4 / 71.1 → 68.8 | 4.98 → 5.09 / 6.24 → 6.33 |
| sock128 | 2.49 → 2.03 / 1.74 → 1.77 | 17.1 → 17.2 / 20.9 → 15.1 | 404 → 407 / 405 → 406 | 64.3 → 56.5 / 71.1 → 71.4 | 4.98 → 4.92 / 6.24 → 6.29 |
| sock208k | 2.49 → 16.9 / 1.74 → 2.20 | 17.1 → 31.6 / 20.9 → 19.2 | 404 → 407 / 405 → 411 | 64.3 → 59.8 / 71.1 → 70.2 | 4.98 → 4.99 / 6.24 → 6.46 |

**lan1g** (lan1g_rtt0.5). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|
| d3_notrain | 1.01 → 1.07 / 1.24 → 1.21 | 1.56 → 1.45 / 1.49 → 1.49 | 945 → 945 / 938 → 930 | 1.32 → 1.38 / 1.44 → 1.48 | 1.69 → 2.09 **↑** / 2.73 → 3.12 **↑** | 1,466 → 1,464 **↓** / 1,464 → 1,462 **↓** |
| sock208k | 1.01 → 1.05 / 1.24 → 1.24 | 1.56 → 1.43 / 1.49 → 1.48 | 945 → 945 / 938 → 930 | 1.32 → 1.36 / 1.44 → 1.50 | 1.69 → 1.70 / 2.73 → 2.68 | 1,466 → 1,466 / 1,464 → 1,463 |
| sock4 | 1.01 → 1.00 / 1.24 → 1.26 | 1.56 → 1.41 / 1.49 → 1.49 | 945 → 945 / 938 → 930 | 1.32 → 1.36 / 1.44 → 1.42 | 1.69 → 1.71 / 2.73 → 2.68 | 1,466 → 1,466 / 1,464 → 1,463 |
| train8 | 1.01 → 0.81 **↓** / 1.24 → 0.87 **↓** | 1.56 → 1.16 **↓** / 1.49 → 1.03 **↓** | 945 → 945 / 938 → 937 | 1.32 → 1.15 **↓** / 1.44 → 1.12 **↓** | 1.69 → 1.95 **↑** / 2.73 → 3.00 **↑** | 1,466 → 1,461 **↓** / 1,464 → 1,461 **↓** |
| train44 | 1.01 → 0.99 / 1.24 → 1.09 | 1.56 → 1.62 / 1.49 → 1.58 | 945 → 945 / 938 → 945 | 1.32 → 1.39 / 1.44 → 1.44 | 1.69 → 1.84 / 2.73 → 2.81 | 1,466 → 1,468 **↑** / 1,464 → 1,468 **↑** |
| slack1 | 1.01 → 1.05 / 1.24 → 1.17 | 1.56 → 1.46 / 1.49 → 1.45 | 945 → 945 / 938 → 938 | 1.32 → 1.36 / 1.44 → 1.44 | 1.69 → 1.89 **↑** / 2.73 → 2.81 | 1,466 → 1,464 **↓** / 1,464 → 1,463 **↓** |
| pmtud_req | 1.01 → 1.00 / 1.24 → 1.22 | 1.56 → 1.50 / 1.49 → 1.50 | 945 → 945 / 938 → 930 | 1.32 → 1.33 / 1.44 → 1.48 | 1.69 → 1.75 / 2.73 → 2.65 | 1,466 → 1,466 / 1,464 → 1,464 |
| mtu1280 | 1.01 → 1.11 / 1.24 → 1.22 | 1.56 → 1.50 / 1.49 → 1.49 | 945 → 936 **↓** / 938 → 932 | 1.32 → 1.33 / 1.44 → 1.41 | 1.69 → 1.74 / 2.73 → 2.83 | 1,466 → 1,246 **↓** / 1,464 → 1,245 **↓** |
| pad | 1.01 → 0.99 / 1.24 → 1.22 | 1.56 → 1.44 / 1.49 → 1.49 | 945 → 945 / 938 → 930 | 1.32 → 1.32 / 1.44 → 1.48 | 1.69 → 1.72 / 2.73 → 2.69 | 1,466 → 1,467 **↑** / 1,464 → 1,464 |

Raw picoquic on the same link: x64 930 Mbit/s, events +1.54 ms p50, 1.32 µs/KiB; arm64 922 Mbit/s, events +1.67 ms p50, 2.28 µs/KiB.

**lanmax** (lanmax_rtt0.5). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | CPU µs/KiB | B/pkt | rcvbuf drops |
|---|---|---|---|---|---|---|
| d3_notrain | 0.09 → 0.08 / 0.46 → 0.41 | 0.47 → 0.47 / 1.10 → 1.06 | 7,211 → 6,402 / 4,066 → 4,111 | 1.05 → 1.26 **↑** / 1.86 → 1.93 **↑** | 1,472 → 1,472 / 1,472 → 1,472 | 0.00 → 0.00 / 0.00 → 0.00 |
| sock208k | 0.09 → 0.09 / 0.46 → 0.30 **↓** | 0.47 → 0.63 / 1.10 → 0.69 **↓** | 7,211 → 6,681 / 4,066 → 3,657 **↓** | 1.05 → 1.12 **↑** / 1.86 → 1.99 **↑** | 1,472 → 1,310 **↓** / 1,472 → 1,310 **↓** | 0.00 → 296 **↑** / 0.00 → 248 **↑** |
| sock4 | 0.09 → 0.10 / 0.46 → 0.50 | 0.47 → 0.66 / 1.10 → 1.25 | 7,211 → 7,396 / 4,066 → 4,087 | 1.05 → 1.05 / 1.86 → 1.83 | 1,472 → 1,472 / 1,472 → 1,472 | 0.00 → 0.00 / 0.00 → 0.00 |
| sock128 | 0.09 → 0.11 / 0.46 → 0.44 | 0.47 → 1.22 / 1.10 → 1.26 | 7,211 → 7,508 **↑** / 4,066 → 4,038 | 1.05 → 1.03 / 1.86 → 1.87 | 1,472 → 1,472 / 1,472 → 1,472 | 0.00 → 0.00 / 0.00 → 0.00 |
| train8 | 0.09 → 0.02 **↓** / 0.46 → 0.04 **↓** | 0.47 → 0.36 / 1.10 → 0.17 **↓** | 7,211 → 4,797 **↓** / 4,066 → 3,421 **↓** | 1.05 → 1.68 **↑** / 1.86 → 2.37 **↑** | 1,472 → 1,472 / 1,472 → 1,472 | 0.00 → 0.00 / 0.00 → 0.00 |
| train44 | 0.09 → 0.14 / 0.46 → 0.45 | 0.47 → 0.63 / 1.10 → 1.34 | 7,211 → 7,627 / 4,066 → 4,091 | 1.05 → 1.00 / 1.86 → 1.83 | 1,472 → 1,472 / 1,472 → 1,472 | 0.00 → 0.00 / 0.00 → 0.00 |
| slack1 | 0.09 → 0.11 / 0.46 → 0.46 | 0.47 → 0.67 / 1.10 → 1.21 | 7,211 → 7,578 **↑** / 4,066 → 4,048 | 1.05 → 1.05 / 1.86 → 1.91 | 1,472 → 1,472 / 1,472 → 1,471 **↓** | 0.00 → 0.00 / 0.00 → 0.00 |
| pmtud_req | 0.09 → 0.09 / 0.46 → 0.44 | 0.47 → 1.30 / 1.10 → 1.13 | 7,211 → 7,690 / 4,066 → 4,046 | 1.05 → 1.04 / 1.86 → 1.87 | 1,472 → 1,472 / 1,472 → 1,472 | 0.00 → 0.00 / 0.00 → 0.00 |
| mtu1280 | 0.09 → 0.12 / 0.46 → 0.50 | 0.47 → 0.60 / 1.10 → 1.36 | 7,211 → 6,439 / 4,066 → 3,672 **↓** | 1.05 → 1.16 **↑** / 1.86 → 2.02 **↑** | 1,472 → 1,252 **↓** / 1,472 → 1,252 **↓** | 0.00 → 0.00 / 0.00 → 0.00 |
| pad | 0.09 → 0.12 / 0.46 → 0.45 | 0.47 → 0.90 / 1.10 → 1.16 | 7,211 → 7,522 / 4,066 → 4,027 | 1.05 → 1.07 / 1.86 → 1.89 | 1,472 → 1,472 **↑** / 1,472 → 1,472 **↑** | 0.00 → 0.00 / 0.00 → 0.00 |
| q256k | 0.09 → 0.31 / 0.46 → 1.44 **↑** | 0.47 → 0.98 / 1.10 → 2.94 **↑** | 7,211 → 8,037 **↑** / 4,066 → 4,304 **↑** | 1.05 → 0.97 / 1.86 → 1.71 **↓** | 1,472 → 1,472 / 1,472 → 1,472 | 0.00 → 0.00 / 0.00 → 0.00 |

Raw picoquic on the same link: x64 2,921 Mbit/s, events +0.19 ms p50, 2.60 µs/KiB; arm64 4,085 Mbit/s, events +0.68 ms p50, 1.89 µs/KiB.

**long50** (net50_rtt300). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | bucket drops | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|---|
| rapid | 4.01 → 4.17 / 4.01 → 4.16 | 68.8 → 70.1 / 69.7 → 67.2 | 44.3 → 44.5 / 44.4 → 44.6 | 1,500 → 1,510 / 1,510 → 1,500 | 79.5 → 132 / 76.1 → 78.5 | 1,388 → 1,388 / 1,131 → 1,227 | 8.56 → 8.38 / 6.85 → 6.87 | 1,461 → 1,461 / 1,461 → 1,461 |
| d3_notrain | 4.01 → 4.63 **↑** / 4.01 → 4.59 **↑** | 68.8 → 71.4 **↑** / 69.7 → 71.5 | 44.3 → 46.2 **↑** / 44.4 → 46.1 **↑** | 1,500 → 1,250 / 1,510 → 1,530 | 79.5 → 129 / 76.1 → 165 **↑** | 1,388 → 1,148 / 1,131 → 1,301 | 8.56 → 17.4 **↑** / 6.85 → 13.4 **↑** | 1,461 → 1,461 / 1,461 → 1,461 |
| longrtt | 4.01 → 4.00 / 4.01 → 4.09 | 68.8 → 69.1 / 69.7 → 69.7 | 44.3 → 43.5 **↓** / 44.4 → 43.7 **↓** | 1,500 → 2,340 **↑** / 1,510 → 2,340 **↑** | 79.5 → 76.1 / 76.1 → 112 | 1,388 → 336 **↓** / 1,131 → 384 **↓** | 8.56 → 8.40 / 6.85 → 6.76 | 1,461 → 1,461 **↑** / 1,461 → 1,461 |
| cwin32 | 4.01 → 4.01 / 4.01 → 4.22 | 68.8 → 68.9 / 69.7 → 68.9 | 44.3 → 44.4 **↑** / 44.4 → 44.6 | 1,500 → 1,210 / 1,510 → 1,210 **↓** | 79.5 → 102 / 76.1 → 81.6 | 1,388 → 966 / 1,131 → 801 | 8.56 → 8.96 / 6.85 → 7.52 **↑** | 1,461 → 1,461 / 1,461 → 1,461 |

Raw picoquic on the same link: x64 46.0 Mbit/s, events +172 ms p50, 14.8 µs/KiB; arm64 46.0 Mbit/s, events +164 ms p50, 8.85 µs/KiB.

**long500** (net500_rtt300). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | bucket drops | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|---|
| rapid | 3.70 → 149 **↑** / 3.80 → 137 **↑** | 66.2 → 492 **↑** / 67.1 → 617 **↑** | 443 → 454 / 447 → 450 | 2,460 → 1,810 / 2,100 → 1,950 | 90.8 → 236 **↑** / 109 → 232 **↑** | 429 → 604 / 251 → 522 | 3.11 → 3.04 **↓** / 3.10 → 2.99 | 1,471 → 1,469 **↓** / 1,471 → 1,469 **↓** |
| open | 3.70 → 3.64 / 3.80 → 3.84 | 66.2 → 66.6 / 67.1 → 66.7 | 443 → 449 / 447 → 446 | 2,460 → 1,930 / 2,100 → 2,200 | 90.8 → 102 / 109 → 90.2 | 429 → 342 / 251 → 376 | 3.11 → 3.11 / 3.10 → 3.06 | 1,471 → 1,471 / 1,471 → 1,471 |
| win256 | 3.70 → 3.81 / 3.80 → 3.83 | 66.2 → 67.1 / 67.1 → 66.6 | 443 → 444 / 447 → 446 | 2,460 → 2,390 / 2,100 → 2,130 | 90.8 → 75.5 / 109 → 131 | 429 → 347 / 251 → 411 | 3.11 → 3.13 / 3.10 → 3.03 | 1,471 → 1,471 / 1,471 → 1,471 |
| pmtud_req | 3.70 → 3.85 / 3.80 → 3.71 | 66.2 → 66.3 / 67.1 → 66.5 | 443 → 446 / 447 → 442 | 2,460 → 2,120 / 2,100 → 2,610 | 90.8 → 85.5 / 109 → 91.5 | 429 → 340 / 251 → 420 **↑** | 3.11 → 3.07 / 3.10 → 3.02 | 1,471 → 1,470 / 1,471 → 1,471 |
| longrtt | 3.70 → 3.93 / 3.80 → 3.87 | 66.2 → 67.0 / 67.1 → 66.7 | 443 → 433 **↓** / 447 → 433 **↓** | 2,460 → 3,410 **↑** / 2,100 → 3,400 **↑** | 90.8 → 149 / 109 → 166 **↑** | 429 → 197 / 251 → 189 | 3.11 → 3.08 / 3.10 → 2.99 | 1,471 → 1,470 **↓** / 1,471 → 1,470 **↓** |
| cwin32 | 3.70 → 3.74 / 3.80 → 3.80 | 66.2 → 66.8 / 67.1 → 66.6 | 443 → 448 / 447 → 451 | 2,460 → 2,060 / 2,100 → 1,720 | 90.8 → 99.3 / 109 → 78.2 | 429 → 338 / 251 → 403 | 3.11 → 3.19 / 3.10 → 3.07 | 1,471 → 1,470 / 1,471 → 1,470 |

Raw picoquic on the same link: x64 451 Mbit/s, events +170 ms p50, 6.50 µs/KiB; arm64 454 Mbit/s, events +172 ms p50, 5.76 µs/KiB.

**long500loss** (net500_rtt300_loss1). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | bucket drops | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|---|
| open | 2.56 → 3.30 / 2.76 → 3.52 | 32.5 → -12.5 / 7.34 → 22.8 | 385 → 391 / 397 → 391 | 3,040 → 2,920 / 2,910 → 3,200 | 151 → 164 / 139 → 105 | 200 → 232 / 299 → 262 | 3.12 → 3.15 / 2.95 → 2.95 | 1,453 → 1,453 / 1,454 → 1,453 |
| win256 | 2.56 → 22.2 / 2.76 → 3.70 | 32.5 → 36.7 / 7.34 → 15.9 | 385 → 395 / 397 → 393 | 3,040 → 2,770 / 2,910 → 3,390 | 151 → 171 / 139 → 200 **↑** | 200 → 319 / 299 → 406 | 3.12 → 3.17 / 2.95 → 2.95 | 1,453 → 1,450 / 1,454 → 1,453 |
| pmtud_req | 2.56 → 3.86 / 2.76 → 2.40 | 32.5 → 48.3 / 7.34 → 4.10 | 385 → 391 / 397 → 388 | 3,040 → 3,010 / 2,910 → 2,760 | 151 → 171 / 139 → 153 | 200 → 136 / 299 → 153 | 3.12 → 3.12 / 2.95 → 2.90 | 1,453 → 1,454 / 1,454 → 1,454 |
| repeat | 2.56 → 3.27 / 2.76 → 3.29 | 32.5 → 32.4 / 7.34 → 27.7 | 385 → 387 / 397 → 388 | 3,040 → 3,060 / 2,910 → 3,200 | 151 → 132 / 139 → 113 | 200 → 227 / 299 → 195 | 3.12 → 3.16 / 2.95 → 2.91 | 1,453 → 1,454 / 1,454 → 1,452 |
| longrtt | 2.56 → 2.91 / 2.76 → 6.40 | 32.5 → 73.3 / 7.34 → 117 | 385 → 365 **↓** / 397 → 350 **↓** | 3,040 → 4,750 **↑** / 2,910 → 5,100 **↑** | 151 → 204 / 139 → 168 | 200 → 185 / 299 → 156 | 3.12 → 3.16 / 2.95 → 2.99 | 1,453 → 1,454 / 1,454 → 1,455 |

Raw picoquic on the same link: x64 412 Mbit/s, events +143 ms p50, 6.75 µs/KiB; arm64 404 Mbit/s, events +148 ms p50, 5.94 µs/KiB.

**loss50** (shaped50_rtt50_loss1). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|
| pmtud_req | 0.18 → 0.24 / 0.24 → 0.20 | -3.57 → -9.70 / -6.30 → -1.20 | 24.1 → 23.8 / 24.1 → 23.1 | 470 → 550 / 460 → 450 | 10.2 → 10.4 / 11.6 → 11.4 | 12.6 → 12.7 / 11.2 → 11.5 | 1,449 → 1,449 / 1,449 → 1,449 |
| repeat | 0.18 → 0.24 / 0.24 → 0.16 | -3.57 → -4.22 / -6.30 → -8.81 | 24.1 → 22.2 / 24.1 → 24.1 | 470 → 520 / 460 → 560 | 10.2 → 11.6 / 11.6 → 10.4 | 12.6 → 12.9 / 11.2 → 11.2 | 1,449 → 1,449 / 1,449 → 1,449 |

Raw picoquic on the same link: x64 27.5 Mbit/s, events +0.82 ms p50, 16.4 µs/KiB; arm64 28.3 Mbit/s, events +1.00 ms p50, 10.5 µs/KiB.

**trains10** (net10_rtt50). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|
| rapid | 1.43 → 0.93 / 1.52 → 1.05 | 20.2 → 29.1 / 16.1 → 19.1 | 9.27 → 9.26 / 9.27 → 9.26 | 270 → 260 / 260 → 260 | 42.4 → 49.7 / 25.4 → 31.5 | 9.51 → 9.48 / 19.1 → 18.9 | 1,425 → 1,425 / 1,425 → 1,425 |
| d3_notrain | 1.43 → 2.05 / 1.52 → 1.57 | 20.2 → 54.6 / 16.1 → 54.8 **↑** | 9.27 → 9.34 **↑** / 9.27 → 9.34 **↑** | 270 → 260 / 260 → 250 | 42.4 → 64.2 / 25.4 → 56.9 | 9.51 → 12.8 **↑** / 19.1 → 22.6 **↑** | 1,425 → 1,424 **↓** / 1,425 → 1,424 **↓** |

Raw picoquic on the same link: x64 9.33 Mbit/s, events +13.6 ms p50, 11.1 µs/KiB; arm64 9.33 Mbit/s, events +13.7 ms p50, 15.5 µs/KiB.

**trains150** (shaped50_rtt150). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | bucket drops | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|---|
| today | 4.09 → 35.2 **↑** / 4.08 → 33.5 | 33.5 → 41.1 **↑** / 33.8 → 43.6 **↑** | 44.8 → 45.1 / 45.1 → 45.2 | 620 → 460 / 610 → 600 | 40.7 → 42.6 / 53.8 → 44.3 | 403 → 0.00 **↓** / 271 → 0.00 **↓** | 5.57 → 5.81 / 3.17 → 3.13 | 1,462 → 1,452 **↓** / 1,462 → 1,451 **↓** |
| rapid | 4.09 → 3.99 / 4.08 → 4.03 | 33.5 → 34.2 / 33.8 → 34.7 | 44.8 → 45.0 / 45.1 → 45.3 | 620 → 610 / 610 → 620 | 40.7 → 42.1 / 53.8 → 42.6 | 403 → 351 / 271 → 465 | 5.57 → 5.65 / 3.17 → 3.03 | 1,462 → 1,462 / 1,462 → 1,462 |
| d3_notrain | 4.09 → 7.87 **↑** / 4.08 → 9.51 **↑** | 33.5 → 55.9 **↑** / 33.8 → 58.2 **↑** | 44.8 → 46.8 **↑** / 45.1 → 46.8 **↑** | 620 → 610 / 610 → 610 | 40.7 → 71.0 **↑** / 53.8 → 74.1 | 403 → 382 / 271 → 496 | 5.57 → 9.93 **↑** / 3.17 → 5.01 **↑** | 1,462 → 1,462 / 1,462 → 1,462 |
| pmtud_req | 4.09 → 3.97 / 4.08 → 4.08 | 33.5 → 34.0 / 33.8 → 34.6 | 44.8 → 44.8 / 45.1 → 45.1 | 620 → 610 / 610 → 450 | 40.7 → 45.3 / 53.8 → 38.5 | 403 → 321 / 271 → 407 | 5.57 → 5.63 / 3.17 → 3.15 | 1,462 → 1,462 / 1,462 → 1,461 |

Raw picoquic on the same link: x64 46.0 Mbit/s, events +72.0 ms p50, 8.50 µs/KiB; arm64 45.8 Mbit/s, events +73.6 ms p50, 4.16 µs/KiB.

**trains200** (fast200_rtt150). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | bucket drops | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|---|
| rapid | 8.73 → 65.5 **↑** / 8.76 → 67.4 **↑** | 48.9 → 162 **↑** / 53.9 → 154 **↑** | 186 → 182 **↓** / 186 → 181 **↓** | 980 → 1,030 / 910 → 950 | 56.9 → 160 **↑** / 62.7 → 162 **↑** | 740 → 874 / 806 → 849 | 4.29 → 4.20 / 3.95 → 3.88 | 1,470 → 1,470 **↓** / 1,470 → 1,470 **↓** |
| d3_notrain | 8.73 → 4.93 / 8.76 → 4.73 **↓** | 48.9 → 42.5 / 53.9 → 37.7 **↓** | 186 → 180 **↓** / 186 → 183 **↓** | 980 → 930 / 910 → 910 | 56.9 → 55.1 / 62.7 → 47.5 **↓** | 740 → 703 / 806 → 701 | 4.29 → 11.1 **↑** / 3.95 → 10.6 **↑** | 1,470 → 1,470 / 1,470 → 1,470 |
| pmtud_req | 8.73 → 9.46 / 8.76 → 8.11 | 48.9 → 53.2 / 53.9 → 52.7 | 186 → 186 / 186 → 184 | 980 → 980 / 910 → 930 | 56.9 → 61.5 / 62.7 → 60.1 | 740 → 743 / 806 → 839 | 4.29 → 4.34 / 3.95 → 3.94 | 1,470 → 1,470 / 1,470 → 1,470 |

Raw picoquic on the same link: x64 178 Mbit/s, events +70.3 ms p50, 9.53 µs/KiB; arm64 182 Mbit/s, events +73.8 ms p50, 8.16 µs/KiB.

**trains50** (shaped50_rtt50). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|
| rapid | 0.88 → 0.94 / 0.87 → 0.87 | 11.7 → 11.2 / 10.9 → 11.0 | 44.9 → 45.0 / 45.0 → 45.1 | 400 → 400 / 400 → 410 | 17.0 → 14.1 / 15.8 → 15.5 | 5.66 → 5.85 / 8.04 → 8.15 | 1,462 → 1,462 / 1,462 → 1,462 |
| d3_notrain | 0.88 → 1.60 **↑** / 0.87 → 1.28 **↑** | 11.7 → 26.1 **↑** / 10.9 → 37.2 **↑** | 44.9 → 46.9 **↑** / 45.0 → 46.9 **↑** | 400 → 400 / 400 → 390 | 17.0 → 32.2 **↑** / 15.8 → 42.4 **↑** | 5.66 → 10.4 **↑** / 8.04 → 13.8 **↑** | 1,462 → 1,462 / 1,462 → 1,462 |

Raw picoquic on the same link: x64 47.0 Mbit/s, events +10.9 ms p50, 8.95 µs/KiB; arm64 46.9 Mbit/s, events +11.9 ms p50, 10.7 µs/KiB.

**w2_hub32** (fast500_rtt50, 32 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB |
|---|---|---|---|---|---|
| sock208k_both | 75.0 → 84.3 / 54.5 → 69.9 | 120 → 122 / 89.2 → 104 | 367 → 355 / 350 → 361 | 109 → 110 / 76.6 → 93.5 | 9.56 → 9.50 / 14.8 → 14.4 |

**w2_lan1g** (lan1g_rtt0.5). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|
| bbr_D | 1.01 → 1.69 **↑** / 1.21 → 1.73 **↑** | 1.51 → 2.77 **↑** / 1.47 → 2.50 **↑** | 945 → 936 / 937 → 931 | 1.37 → 2.75 **↑** / 1.43 → 2.27 **↑** | 2.08 → 1.88 **↓** / 2.78 → 2.59 **↓** | 1,466 → 1,461 **↓** / 1,464 → 1,461 **↓** |
| bbr_E | 1.01 → 1.01 / 1.21 → 1.26 | 1.51 → 1.49 / 1.47 → 1.52 | 945 → 945 / 937 → 931 | 1.37 → 1.36 / 1.43 → 1.48 | 2.08 → 2.05 / 2.78 → 2.83 | 1,466 → 1,466 / 1,464 → 1,463 |
| sock208k_both | 1.01 → 1.00 / 1.21 → 1.22 | 1.51 → 1.55 / 1.47 → 1.51 | 945 → 945 / 937 → 930 | 1.37 → 1.38 / 1.43 → 1.47 | 2.08 → 2.08 / 2.78 → 2.80 | 1,466 → 1,466 / 1,464 → 1,463 |

Raw picoquic on the same link: x64 929 Mbit/s, events +1.64 ms p50, 1.81 µs/KiB; arm64 922 Mbit/s, events +1.66 ms p50, 2.38 µs/KiB.

**w2_lanmax** (lanmax_rtt0.5). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | CPU µs/KiB | B/pkt | rcvbuf drops |
|---|---|---|---|---|---|---|
| sock208k_both | 0.13 → 0.12 / 0.58 → 0.20 **↓** | 0.80 → 0.99 / 1.44 → 0.75 **↓** | 5,730 → 5,123 **↓** / 5,268 → 4,443 **↓** | 1.38 → 1.53 **↑** / 1.27 → 1.31 | 1,472 → 1,279 **↓** / 1,471 → 1,263 **↓** | 0.00 → 233 **↑** / 0.00 → 653 **↑** |

Raw picoquic on the same link: x64 3,382 Mbit/s, events +0.52 ms p50, 2.06 µs/KiB; arm64 5,277 Mbit/s, events +0.12 ms p50, 1.51 µs/KiB.

**w2_long500** (net500_rtt300). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | bucket drops | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|---|
| bbr_E | 3.84 → 3.87 / 3.74 → 3.75 | 66.9 → 66.9 / 67.1 → 66.7 | 442 → 446 / 447 → 446 | 2,580 → 2,240 / 2,140 → 2,110 | 74.8 → 84.2 / 76.1 → 86.7 | 475 → 427 / 470 → 328 | 2.21 → 2.20 / 2.93 → 2.95 | 1,471 → 1,471 / 1,471 → 1,471 |
| bbr_A | 3.84 → 3.77 / 3.74 → 3.78 | 66.9 → 66.7 / 67.1 → 66.8 | 442 → 443 / 447 → 449 | 2,580 → 2,450 / 2,140 → 1,800 | 74.8 → 121 / 76.1 → 91.7 | 475 → 367 / 470 → 353 | 2.21 → 2.18 / 2.93 → 2.95 | 1,471 → 1,471 / 1,471 → 1,471 |

Raw picoquic on the same link: x64 449 Mbit/s, events +172 ms p50, 4.25 µs/KiB; arm64 453 Mbit/s, events +171 ms p50, 6.17 µs/KiB.

**w2_long500loss** (net500_rtt300_loss1). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | bucket drops | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|---|
| bbr_L | 3.92 → 3.40 / 2.09 → 3.44 | 8.12 → 25.3 / 24.1 → 30.2 | 396 → 388 / 384 → 392 | 2,870 → 3,350 / 2,940 → 3,070 | 223 → 172 / 162 → 166 | 178 → 242 / 278 → 209 | 2.17 → 2.19 / 1.65 → 1.65 | 1,455 → 1,452 **↓** / 1,454 → 1,454 |

Raw picoquic on the same link: x64 411 Mbit/s, events +150 ms p50, 4.50 µs/KiB; arm64 412 Mbit/s, events +142 ms p50, 2.50 µs/KiB.

**w2_loss50** (shaped50_rtt50_loss1). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|
| bbr_L | 0.21 → 0.15 / 0.26 → 0.22 | -3.09 → -9.81 / -4.72 → -1.38 | 23.8 → 22.1 / 24.9 → 23.8 | 550 → 540 / 500 → 490 | 10.7 → 8.48 / 9.93 → 11.9 | 11.6 → 12.0 / 11.3 → 11.4 | 1,449 → 1,449 / 1,449 → 1,449 |

Raw picoquic on the same link: x64 27.4 Mbit/s, events +0.47 ms p50, 15.7 µs/KiB; arm64 28.2 Mbit/s, events +0.80 ms p50, 11.3 µs/KiB.

**w2_trains150** (shaped50_rtt150). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | bucket drops | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|---|
| bbr_E | 3.91 → 4.05 / 3.97 → 4.07 | 33.5 → 33.8 / 34.1 → 34.5 | 44.8 → 45.0 / 44.9 → 44.9 | 620 → 610 / 610 → 610 | 41.7 → 42.6 / 56.7 → 46.5 | 443 → 362 / 275 → 438 | 4.20 → 4.17 / 7.12 → 7.08 | 1,462 → 1,462 / 1,462 → 1,462 |
| bbr_A | 3.91 → 4.02 / 3.97 → 3.97 | 33.5 → 33.7 / 34.1 → 34.3 | 44.8 → 44.9 / 44.9 → 44.9 | 620 → 610 / 610 → 610 | 41.7 → 38.8 / 56.7 → 42.6 | 443 → 447 / 275 → 450 | 4.20 → 4.15 / 7.12 → 7.10 | 1,462 → 1,462 / 1,462 → 1,462 |
| bbr_D | 3.91 → 188 **↑** / 3.97 → 193 **↑** | 33.5 → 214 **↑** / 34.1 → 213 **↑** | 44.8 → 45.7 **↑** / 44.9 → 45.8 **↑** | 620 → 610 / 610 → 450 | 41.7 → 220 **↑** / 56.7 → 218 **↑** | 443 → 349 / 275 → 403 | 4.20 → 3.84 / 7.12 → 6.74 | 1,462 → 1,460 **↓** / 1,462 → 1,460 **↓** |

Raw picoquic on the same link: x64 45.9 Mbit/s, events +75.0 ms p50, 6.88 µs/KiB; arm64 45.9 Mbit/s, events +76.3 ms p50, 9.67 µs/KiB.

**w2_wifi100** (wifi100_rtt10). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|
| bbr_D | 4.25 → 21.3 **↑** / 3.70 → 21.8 **↑** | 16.1 → 22.5 **↑** / 16.3 → 22.8 **↑** | 94.1 → 93.0 **↓** / 93.9 → 92.9 **↓** | 18.1 → 24.4 **↑** / 18.2 → 25.2 **↑** | 4.01 → 4.07 / 6.09 → 5.79 | 1,466 → 1,457 **↓** / 1,466 → 1,457 **↓** |
| bbr_H | 4.25 → 3.06 / 3.70 → 3.07 | 16.1 → 16.9 / 16.3 → 16.1 | 94.1 → 94.1 / 93.9 → 93.9 | 18.1 → 18.4 / 18.2 → 18.6 | 4.01 → 3.97 / 6.09 → 6.18 | 1,466 → 1,466 / 1,466 → 1,466 |
| bbr_A | 4.25 → 4.30 / 3.70 → 2.79 | 16.1 → 16.3 / 16.3 → 17.1 | 94.1 → 94.1 / 93.9 → 94.0 | 18.1 → 17.9 / 18.2 → 18.9 | 4.01 → 3.99 / 6.09 → 6.04 | 1,466 → 1,466 / 1,466 → 1,466 |

Raw picoquic on the same link: x64 94.3 Mbit/s, events +13.3 ms p50, 7.80 µs/KiB; arm64 94.3 Mbit/s, events +13.3 ms p50, 9.69 µs/KiB.

**w2_wifi600** (wifi600_rtt4). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|
| bbr_D | 7.80 → 11.7 **↑** / 7.35 → 11.7 **↑** | 8.18 → 12.3 **↑** / 8.52 → 12.1 **↑** | 566 → 560 **↓** / 563 → 560 **↓** | 150 → 140 / 150 → 150 | 10.3 → 14.3 **↑** / 10.7 → 14.0 **↑** | 2.07 → 2.02 / 2.69 → 2.47 **↓** | 1,470 → 1,470 **↓** / 1,470 → 1,470 **↓** |
| bbr_H | 7.80 → 7.78 / 7.35 → 7.23 | 8.18 → 8.39 / 8.52 → 8.16 | 566 → 562 / 563 → 566 | 150 → 150 / 150 → 140 | 10.3 → 11.0 / 10.7 → 10.8 | 2.07 → 2.14 / 2.69 → 2.72 | 1,470 → 1,470 / 1,470 → 1,470 |
| bbr_A | 7.80 → 7.39 / 7.35 → 7.43 | 8.18 → 8.26 / 8.52 → 7.95 | 566 → 563 / 563 → 563 | 150 → 150 / 150 → 150 | 10.3 → 10.8 / 10.7 → 9.97 | 2.07 → 2.17 / 2.69 → 2.70 | 1,470 → 1,470 / 1,470 → 1,470 |

Raw picoquic on the same link: x64 563 Mbit/s, events +9.76 ms p50, 3.96 µs/KiB; arm64 566 Mbit/s, events +9.18 ms p50, 5.26 µs/KiB.

**w2_wifiloss** (wifi100_rtt10_loss1). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|
| repeat | 0.60 → 0.65 / 0.55 → 0.54 | -10.6 → 11.2 / -9.88 → -9.15 | 58.3 → 58.2 / 56.8 → 57.4 | 190 → 190 / 190 → 180 | 4.00 → 4.36 / 3.51 → 3.51 | 3.13 → 3.11 / 6.69 → 6.67 | 1,459 → 1,459 / 1,459 → 1,459 |
| bbr_L | 0.60 → 0.57 / 0.55 → 0.56 | -10.6 → -11.4 / -9.88 → -15.2 | 58.3 → 57.6 / 56.8 → 57.8 | 190 → 190 / 190 → 180 | 4.00 → 3.39 / 3.51 → 4.00 | 3.13 → 3.15 / 6.69 → 6.71 | 1,459 → 1,459 / 1,459 → 1,459 |
| bbr_H | 0.60 → 0.55 / 0.55 → 0.60 | -10.6 → -9.97 / -9.88 → -5.08 | 58.3 → 57.6 / 56.8 → 57.6 | 190 → 190 / 190 → 190 | 4.00 → 3.63 / 3.51 → 3.75 | 3.13 → 3.16 / 6.69 → 6.70 | 1,459 → 1,459 / 1,459 → 1,459 |

Raw picoquic on the same link: x64 61.6 Mbit/s, events +0.30 ms p50, 6.81 µs/KiB; arm64 60.4 Mbit/s, events +0.39 ms p50, 10.7 µs/KiB.

**w3_hub32** (fast500_rtt50, 32 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB |
|---|---|---|---|---|---|
| d3cap | 56.6 → 22.4 **↓** / 79.7 → 19.6 **↓** | 100 → 23.9 **↓** / 101 → 23.5 **↓** | 377 → 360 / 363 → 363 | 87.5 → 29.6 **↓** / 92.8 → 29.4 **↓** | 8.57 → 9.07 **↑** / 14.4 → 15.0 |
| today | 56.6 → 21.1 **↓** / 79.7 → 14.7 **↓** | 100 → 24.1 **↓** / 101 → 21.0 **↓** | 377 → 395 / 363 → 370 | 87.5 → 22.9 **↓** / 92.8 → 20.8 **↓** | 8.57 → 8.80 / 14.4 → 15.0 |
| q4 | 56.6 → 69.6 / 79.7 → 57.8 **↓** | 100 → 81.9 **↓** / 101 → 78.0 **↓** | 377 → 402 / 363 → 401 **↑** | 87.5 → 73.3 **↓** / 92.8 → 73.2 | 8.57 → 6.80 **↓** / 14.4 → 10.8 **↓** |

**w3_hub32lan** (lan1g_rtt0.5, 32 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | queue p99 ms | bucket drops | CPU µs/KiB |
|---|---|---|---|---|---|---|
| d3cap | 5.44 → 1.80 **↓** / 3.26 → 1.44 **↓** | 271 → 14.9 **↓** / 135 → 12.2 **↓** | 883 → 917 **↑** / 917 → 937 **↑** | 10.5 → 0.00 **↓** / 11.7 → 2.02 **↓** | 3,033 → 0.00 **↓** / 767 → 0.00 **↓** | 8.51 → 8.56 / 8.59 → 8.55 |
| q4 | 5.44 → 11.5 **↑** / 3.26 → 11.2 **↑** | 271 → 96.6 **↓** / 135 → 25.9 **↓** | 883 → 932 **↑** / 917 → 935 **↑** | 10.5 → 11.7 / 11.7 → 11.7 | 3,033 → 1,486 **↓** / 767 → 373 **↓** | 8.51 → 6.75 **↓** / 8.59 → 7.86 **↓** |

**w3_hub32max** (lanmax_rtt0.5, 32 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | CPU µs/KiB |
|---|---|---|---|---|
| q4 | 16.4 → 5.00 **↓** / 1.39 → 2.18 **↑** | 396 → 212 **↓** / 197 → 5.70 **↓** | 2,921 → 3,484 **↑** / 2,038 → 3,304 **↑** | 2.73 → 2.31 **↓** / 4.00 → 2.47 **↓** |

**w3_hub8** (fast500_rtt50, 8 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB |
|---|---|---|---|---|---|
| d3cap | 16.1 → 12.9 / 1.82 → 12.2 **↑** | 39.9 → 13.7 **↓** / 20.4 → 12.9 **↓** | 409 → 398 / 407 → 414 | 69.8 → 15.3 **↓** / 70.2 → 15.6 **↓** | 4.76 → 4.57 / 6.48 → 6.43 |
| q4 | 16.1 → 73.3 **↑** / 1.82 → 72.1 **↑** | 39.9 → 97.4 **↑** / 20.4 → 90.5 **↑** | 409 → 400 / 407 → 406 | 69.8 → 95.9 **↑** / 70.2 → 86.5 | 4.76 → 3.80 **↓** / 6.48 → 5.21 **↓** |

**w3_lanmax** (lanmax_rtt0.5). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | CPU µs/KiB | B/pkt | rcvbuf drops |
|---|---|---|---|---|---|---|
| sock208k_both | 0.24 → 0.12 / 0.40 → 0.32 **↓** | 1.06 → 0.76 / 0.90 → 0.65 | 5,498 → 4,783 **↓** / 4,107 → 3,702 **↓** | 1.42 → 1.62 **↑** / 1.90 → 2.07 **↑** | 1,472 → 1,252 **↓** / 1,472 → 1,330 **↓** | 0.00 → 372 **↑** / 0.00 → 229 **↑** |
| sock208k_both_req | 0.24 → 0.10 / 0.40 → 0.32 **↓** | 1.06 → 0.90 / 0.90 → 0.68 | 5,498 → 5,223 **↓** / 4,107 → 3,874 **↓** | 1.42 → 1.47 **↑** / 1.90 → 1.97 **↑** | 1,472 → 1,471 **↓** / 1,472 → 1,471 **↓** | 0.00 → 398 **↑** / 0.00 → 257 **↑** |
| sock208k_both_req vs sock208k_both | 0.12 → 0.10 / 0.32 → 0.32 | 0.76 → 0.90 / 0.65 → 0.68 | 4,783 → 5,223 **↑** / 3,702 → 3,874 **↑** | 1.62 → 1.47 **↓** / 2.07 → 1.97 **↓** | 1,252 → 1,471 **↑** / 1,330 → 1,471 **↑** | 372 → 398 / 229 → 257 |

Raw picoquic on the same link: x64 3,974 Mbit/s, events +0.23 ms p50, 1.98 µs/KiB; arm64 4,156 Mbit/s, events +0.64 ms p50, 1.85 µs/KiB.

**w4_hub32** (fast500_rtt50, 32 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB |
|---|---|---|---|---|---|
| d3cap | 75.9 → 22.3 **↓** / 75.0 → 19.3 **↓** | 126 → 24.2 **↓** / 85.2 → 22.1 **↓** | 366 → 379 / 368 → 353 | 90.6 → 23.5 **↓** / 81.9 → 24.7 **↓** | 7.05 → 7.22 / 13.8 → 14.8 **↑** |
| capq4 | 75.9 → 18.4 **↓** / 75.0 → 18.2 **↓** | 126 → 22.0 **↓** / 85.2 → 20.4 **↓** | 366 → 390 / 368 → 406 | 90.6 → 21.6 **↓** / 81.9 → 22.1 **↓** | 7.05 → 6.02 **↓** / 13.8 → 10.9 **↓** |

**w4_hub32max** (lanmax_rtt0.5, 32 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | CPU µs/KiB |
|---|---|---|---|---|
| d3cap | 23.9 → 1.52 **↓** / 1.37 → 1.12 **↓** | 325 → 25.4 **↓** / 214 → 8.48 **↓** | 3,375 → 2,816 **↓** / 1,970 → 1,650 | 2.36 → 2.72 **↑** / 4.13 → 4.94 |
| q4 | 23.9 → 5.77 **↓** / 1.37 → 2.13 **↑** | 325 → 202 **↓** / 214 → 6.09 **↓** | 3,375 → 3,977 **↑** / 1,970 → 3,062 **↑** | 2.36 → 2.03 **↓** / 4.13 → 2.66 **↓** |
| capq4 | 23.9 → 1.77 **↓** / 1.37 → 1.98 **↑** | 325 → 7.52 **↓** / 214 → 4.78 **↓** | 3,375 → 3,029 **↓** / 1,970 → 2,731 **↑** | 2.36 → 2.50 / 4.13 → 2.99 **↓** |

**w4_hub8** (fast500_rtt50, 8 peers). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | worst ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB |
|---|---|---|---|---|---|
| d3cap | 13.5 → 11.7 / 1.86 → 12.2 | 25.0 → 13.4 / 14.7 → 12.7 | 407 → 406 / 393 → 398 | 71.9 → 16.4 **↓** / 71.7 → 14.8 **↓** | 4.83 → 4.95 / 6.28 → 6.30 |
| capq4 | 13.5 → 15.5 / 1.86 → 16.3 **↑** | 25.0 → 16.3 / 14.7 → 17.1 | 407 → 418 / 393 → 397 | 71.9 → 19.2 **↓** / 71.7 → 18.9 **↓** | 4.83 → 3.97 **↓** / 6.28 → 5.26 **↓** |

**w4_lanloss** (lan1g_rtt0.5_loss3). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | lone ev p50 ms | lone ev p99 ms | Mbit/s | CPU µs/KiB |
|---|---|---|---|---|
| tl_mad1 | 0.46 → 0.45 / 0.46 → 0.45 | 11.2 → 2.25 **↓** / 11.9 → 2.23 **↓** | 813 → 854 / 839 → 857 | 3.77 → 3.68 / 3.53 → 3.65 |
| tl_repeat | 0.46 → 0.47 / 0.46 → 0.46 | 11.2 → 11.2 / 11.9 → 11.3 | 813 → 842 / 839 → 823 | 3.77 → 3.70 / 3.53 → 3.58 |

Raw picoquic on the same link: x64 796 Mbit/s, events +0.28 ms p50, 3.83 µs/KiB; arm64 809 Mbit/s, events +0.14 ms p50, 3.82 µs/KiB.

**w4_wifiloss** (wifi100_rtt10_loss3). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | lone ev p50 ms | lone ev p99 ms | Mbit/s | CPU µs/KiB |
|---|---|---|---|---|
| tl_mad1 | 6.70 → 6.64 / 6.65 → 6.64 | 32.8 → 30.4 **↓** / 33.1 → 30.2 **↓** | 37.9 → 38.4 / 39.3 → 38.8 | 9.42 → 9.40 / 8.59 → 8.69 |
| tl_repeat | 6.70 → 6.64 / 6.65 → 6.64 | 32.8 → 32.8 / 33.1 → 33.0 | 37.9 → 37.7 / 39.3 → 37.2 | 9.42 → 9.38 / 8.59 → 8.90 |

Raw picoquic on the same link: x64 41.2 Mbit/s, events +-0.50 ms p50, 14.5 µs/KiB; arm64 45.5 Mbit/s, events +-0.39 ms p50, 11.2 µs/KiB.

**wifi100** (wifi100_rtt10). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|
| rapid | 2.99 → 2.85 / 2.52 → 3.32 | 15.9 → 16.5 / 16.6 → 16.4 | 94.2 → 94.2 / 93.6 → 93.9 | 17.9 → 18.3 / 18.5 → 18.4 | 3.28 → 3.43 / 6.77 → 6.19 | 1,466 → 1,466 / 1,466 → 1,466 |
| d3_notrain | 2.99 → 11.5 **↑** / 2.52 → 14.1 **↑** | 15.9 → 15.3 / 16.6 → 16.0 | 94.2 → 94.4 / 93.6 → 94.3 | 17.9 → 17.8 / 18.5 → 18.3 | 3.28 → 8.42 **↑** / 6.77 → 14.2 **↑** | 1,466 → 1,465 **↓** / 1,466 → 1,465 **↓** |
| noackfreq | 2.99 → 3.65 / 2.52 → 4.50 | 15.9 → 16.4 / 16.6 → 17.0 | 94.2 → 94.2 / 93.6 → 93.8 | 17.9 → 19.5 / 18.5 → 19.1 | 3.28 → 3.41 / 6.77 → 6.44 | 1,466 → 1,466 / 1,466 → 1,466 |
| wifi_t | 2.99 → 3.81 / 2.52 → 3.60 | 15.9 → 16.4 / 16.6 → 16.3 | 94.2 → 94.2 / 93.6 → 93.8 | 17.9 → 18.6 / 18.5 → 18.6 | 3.28 → 3.43 / 6.77 → 6.35 | 1,466 → 1,466 / 1,466 → 1,466 |

Raw picoquic on the same link: x64 94.3 Mbit/s, events +13.2 ms p50, 6.81 µs/KiB; arm64 94.1 Mbit/s, events +13.5 ms p50, 11.7 µs/KiB.

**wifi600** (wifi600_rtt4). Cells: x64 as-is → candidate / arm64 as-is → candidate.

| Row | ev p50 ms | ev p99 ms | Mbit/s | t90 ms | queue p99 ms | CPU µs/KiB | B/pkt |
|---|---|---|---|---|---|---|---|
| rapid | 8.12 → 7.14 / 7.57 → 8.05 | 8.02 → 7.98 / 8.62 → 8.03 | 566 → 566 / 563 → 563 | 150 → 150 / 150 → 140 | 10.5 → 10.7 / 11.0 → 10.7 | 2.47 → 2.48 / 2.97 → 2.94 | 1,470 → 1,470 / 1,470 → 1,470 |
| d3_notrain | 8.12 → 6.96 / 7.57 → 5.95 | 8.02 → 7.85 / 8.62 → 8.20 | 566 → 566 / 563 → 566 | 150 → 140 / 150 → 140 | 10.5 → 10.0 / 11.0 → 10.2 | 2.47 → 4.67 **↑** / 2.97 → 6.97 **↑** | 1,470 → 1,470 / 1,470 → 1,470 |
| noackfreq | 8.12 → 7.22 / 7.57 → 7.79 | 8.02 → 8.36 / 8.62 → 8.39 | 566 → 563 / 563 → 563 | 150 → 140 / 150 → 140 | 10.5 → 10.2 / 11.0 → 10.2 | 2.47 → 2.46 / 2.97 → 3.01 | 1,470 → 1,470 / 1,470 → 1,470 |
| wifi_t | 8.12 → 8.21 / 7.57 → 9.36 | 8.02 → 19.2 **↑** / 8.62 → 19.0 **↑** | 566 → 563 / 563 → 566 | 150 → 140 / 150 → 150 | 10.5 → 21.4 **↑** / 11.0 → 21.6 **↑** | 2.47 → 2.53 **↑** / 2.97 → 2.94 | 1,470 → 1,470 / 1,470 → 1,470 |

Raw picoquic on the same link: x64 566 Mbit/s, events +9.71 ms p50, 3.85 µs/KiB; arm64 566 Mbit/s, events +10.2 ms p50, 5.25 µs/KiB.

**Smoke job (R1, one run per row; not used for any verdict):** every switch ran and produced output, including 32 of 32 hub receivers reporting.


## Many peers: cause

Wave 5 (R5) asks where the 32-peer delay at 500 Mbit/s × 50 ms comes from, before anyone decides on the cap. Each question is a flip on both runners, with 5 rotating rounds per case. The bottleneck in Q1 and Q2 is the same 240 ms FIFO bucket as in R3 and R4.

### How it was measured

- **Our stack** is the hub, as before:
  - one sender process on cores 0,1 with D3 (BBR, rapid start off, cap off);
  - receivers on cores 2,3;
  - 8 MiB of bulk per link (256 MiB in all) and events at 120 Hz on every link.
- **Receiver layouts:**
  - **One process per peer** (`rx32`, `rx16`, `rx8`) is the layout of every earlier wave.
  - **Two receiver processes** (`rx2`): each listens on half the ports. Each port gets its own stack in that process, so there are still 32 stack threads but only 2 app threads instead of 32.
  - A stack holds one link per peer identity, and the hub sender has only one identity. So one stack cannot hold several of its links. The smoke run showed this: 9 ups and 9 downs on a single link.
- **Plain picoquic** is the raw harness `rt_picoquic_select`, extended on this branch only:
  - one sender process with N connections in one picoquic context, as ours has N links in one stack;
  - BBR with option R (rapid start off), as in D3;
  - the same 8 MiB per connection;
  - events at 120 Hz per connection, at stream priority 0 ahead of bulk at 9.
  - Its receivers are either one process per peer, or 2 processes holding 16 connections each on one port.
- **Event delay is measured differently for the two stacks:**
  - **Ours is one-way:** the receiver's app reads the send time inside the event.
  - **Raw is the round trip at the sender:** the receiver echoes each event back.
  - Both report the steady window (from 30% of the bulk to its end) minus the same link's 3 s baseline. The return path carries no bulk, so the added parts compare; the raw figure also holds the echo's own handling.
  - "ev p50" is the median over links of each link's added p50; "worst p99" is the worst link's added p99.
- **Goodput is timed differently:**
  - Ours uses the sender's clock, from handing over the bulk until every link holds nothing.
  - Raw uses the receivers' clocks, from the first byte to the last over all connections.
- **Queue:** the bucket's backlog, sampled every 200 ms during the bulk window, in ms at the link rate.
  - Raw's flows finish unevenly: 4.1 to 7.8 s for the same 8 MiB. Its window therefore runs on to the last flow, and its queue median includes a nearly empty tail. Compare queue p99 between the stacks, not p50.
- **CPU**, from /proc/stat and /proc/schedstat every 100 ms over the bulk window:
  - **rx busy %:** cores 2,3 busy, averaged;
  - **rx runq:** ms per second that runnable threads waited for cores 2,3, summed over both; 1,000 means one thread always waiting;
  - **rx µs/KiB:** the receiver processes' own CPU per KiB received (ours only);
  - **tx µs/KiB:** for ours, the stack thread's CPU per KiB; for raw, the sender process's.
- **Drops** are the bucket's; behind fq_codel these are CoDel's.
- **CE** is fq_codel's `ecn_mark` count. "CE seen" is the number of CE packets our receivers counted.

### Q1. picoquic's BBR or our stack?

FIFO bucket, 500 Mbit/s × 50 ms (R5 w5_q1fifo), 32 peers:

| Case | ev p50 ms | worst p99 ms | queue p50 ms | queue p99 ms | Goodput Mbit/s | Drops | rx busy % | rx runq ms/s | rx µs/KiB | tx µs/KiB |
|---|---|---|---|---|---|---|---|---|---|---|
| ours, 32 receiver processes | 80.8 / 82.3 | 114 / 114 | 42.8 / 56.4 | 97.3 / 107 | 375 / 375 | 0 / 0 | 76.5 / 71.4 | 5,172 / 4,147 | 30.0 / 27.5 | 9.7 / 5.7 |
| ours, 2 receiver processes | 89.5 / 77.7 | 131 / 111 | 53.0 / 40.8 | 114 / 101 | 344 / 379 | 0 / 0 | 37.8 / 28.5 **↓** | 642 / 461 **↓** | 17.7 / 13.1 **↓** | 8.4 / 5.7 |
| plain picoquic, 32 processes | 61.5 / 56.7 | 75.8 / 75.2 **↓** | 5.1 / 4.2 | 78.8 / 70.1 | 276 / 288 | 0 / 0 | 24.5 / 18.7 **↓** | 95 / 35 **↓** | – | 7.0 / 3.7 **↓** |
| plain picoquic, 2 processes | 22.1 / 46.7 **↓** | 48.3 / 78.3 **↓** | 3.1 / 4.6 **↓** | 60.9 / 76.5 **↓** | 316 / 340 | 0 / 0 | 14.9 / 10.0 **↓** | 10 / 3.6 **↓** | – | 5.8 / 3.6 **↓** |

↑/↓: moved on both runners against the first row.

1 Gbit/s LAN, 0.5 ms (R5 w5_q1lan), 32 peers, 32 MiB per link:

| Case | ev p50 ms | worst p99 ms | queue p50 ms | queue p99 ms | Goodput Mbit/s | Drops | rx busy % | rx runq ms/s | rx µs/KiB | tx µs/KiB |
|---|---|---|---|---|---|---|---|---|---|---|
| ours, 32 receiver processes | 2.9 / 3.0 | 9.2 / 120 | 1.3 / 2.1 | 6.8 / 11.6 | 939 / 921 | 0 / 467 | 96.1 / 99.0 | 20,101 / 31,067 | 14.9 / 15.0 | 8.2 / 8.6 |
| ours, 2 receiver processes | 2.3 / 2.2 **↓** | 7.7 / 6.5 **↓** | 1.6 / 1.7 | 6.1 / 7.9 | 942 / 936 | 0 / 0 | 70.3 / 90.5 **↓** | 2,422 / 7,460 **↓** | 11.4 / 15.8 | 8.1 / 8.6 |
| plain picoquic, 32 processes | 2.5 / 3.2 | 5.4 / 7.3 **↓** | 2.0 / 2.5 | 3.5 / 4.3 | 945 / 945 **↑** | 0 / 0 | 61.5 / 89.4 **↓** | 870 / 4,238 **↓** | – | 7.8 / 8.2 **↓** |
| plain picoquic, 2 processes | 3.0 / 2.8 | 7.4 / 6.7 | 2.8 / 2.7 **↑** | 5.2 / 4.9 | 946 / 945 **↑** | 17 / 0 | 32.2 / 35.7 **↓** | 40 / 45 **↓** | – | 6.7 / 7.5 **↓** |

↑/↓: moved on both runners against the first row.

**Answer: both.** picoquic's BBR builds the queue, and our stack builds more of it.

- **Plain picoquic builds the queue too.** With one process per peer:
  - its events wait +61.5 / +56.7 ms (round trip), against ours +80.8 / +82.3 ms (one-way);
  - the bucket's p99 is 79 / 70 ms, against 97 / 107 ms.
  - The event medians did not move (the x64 ranges overlap). Our worst link's p99 is higher: 114 / 114 against 76 / 75 ms (moved).
- **With the receivers made equal (2 processes each), our stack waits longer than plain picoquic:**
  - ev p50 89.5 / 77.7 against 22.1 / 46.7 ms (moved on both);
  - worst p99 131 / 111 against 48 / 78 ms (moved on both);
  - queue p99 114 / 101 against 61 / 77 ms (x64 moved).
  - In Q2's job the same pair moved on x64 only: ev p50 78.9 against 17.2 ms. On arm64 the ranges overlap.
  - Our stack also delivered more: 344 / 379 against 316 / 340 Mbit/s (not moved).
  - Which part of our stack adds the queue was not isolated by this wave; R7 did ("Many peers: our stack vs plain picoquic").
- **On the LAN there is no bucket delay for either stack** (event medians 2.2–3.2 ms). The arm64 tail with 32 processes is the test's; see Q2.

### Q2. Is it the test?

All three peer counts ran in one job per runner (R5 w5_q2growth, FIFO, 500 Mbit/s × 50 ms):

Moves between rows are given below the table.

| Peers | Case | ev p50 ms | worst p99 ms | queue p50 ms | queue p99 ms | Goodput Mbit/s | Drops | rx busy % | rx runq ms/s | rx µs/KiB |
|---|---|---|---|---|---|---|---|---|---|---|
| 8 | ours, 8 processes | 18.1 / 3.3 | 37.8 / 19.9 | 13.3 / 5.0 | 61.5 / 71.0 | 404 / 412 | 0 / 0 | 37.8 / 60.5 | 517 / 1,048 | 14.9 / 22.2 |
| 8 | ours, 2 processes | 23.1 / 1.7 | 46.5 / 16.6 | 17.8 / 2.0 | 61.3 / 66.2 | 404 / 397 | 0 / 0 | 28.7 / 45.9 | 211 / 411 | 12.0 / 17.9 |
| 8 | plain picoquic, 2 processes | 25.9 / 40.3 | 55.2 / 73.9 | 0.8 / 1.2 | 65.8 / 68.6 | 300 / 335 | 0 / 0 | 12.6 / 14.0 | 6.8 / 6.6 | – |
| 16 | ours, 16 processes | 81.3 / 71.2 | 106 / 83.5 | 54.8 / 41.6 | 92.6 / 84.3 | 368 / 387 | 0 / 0 | 52.3 / 84.3 | 1,475 / 4,340 | 22.0 / 33.4 |
| 16 | ours, 2 processes | 79.2 / 52.0 | 108 / 86.0 | 50.3 / 30.4 | 93.2 / 77.2 | 364 / 383 | 0 / 0 | 31.2 / 59.1 | 376 / 1,010 | 14.3 / 24.3 |
| 16 | plain picoquic, 2 processes | 28.6 / 2.2 | 66.6 / 76.8 | 13.5 / 0.7 | 73.5 / 70.3 | 396 / 334 | 0 / 0 | 17.4 / 14.5 | 9.1 / 7.7 | – |
| 32 | ours, 32 processes | 80.3 / 67.7 | 119 / 97.2 | 42.4 / 26.1 | 105 / 84.0 | 365 / 354 | 0 / 0 | 75.8 / 93.9 | 5,268 / 24,030 | 30.2 / 39.0 |
| 32 | ours, 2 processes | 78.9 / 52.1 | 124 / 80.5 | 44.9 / 18.9 | 107 / 69.6 | 346 / 357 | 0 / 0 | 37.6 / 74.3 | 654 / 2,816 | 17.7 / 32.3 |
| 32 | plain picoquic, 2 processes | 17.2 / 25.3 | 52.4 / 69.4 | 6.7 / 0.8 | 62.1 / 66.0 | 325 / 349 | 0 / 0 | 15.2 / 16.7 | 10.5 / 11.6 | – |

**Answer: not on this link.** On the 1 Gbit/s LAN, though, the test causes the tail.

- **At 500 Mbit/s × 50 ms, the receivers are not the cause.** Two receiver processes cut the receivers' run-queue wait by 4–9×, moved on both at every peer count:
  - Q1 job: 5,172 → 642 / 4,147 → 461 ms/s;
  - here at 32 peers: 5,268 → 654 / 24,030 → 2,816 ms/s.
  - Event delay did not move at 8, 16 or 32 peers.
  - At equal receiver load the step remains: 16 peers on 2 processes (runq 376 / 1,010) wait 79.2 / 52.0 ms, while 8 peers on 8 processes (runq 517 / 1,048) wait 18.1 / 3.3 ms.
- **On the 1 Gbit/s LAN, the receivers cause the tail.** With 32 processes the arm64 worst p99 was 120 ms with 467 bucket drops. With 2 processes it was 6.5 ms with 0 drops; x64 went 9.2 → 7.7 ms (moved on both).
  - R3's LAN drops and tails (3,033 / 767 drops, 271 / 135 ms), which R3 credited to the cap, are likely this same receiver starvation.
- **Growth:** the median steps up between 8 and 16 peers and stops there.
  - 8 → 16 peers: 18.1 → 81.3 / 3.3 → 71.2 ms; worst p99 and queue p99 moved too, on both runners.
  - 16 → 32 peers: 81.3 → 80.3 / 71.2 → 67.7 ms (not moved).
  - Plain picoquic stays at 17–29 / 2–40 ms at all three counts, with wide ranges.

### Q3. Does it exist with a normal router?

fq_codel replaces the FIFO under the same tbf rate (child `20:` of `10:1`), with its defaults: target 5 ms, interval 100 ms, 10,240 packets, 1,024 flows. It ran first with `noecn` (R5 w5_q3fq), then with `ecn` marking (R5 w5_q3fqe). 32 peers:

| Bottleneck | Case | ev p50 ms | worst p99 ms | queue p50 ms | queue p99 ms | Goodput Mbit/s | Drops | CE marks | rx busy % | rx runq ms/s | rx µs/KiB | tx µs/KiB |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| FIFO (Q1 above) | ours, 32 processes | 80.8 / 82.3 | 114 / 114 | 42.8 / 56.4 | 97.3 / 107 | 375 / 375 | 0 / 0 | – | 76.5 / 71.4 | 5,172 / 4,147 | 30.0 / 27.5 | 9.7 / 5.7 |
| fq_codel | ours, 32 processes | 1.5 / 1.6 | 155 / 97.6 | 1.2 / 1.4 | 56.4 / 36.4 | 370 / 362 | 245 / 209 | 0 / 0 | 89.8 / 96.5 | 13,112 / 28,052 | 37.5 / 40.3 | 7.1 / 15.7 |
| fq_codel | ours, 2 processes | 1.5 / 1.5 | 92.8 / 152 | 1.3 / 0.8 | 67.7 / 48.9 | 364 / 351 | 236 / 201 | 0 / 0 | 39.6 / 76.9 **↓** | 791 / 3,208 **↓** | 17.5 / 34.6 **↓** | 7.2 / 16.4 |
| fq_codel | plain picoquic, 32 processes | 1.9 / 1.8 | 43.4 / 43.5 | 1.4 / 1.2 | 58.4 / 61.4 | 383 / 380 | 161 / 160 | 0 / 0 | 31.6 / 44.5 **↓** | 126 / 237 **↓** | – | 5.7 / 10.3 **↓** |
| fq_codel + ECN | ours, Not-ECT (as shipped) | 2.1 / 1.8 | 72.5 / 142 | 1.6 / 1.1 | 54.6 / 42.0 | 360 / 365 | 185 / 214 | 0 / 0 | 97.8 / 95.8 | 34,426 / 27,381 | 41.7 / 40.6 | 13.3 / 14.4 |
| fq_codel + ECN | ours, `--ecn on` | 2.0 / 1.7 | 57.0 / 77.4 | 1.4 / 1.2 | 56.6 / 54.5 | 356 / 351 | 0 / 0 **↓** | 243 / 256 **↑** | 97.7 / 95.9 | 35,265 / 28,181 | 42.0 / 41.5 | 13.2 / 14.9 |
| fq_codel + ECN | plain picoquic (sends ECT(0) itself) | 1.8 / 1.9 | 8.1 / 10.9 | 1.4 / 1.2 | 64.9 / 64.4 **↑** | 386 / 384 | 0 / 0 **↓** | 162 / 160 **↑** | 55.9 / 44.4 **↓** | 513 / 239 **↓** | – | 13.1 / 10.0 |

↑/↓: moved on both runners against ours with 32 processes on the same bottleneck. The FIFO row is from another job on the same runner types.

**Answer: no.** The median delay is gone behind fq_codel; a tail on the worst link remains.

- **The median delay is gone.**
  - Our event median fell from +80.8 / +82.3 ms (FIFO) to +1.5 / +1.6 ms, and the bucket's p99 from 97 / 107 to 56 / 36 ms. Both moved on both runners, across two jobs on the same runner types.
  - Goodput did not move: 375 / 375 → 370 / 362 Mbit/s.
  - CoDel drops 245 / 209 packets per run to get there.
  - The receivers' load rose (runq 5,172 → 13,112 / 4,147 → 28,052 ms/s): fq_codel interleaves the 32 flows, so all receivers are busy at once.
- **A tail remains on the worst link:**
  - ours 155 / 98 ms, ranging 60–400 ms across runs;
  - plain picoquic 43 / 44 ms, ranging 35–734 ms.
  - Events share their link's 5-tuple with bulk, so fq_codel queues them in the bulk's flow, and an event packet that CoDel drops waits for loss recovery. That is likely the tail; it was not tested.
- **ECN marking replaces the drops:**
  - with `--ecn on`, CoDel's drops went 185 / 214 → 0 and its marks 0 → 243 / 256 (moved), and our receivers counted 307 / 312 CE packets;
  - event median, queue p99, goodput and the worst p99 (72.5 / 142 → 57.0 / 77.4 ms) did not move.
  - Plain picoquic marks its packets ECT(0) without being asked, so on this row it was marked (162 / 160 CE) instead of dropped.

**Does picoquic's BBR react to CE marks?** Yes, in the same way it reacts to loss. From `bbr.c` in the submodule (DDI-droid/picoquic `davinci/pad-initial`, bf761e1):

- BBR asks for ECT(0) on its packets (bbr.c:2592). picoquic's own socket loop applies that mark and reads the received one (sockloop.c:2938; picosocks.c:202–232).
- The receiving end counts the ECN bits it is handed and returns them in ACK_ECN frames (packet.c:1908–1921). The sending end adds them to the path's totals (frames.c:4196–4208).
- BBR reads those totals on every ACK (`BBRComputeEcnFrac`, bbr.c:2299–2326, called at 2439). It keeps three values: the CE share since the last round, a moving average of it (`ecn_alpha`, gain 1/16), and the newly marked count. The separate CE notification is a no-op (bbr.c:2497–2498).
- **Any CE mark in a round** sets `loss_in_round` (bbr.c:1139–1141). At the round's end, unless BBR is probing for bandwidth, `bw_lo` and `inflight_lo` drop to 0.7× (bbr.c:1120–1133 and 1105–1117; `BBRBeta` 0.7 at line 101). They never drop below the latest delivery sample.
- **Many CE marks:** `IsInflightTooHigh` (bbr.c:1221–1238) fires in either of two cases:
  - `ecn_alpha` > 0.2 (`BBRExcessiveEcnCE`, line 137);
  - CE × MTU plus lost bytes is over 2% of in-flight (`BBRLossThresh`, line 99) and over 3 MTU.
  - It then caps `inflight_hi` (bbr.c:1241–1250; called while probing at 1255–1264 and 2287–2289).
- **Start-up** ends at a CE share of 0.2 or more (bbr.c:2078–2085). CE also counts as a loss range there (2048–2060). Long-RTT start-up ends when `ecn_alpha` > 0.2 (2194–2205).
- **Measured:**
  - at 32 peers, BBR held the queue with marks where it otherwise held it with drops: same queue p99 and goodput, no losses;
  - on one link (R6 B4, below), the same reaction removed every loss and cut the event p99 at 500 Mbit/s × 300 ms from 297 to 67 ms.

**Our stack, as it ships, never gets that signal:**

- It sends ECN bits 00, because the TOS byte is only the DSCP (pi/N1 loop.cpp:465).
- It hands picoquic `received_ecn = 0` for every packet (pi/N1 loop.cpp:393–394).
- So on an ECN-marking router its packets are Not-ECT: fq_codel drops them instead of marking them, and BBR sees loss, never CE.
- The audit switch `--ecn on` sends ECT(0) and passes the received bits through. It is off by default, and pi/N1 is unchanged. This setting was missing from the inventory; it is now F30.

### Q4. The cap and Q 0.004 behind fq_codel

The median delay did not survive fq_codel, so neither change is needed for it. They ran on those rows anyway, to measure the tail and the costs:

| Bottleneck | Case | Runs done | ev p50 ms | worst p99 ms | queue p50 ms | queue p99 ms | Goodput Mbit/s | Drops | CE marks | rx runq ms/s | tx µs/KiB |
|---|---|---|---|---|---|---|---|---|---|---|---|
| fq_codel | ours (D3) | 5 / 5 | 1.5 / 1.6 | 155 / 97.6 | 1.2 / 1.4 | 56.4 / 36.4 | 370 / 362 | 245 / 209 | – | 13,112 / 28,052 | 7.1 / 15.7 |
| fq_codel | cap on | **3 / 5** | 2.3 / 1.9 | 112 / 96.1 | 4.3 / 4.0 **↑** | 31.5 / 25.6 | 322 / 378 | 1,953 / 785 **↑** | – | 11,832 / 29,118 | 8.1 / 15.9 |
| fq_codel | Q 0.004 | 5 / 5 | 1.7 / 2.2 | 57.2 / 516 | 1.1 / 1.2 | 81.3 / 41.7 **↑** | 370 / 322 | 240 / 281 | – | 20,724 / 26,825 | 6.2 / 12.7 **↓** |
| fq_codel + ECN | ours, Not-ECT | 5 / 5 | 2.1 / 1.8 | 72.5 / 142 | 1.6 / 1.1 | 54.6 / 42.0 | 360 / 365 | 185 / 214 | 0 / 0 | 34,426 / 27,381 | 13.3 / 14.4 |
| fq_codel + ECN | `--ecn on` | 5 / 5 | 2.0 / 1.7 | 57.0 / 77.4 | 1.4 / 1.2 | 56.6 / 54.5 | 356 / 351 | 0 / 0 **↓** | 243 / 256 **↑** | 35,265 / 28,181 | 13.2 / 14.9 |
| fq_codel + ECN | `--ecn on`, cap on | **3 / 4** | 2.9 / 2.1 **↑** | 23.6 / 30.4 **↓** | 4.1 / 3.3 **↑** | 13.1 / 43.4 | 388 / 380 | 0 / 0 **↓** | 417 / 429 **↑** | 37,419 / 30,655 | 13.9 / 14.3 |
| fq_codel + ECN | `--ecn on`, Q 0.004 | 5 / 5 | 2.3 / 1.8 | 98.2 / 116 | 1.7 / 1.4 | 65.7 / 49.1 | 364 / 373 | 0 / 0 **↓** | 262 / 433 **↑** | 35,785 / 31,272 | 11.4 / 11.7 **↓** |

↑/↓: moved on both runners against the first row of the same bottleneck. Medians are over the runs that finished.

- **Neither change helped the event median.** Its only move was worse: ECN with the cap, +0.8 / +0.3 ms.
- **The cap costs there:**
  - the bucket's median queue 1.2 / 1.4 → 4.3 / 4.0 ms (moved);
  - CoDel drops 245 / 209 → 1,953 / 785 per run (moved);
  - goodput did not move.
- **With the cap on, one link stalled in 5 of 20 fq_codel runs:**
  - cap on: 2 of 5 on x64; ECN with the cap: 2 of 5 on x64 and 1 of 5 on arm64.
  - In each, 31 links finished and one never completed its 8 MiB in 90 s. That link's events kept arriving (worst p99 111–159 ms), so the link stayed up.
  - The sender counted no loss on the ECN runs.
  - Without the cap, the same rows finished all 20 runs. With the cap on the FIFO bucket and the unshaped LAN, all 90 runs in R3 and R4 finished.
  - So the stall needs the cap and fq_codel together. Its mechanism was not found: only two receivers' logs are kept per run, so the stalled link could not be named.
- **ECN with the cap, in the runs that finished,** cut the worst link's p99 from 72.5 / 142 to 23.6 / 30.4 ms (moved against Not-ECT). Against ECN without the cap (57.0 / 77.4 ms, ranging 20–419) the ranges overlap.
- **Q 0.004** raised the bucket's p99 (56 / 36 → 81 / 42 ms, moved) and cut the stack's CPU (7.1 → 6.2 / 15.7 → 12.7 µs/KiB, moved). It did not move event delay.

### Verdict: where the many-peer delay comes from

1. **It is queue in a deep FIFO bottleneck.** The 240 ms bucket has no AQM, so nothing bounds the sum of 32 BBR flows' in-flight data. A fair-queuing AQM removes it: fq_codel took the median from +81 to +1.5 ms with goodput unchanged (Q3, moved on both runners).
2. **picoquic's BBR builds that queue without our stack** (Q1): plain picoquic's events wait +57–62 ms, and its bucket p99 reaches 70–79 ms.
3. **Our stack builds more of it than plain picoquic.** With equal receivers its median is +78–90 ms against +22–47 ms: moved on both runners in Q1's job, on x64 only in Q2's. Which part of our stack does this was not isolated here; R7 finds train mode makes most of it.
4. **The test's receivers are not the cause at 500 Mbit/s × 50 ms:** removing their starvation left the delay where it was (Q2). They do cause the 1 Gbit/s LAN tail and drops (moved).
5. **It starts between 8 and 16 peers on this link** and does not grow from 16 to 32.

**For the cap decision** (the user's to make):

- The cap fixes the FIFO case (R3, R4: +55–80 → +19–22 ms).
- Behind fq_codel the median is already +1.5 ms without it. There the cap adds about 3 ms of standing queue and 3–8× the drops, and it stalled one link in 5 of 20 runs.
- Its LAN gain in R3 is likely the test's receivers, not the cap.

## Many peers: our stack vs plain picoquic

Wave 7 (R7, commit `c2d6dc7`) follows up R5's finding that our stack builds more queue than plain picoquic. It asks three questions:

1. Does the gap survive when both stacks are measured the same way, with the same receivers?
2. If so, which of our settings makes it?
3. Why does picoquic count far more lost packets than the bottleneck drops?

All 16 jobs were green, with 5 rotating rounds per case on x64 and arm64 and no failed runs. Links are the 500 Mbit/s × 50 ms hub link (240 ms FIFO bucket, or fq_codel with ECN marking under the same rate) and one 500 Mbit/s × 300 ms link.

### What changed in the method

- **One measure for both stacks.** Plain picoquic's receiver now records each event's one-way delay, as ours does. Both use the same window: from 30% of the link's own bulk to its end, minus that link's baseline. Raw's round trip is still recorded ("rt").
- **The same receivers for both.** Every peer count ran with 2 receiver processes, and again with one process per peer, for both stacks.
- **Queue over the "all sending" window.** "q p50 all" covers only the time when every link is still sending, from the last link's first byte to the first link's last. This removes the nearly empty tail that raw's uneven finishes added in R5.
- **Sums over the sender's links, every 10 ms**, in ms of the link rate (the base RTT is 50 ms):
  - bytes in flight;
  - congestion windows (cwnd).
  - When the link is busy, in-flight ≈ 50 ms + queue.
- **Stack thread, in cores:** the sender's stack-thread CPU per KiB × goodput. For raw it is the whole sender process.
- ↑/↓ after a value means its 5-run range clears the base case's range on that runner. Bold means it does so on both runners.

### Q1. Measured the same way, with the same receivers, is our stack still worse?

FIFO bucket, 500 Mbit/s × 50 ms. Base for the raw rows: ours at the same peer count and layout.

| Receivers | Peers | Stack | ev p50 ms | worst p99 ms | q p50 all ms | q p99 ms | in-flight p50 ms | cwnd p50 ms | Goodput Mbit/s | rx runq ms/s |
|---|---|---|---|---|---|---|---|---|---|---|
| 2 processes | 8 | ours | 10.3 / 1.6 | 25.8 / 18.4 | 10.4 / 2.2 | 68.5 / 63.5 | 65.7 / 57.1 | 119 / 118 | 399 / 410 | 214 / 445 |
| 2 processes | 8 | plain picoquic | 36.3 / 27.0 | **68.0↑ / 63.6↑** | 32.4 / 38.5↑ | 68.3 / 66.2 | **93.5↑ / 93.1↑** | **134↑ / 132↑** | **325↓ / 348↓** | **10.6↓ / 8.8↓** |
| 2 processes | 16 | ours | 75.6 / 55.7 | 106 / 83.1 | 73.0 / 49.5 | 92.8 / 74.6 | 117 / 97.1 | 126 / 128 | 366 / 378 | 375 / 1,109 |
| 2 processes | 16 | plain picoquic | 6.2↓ / 37.7 | **66.3↓ / 71.8↓** | 36.9↓ / 38.9 | **66.2↓ / 68.0↓** | 91.4↓ / 95.9 | **134↑ / 138↑** | 311 / 329 | **10.9↓ / 8.0↓** |
| 2 processes | 32 | ours | 83.9 / 33.5 | 120 / 62.1 | 75.2 / 26.9 | 103 / 67.8 | 122 / 84.1 | 130 / 125 | 356 / 349 | 700 / 2,932 |
| 2 processes | 32 | plain picoquic | 8.9↓ / 18.1 | 56.3↓ / 56.4 | 35.7↓ / 31.5 | 65.0↓ / 65.7 | 87.5↓ / 88.4 | **137↑ / 141↑** | 385 / 328 | **12.9↓ / 11.0↓** |
| one per peer | 8 | ours | 9.0 / 39.1 | 17.5 / 67.1 | 9.3 / 27.5 | 71.0 / 64.0 | 64.1 / 87.9 | 118 / 122 | 398 / 415 | 544 / 405 |
| one per peer | 8 | plain picoquic | 1.8 / 49.1 | 61.9↑ / 67.6 | 23.7↑ / 43.9 | 64.3 / 75.7↑ | **80.4↑ / 98.6↑** | **129↑ / 133↑** | 385 / 300↓ | **31.5↓ / 5.9↓** |
| one per peer | 16 | ours | 61.7 / 73.0 | 101 / 86.1 | 61.3 / 61.5 | 88.1 / 86.8 | 114 / 119 | 127 / 129 | 361 / 388 | 1,522 / 1,213 |
| one per peer | 16 | plain picoquic | 36.9 / 44.1 | **66.7↓ / 72.8↓** | **36.2↓ / 37.0↓** | 67.5↓ / 72.7 | **90.4↓ / 96.3↓** | 133↑ / 133 | 280↓ / 301 | **51.7↓ / 13.7↓** |
| one per peer | 32 | ours | 72.1 / 80.7 | 101 / 110 | 69.8 / 75.1 | 84.2 / 102 | 118 / 128 | 131 / 134 | 353 / 370 | 5,421 / 4,074 |
| one per peer | 32 | plain picoquic | **47.4↓ / 56.6↓** | **71.2↓ / 73.5↓** | **43.8↓ / 46.2↓** | 68.0 / 71.5↓ | **97.8↓ / 105↓** | 131 / 133 | 375 / 288↓ | **140↓ / 36.0↓** |

Behind fq_codel with ECN marking (ours with `--ecn on`; plain picoquic marks ECT(0) itself):

| Receivers | Peers | Stack | ev p50 ms | worst p99 ms | q p99 ms | Goodput Mbit/s | CE marks |
|---|---|---|---|---|---|---|---|
| 2 processes | 8 | ours | 0.9 / 0.9 | 11.9 / 14.7 | 73.9 / 55.0 | 360 / 370 | 52 / 55 |
| 2 processes | 8 | plain picoquic | 0.7 / 0.5 | 15.1 / 13.6 | 66.8 / 68.0 | 333 / 314↓ | 17 / 15↓ |
| 2 processes | 16 | ours | 1.1 / 1.3 | 24.6 / 145 | 101 / 47.3 | 341 / 350 | 161 / 136 |
| 2 processes | 16 | plain picoquic | **−0.5↓ / −0.3↓** | 17.6 / 20.3 | 60.3↓ / 70.8↑ | 346 / 318 | **22↓ / 25↓** |
| 2 processes | 32 | ours | 1.5 / 1.6 | 75.3 / 35.4 | 65.8 / 70.2 | 350 / 359 | 271 / 249 |
| 2 processes | 32 | plain picoquic | −0.6 / 0.0 | 10.7↓ / 15.8 | 62.8 / 65.5 | 365 / 345 | 120↓ / 132 |
| one per peer | 8 | ours | 1.1 / 1.0 | 12.5 / 14.9 | 84.2 / 74.9 | 365 / 360 | 56 / 51 |
| one per peer | 8 | plain picoquic | **1.7↑ / 1.8↑** | 45.6 / 14.3 | **60.8↓ / 51.0↓** | 390 / 390↑ | 52 / 41↓ |
| one per peer | 16 | ours | 1.2 / 1.2 | 29.4 / 68.1 | 98.1 / 89.0 | 339 / 352 | 160 / 129 |
| one per peer | 16 | plain picoquic | 1.7↑ / 1.6 | 17.9 / 13.9 | 63.1 / 60.9 | **384↑ / 373↑** | 109↓ / 95 |
| one per peer | 32 | ours | 1.4 / 1.8 | 227 / 61.8 | 85.8 / 35.9 | 352 / 347 | 309 / 240 |
| one per peer | 32 | plain picoquic | 1.8↑ / 1.9 | 28.2 / 11.0↓ | 63.4 / 62.3 | 360 / 388↑ | 244 / 164↓ |

**Answer: yes on the FIFO at 16 and 32 peers (measured). No median gap behind fq_codel.**

- **The measure was not the cause.** Raw's round-trip median is within 2 ms of its one-way median in 10 of 12 cells. At 32 peers, for example: 9.8 against 8.9 ms with 2 processes, and 47.3 against 47.4 ms with one per peer. The other two cells (x64, 3.6 and 8.7 ms apart) have runs that range from 1 to 47 ms.
- **On the FIFO, with the same receivers, our stack builds more queue at 16 and 32 peers:**
  - The worst link's p99 moved on both runners at 16 peers in both layouts, and at 32 peers with one process per peer. It is 11–40 ms worse; at 32 peers with one process per peer, 101 / 110 against 71 / 74 ms.
  - The queue while all links send moved on both at 16 and 32 peers with one process per peer: 61–75 against 36–46 ms.
  - The event median moved on both at 32 peers with one process per peer (72.1 / 80.7 against 47.4 / 56.6 ms). With 2 processes it moved on x64 only (83.9 against 8.9 ms); our arm64 runs range 1.8–75.6 ms.
- **At 8 peers ours is the better one:** plain picoquic's worst p99 is 68.0 / 63.6 against 25.8 / 18.4 ms (moved on both, 2 processes).
- **How the gap shows in the sender (measured):**
  - Our flows sit at their window: summed in-flight 117–130 ms against summed cwnd 126–137 ms.
  - Plain picoquic's do not: 88–98 ms in flight against 131–141 ms of cwnd. Its windows are as large as ours or larger (moved up on both runners at all three peer counts with 2 processes).
  - So plain picoquic's flows are held by their pacing rate, while ours fill the window: together our 32 flows send faster than the link.
  - That our flows' bandwidth estimates or pacing rates are higher is likely, not measured.
- **Behind fq_codel with ECN the median is +1–2 ms for both.** Our worst link's tail is larger in median (75 / 35 against 11 / 16 ms; 227 / 62 against 28 / 11 ms) but moved on one runner only, so that is likely, not measured. Our runs range up to 416 ms.

### Q2. Which of our settings makes it?

32 peers, 2 receiver processes, FIFO bucket. Each row changes one of our settings to plain picoquic's value. Base: d3.

| Case | ev p50 ms | worst p99 ms | q p50 all ms | q p99 ms | in-flight p50 ms | Goodput Mbit/s | Stack thread, cores | rx runq ms/s |
|---|---|---|---|---|---|---|---|---|
| d3 (as measured so far) | 86.3 / 67.1 | 123 / 87.2 | 77.6 / 62.5 | 112 / 74.2 | 130 / 110 | 371 / 354 | 0.38 / 0.67 | 1,257 / 2,503 |
| train mode off | **67.1↓ / 36.0↓** | **79.3↓ / 69.8↓** | **58.3↓ / 33.8↓** | 80.9 / 69.6 | 113 / 87.3↓ | **404↑ / 397↑** | 0.66 / 0.89 | **3,194↑ / 6,318↑** |
| max 10 packets per send | 82.8 / 57.5 | 123 / 86.7 | 76.1 / 67.5 | 110 / 77.9 | 127 / 115 | 369 / 345 | 0.38 / 0.65 | 1,285 / 2,622 |
| whole 64 MiB window at once | 71.5 / 51.2 | 114 / 76.7 | 69.0 / 41.9 | 104 / 71.6 | 118 / 95.4 | 368 / 370 | 0.39 / 0.69 | 1,342 / 3,506 |
| 1440-byte packets | 80.0 / 41.8↓ | 114 / 80.3 | 70.8 / 37.1↓ | 107 / 76.1 | 121 / 91.4↓ | 373 / 366 | 0.40 / 0.73 | 1,399 / 3,022 |
| the four above together | **55.4↓ / 24.6↓** | **76.8↓ / 50.9↓** | **52.0↓ / 25.0↓** | 68.3 / 66.0 | 106 / 77.4↓ | 403↑ / 392 | 0.67 / 0.89 | **3,380↑ / 6,468↑** |
| GSO off | **2.8↓ / 1.4↓** | **24.3↓ / 2.0↓** | **4.4↓ / 0.9↓** | 68.8 / 2.4↓ | **59.6↓ / 49.1↓** | 415↑ / 375 | 0.71 / 0.92 | **3,593↑ / 9,812↑** |
| plain picoquic | **20.9↓ / 27.6↓** | 55.1↓ / 64.6 | **34.7↓ / 31.2↓** | 66.3↓ / 68.8 | **88.7↓ / 86.5↓** | 364 / 343 | 0.33 / 0.38 (process) | **13.0↓ / 12.0↓** |

- **One correction to the setup.** The "max 10 packets per send" row was meant to match plain picoquic, but picoquic's own loop sends up to 64 KiB per send when GSO is on (sockloop.c:3054–3056). That is 44 packets, and 42-packet sends (62,244 B) were seen at fq_codel in Q3. Its constant 10 (`PICOQUIC_PACKET_LOOP_SEND_MAX`) counts packets per loop pass, not per send (sockloop.c:3280, 3294). So that row moved away from plain picoquic, not toward it. It moved nothing either way.
- Behind fq_codel with ECN (R7 w7_q2fqe), no flip moved the event median: every case was +1.1–1.5 ms, and plain picoquic −0.3 / −0.1 ms.

**Answer:**

- **Train mode is the setting that makes most of the gap (measured).** Turning it off:
  - cut ev p50 by 19 / 31 ms, the worst p99 by 44 / 17 ms, and the all-sending queue by 19 / 29 ms;
  - raised goodput 9% / 12%. All moved on both runners.
  - Against plain picoquic, the event medians can no longer be told apart on arm64 (ranges 18.8–39.9 against 13.9–36.9 ms). On x64 the gap remains: 51.8–67.9 against 14.6–36.2 ms.
  - **The cost:** the stack thread goes from 0.38 to 0.66 of a core on x64 (+74%) and from 0.67 to 0.89 on arm64 (+33%). The receivers' run-queue wait rises 2.5×. This is the cost A1 already records: on single links at ≤150 ms, turning trains off made event delay and CPU worse.
- **With all four of plain picoquic's values** (train mode off, 10 packets per send, the whole window, 1440-byte packets), our stack can no longer be told apart from plain picoquic on either runner by the flip rule:
  - ev p50 ranges 25.5–65.5 against 14.6–36.2 ms on x64, and 2.6–37.9 against 13.9–36.9 ms on arm64;
  - the worst p99 and the queue overlap too.
  - The x64 median is still 2.6× plain picoquic's (55 against 21 ms), so a remaining x64 gap is likely.
  - The other three settings moved nothing alone, so this result is train mode's.
- **The window and the packet size do not limit here.** The whole 64 MiB window at once and 1440-byte packets moved no event delay on both runners.
- **GSO off removed the queue entirely (measured), to below plain picoquic.** On arm64 all 5 runs sat at +1.2–1.4 ms; on x64, 4 of 5 runs were at +1.9–9.0 ms and one at +45 ms.
  - It is likely not a fix. It puts the stack thread at 0.71 / 0.92 of a core, so on arm64 the sender is about CPU-bound and can no longer overfill the link.
  - Plain picoquic keeps GSO on and keeps its queue at 31–35 ms with a third of a core.
  - It is listed as limiting by the flip rule (E13, a trade-off), not as a candidate default.
- **What is left: the differences that have no switch.** Train mode is our default, not a plain-picoquic difference that remains once it is matched. Our flows fill their window and plain picoquic's do not (Q1), even with train mode off: in-flight 113 / 87 against cwnd 130 / 127 ms. Ranked by the evidence so far:
  1. **Our receive path (likely the first suspect).**
     - Our receivers use 3–4× the CPU of plain picoquic's: busy 57 / 71% against 19 / 17%, and run-queue wait 1,257 / 2,503 against 13 / 12 ms/s, at 32 peers on 2 processes.
     - A loaded receiver delays ACKs and sends them in bunches. Bunched ACKs make BBR's delivery-rate samples too high, and its max filter keeps them, which would hold the flows at their window.
     - Against it: train mode off raised the receivers' wait 2.5× and still cut the queue; and in R5, cutting the wait 4–9× did not move the delay.
  2. **The sender's per-send work.** That is `plan_all` over every link before each train, the events-first scheduler, and staging (`room_ceiling`).
     - Per KiB, our stack thread alone spends 1.1–1.7× plain picoquic's whole sender process, and 1.8–2.0× with train mode off. A slower loop sends after longer gaps and in bigger bursts.
     - No direct evidence either way.
  3. **The stack and app threads.** Events cross a queue from the app thread; that is unlikely to change the queue's size.
- **How to tell them apart** (proposed, not run):
  1. Sample each link's BBR bandwidth estimate, pacing rate and cwnd every 10 ms in both stacks. Our probe already has the estimate and the pacing rate; plain picoquic gets them from `picoquic_get_default_path_quality`. If our pacing rates sum above 500 Mbit/s and plain picoquic's do not, the overestimate is confirmed.
  2. Count ACKs per received batch and the gaps between ACKs at the sender, for both. This tests the receive path directly.
  3. Give our receivers more cores, for example 4 receiver cores on a larger runner. If the queue falls to plain picoquic's, it is the receive path.
  4. Run both stacks with events off (`--event-hz 0`). If the gap remains, the events-first scheduler and event staging are not it.

### Q3. The excess losses

500 Mbit/s × 300 ms, one link, 1 GiB, with GSO on and off in both stacks:

- "Excess" is lost − spurious − bucket drops.
- "Missing" is packets our stack handed to the kernel that the bottleneck counted neither as sent nor as dropped.
- "Largest send" is fq_codel's `maxpacket`.
- Base for each row: ours; for plain picoquic without GSO, plain picoquic.

| Bottleneck | Case | Drops | Lost | Spurious | Excess | Missing | Largest send, B | worst p99 ms | q p99 ms | Goodput Mbit/s | tx µs/KiB |
|---|---|---|---|---|---|---|---|---|---|---|---|
| FIFO | ours, GSO | 414 / 361 | 10,653 / 10,400 | 1 / 1 | 10,298 / 10,025 | 10,282 / 10,009 | – | 66.2 / 66.6 | 236 / 238 | 419 / 413 | 3.2 / 2.9 |
| FIFO | ours, no GSO | **3,226↑ / 4,852↑** | **3,227↓ / 4,853↓** | 1 / 1 | **0↓ / 0↓** | **−16↓ / −16↓** | – | 63.5↓ / 67.1 | 232 / 239 | 414 / 422 | **10.5↑ / 9.6↑** |
| FIFO | plain picoquic, GSO | **2,500↑ / 4,497↑** | 3,846↓ / 4,912 | **345↑ / 34↑** | **936↓ / 691↓** | – | – | **63.5↓ / 63.1↓** | 235 / 237 | 434 / 443 | 6.8 / 6.1 |
| FIFO | plain picoquic, no GSO | 6,612 / 10,711 | 7,542 / 10,721 | 688 / 6 | **0↓ / 0↓** | – | – | 60.3↓ / 62.7 | 235 / 238 | 422 / 429 | **11.9↑ / 9.2↑** |
| fq_codel | ours, GSO | 112 / 113 | 1,672 / 1,717 | 1 / 1 | 1,557 / 1,603 | 1,541 / 1,586 | 49,172 / 49,172 | 284 / 336 | 379 / 240 | 410 / 401 | 2.0 / 2.9 |
| fq_codel | ours, no GSO | **10,235↑ / 5,327↑** | 10,455↑ / 5,328 | 40 / 1 | **0↓ / 0↓** | **−16↓ / −17↓** | **1,514↓ / 1,514↓** | 66.8 / 66.6 | 243↓ / 206 | 411 / 407 | **5.0↑ / 9.2↑** |
| fq_codel | plain picoquic, GSO | 5,492↑ / 5,238 | 10,200↑ / 10,004 | 33 / 48↑ | 4,521↑ / 3,379 | – | **62,244↑ / 62,244↑** | 176 / 202 | 259 / 277 | 420↑ / 418 | **3.4↑ / 6.0↑** |
| fq_codel | plain picoquic, no GSO | 4,735 / 4,988 | 4,885 / 5,312 | 99 / 324↑ | **0↓ / 0↓** | – | **1,482↓ / 1,482↓** | 63.1 / 62.7 | **236↓ / 239↓** | 416 / 414 | **4.6↑ / 8.2↑** |

**Answer (measured): they are real lost packets, which the bottleneck counts once per GSO send instead of once per packet. Both stacks show it.**

- **The flip.** With GSO off, lost equals drops exactly in both stacks: excess 0 on every row (moved on both runners). With GSO on, ours shows 10,025–10,298 excess on the FIFO and 1,557–1,603 behind fq_codel. In each case that equals "missing" plus a constant 16–17, as on every 500 Mbit/s × 300 ms row of R6.
- **Plain picoquic too.** It sends up to 42 packets in one GSO send here (62,244 B at fq_codel), so it shows the same effect: excess 936 / 691 on the FIFO and 4,521 / 3,379 behind fq_codel.
- **Why, in the runners' kernel** (7.0.0-1020-azure and 7.0.0-1018-aws, cited from v7.0):
  1. A GSO send reaches the bottleneck's queue as one kernel packet. The kernel splits it only after the queue, when the device lacks GSO (dev.c:4019, 4036–4039), and the bench turns GSO off on the veths (run.py:79).
  2. The queues' "Sent … pkt" counts its segments (dev.c:4106–4117; sch_generic.h:890–897, 937–941).
  3. A drop counts once per kernel packet:
     - `qdisc_drop` (sch_generic.h:1342–1349);
     - bfifo drops the whole packet (sch_fifo.c:19–26);
     - tbf hands packets up to its burst size whole to its child (sch_tbf.c:253–263; max_size is the burst, :400) and counts the child's refusal once. Only larger packets are split, and then each segment's drop counts (205–244, :228);
     - netem counts it once more (sch_netem.c:749–753);
     - CoDel drops a whole packet at dequeue and counts one (sch_fq_codel.c:274–280);
     - parents add one per packet (sch_api.c:776, 810).
  4. picoquic counts each packet:
     - a packet is lost when one 3 numbers later is acked (loss_recovery.c:570), or when its RACK timer expires (578–592);
     - each lost packet adds 1 to `nb_losses_found` (loss_recovery.c:897–923, at :911), through `picoquic_process_lost_packet` (791–870, counted at :810);
     - its frames are queued to be sent again (:849);
     - `quality.lost` reports that count (quicctx.c:2912–2914), and our stack copies it (transmit.cpp:75–76);
     - a loss that turns out spurious (acked later) adds to `nb_spurious` (frames.c:2746, 2792): 1 per run for ours.
- **Real resends, not just counting.** Every excess packet did not arrive and was sent again.
  - On the FIFO, our sender lost 10,400–10,650 packets with GSO on, about 1.5% of the bytes, against 3,227–4,853 with GSO off (moved down on both). A drop takes a whole train, so fewer drops lose more packets.
  - Goodput did not move.
- **Which links show it.** It depends on whether a train passes the bucket whole:

  | Link | tbf burst | Train at the queue |
  |---|---|---|
  | 500 Mbit/s × 300 ms | 62,500 B | 33 packets, whole |
  | 200 Mbit/s × 150 ms | 25,000 B | largest seen at fq_codel: 2 packets |
  | hub, 500 Mbit/s × 50 ms | 3,028 B | split into single packets |

  The hub rows of R5 and R7 are therefore unaffected (largest send 3,028 B).

**This is a bench artifact behind fq_codel, and it changes one earlier headline.**

- **Why.** The bench puts the bottleneck on the sender's own veth, before the kernel splits the train, so one CoDel drop or mark takes a whole train of up to 33 (ours) or 42 (plain picoquic) packets. A router sees single packets, and CoDel drops or marks one at a time.
  - In R6, 226 CoDel drops cost 2,995 lost packets.
  - 258 marks turned into 3,429 CE packets at the receiver: 13 per mark.
- **What it changes.** Behind fq_codel at 500 Mbit/s × 300 ms, our worst link's p99 was 284 / 336 ms with GSO on and 66.8 / 66.6 ms with it off. Plain picoquic went from 176 / 202 to 63.1 / 62.7 ms. The ranges overlap, so this is likely, not measured; plain picoquic's queue p99 did move down on both.
  - R6 B4's headline gain for ECN (event p99 297 → 67 ms at that link) is therefore likely mostly this artifact: without ECN, but with single-packet drops, the same link gives about 67 ms.
  - ECN's other results stand: drops → 0 on every row, and marks for drops at 32 peers.
- **On the FIFO** a train that meets a full queue loses most of its packets on a real router too, so there the effect is likely close to real.
- **Bench fix (proposed, not made):** shape where packets are already split. For example, put netem, tbf and fq_codel on an ifb at the receiving veth's ingress, so the queue sees single packets while the sender keeps GSO.

### Verdict

1. **Yes, our stack still does worse than plain picoquic at 16–32 peers on a FIFO bottleneck**, with the same measure and the same receivers (measured).
   - Worst link: +11 to +40 ms.
   - Queue while all links send: about +25–30 ms.
   - Event median at 32 peers with one receiver per peer: +25 ms.
   - At 8 peers ours is better. Behind fq_codel with ECN there is no median gap.
2. **Train mode makes most of the gap (measured).**
   - Off: −19 / −31 ms event median, and +9% / +12% goodput.
   - It costs +74% / +33% stack CPU.
   - With plain picoquic's four values, the gap is no longer measurable by the flip rule; a remaining x64 gap (55 against 21 ms) is likely.
   - GSO off removes the queue, likely by making the sender CPU-bound; it is not a candidate.
3. **What remains is in our stack's structure**, not in a picoquic setting. Our flows fill their window and plain picoquic's do not. Our receive path is the likely first suspect; the four tests above would separate it from the sender's per-send work.
4. **The excess losses are real lost packets** that the bottleneck counts per GSO send (measured by the GSO flip, in both stacks). They are a bench artifact behind fq_codel, where they make R6's ECN gain at 500 Mbit/s × 300 ms likely mostly the bench's.

## Many peers: status

Round 8 asked two things: why our stack builds more queue than plain picoquic with many peers, and for a fix that leaves single links no worse. It ran in five waves:

| Wave | Commit | Run | What it measured |
|---|---|---|---|
| 8 | `23f9d4f` | 49791255328 | The bench fix, and the mechanism at 32 peers |
| 8b (step 4) | `d424dde` | 49803650453 | Plain picoquic's send rules (`passtime`, `sockloop`) at 8/16/32 peers; six single links; the R7 control |
| 9 | `e496b01` | 49808153173 | The fair receiver layout and paced progress, at 16/32 peers and on two single links |
| 10 | `7ce3816` | 49867019933 | fq_codel buckets (65,536 buckets, plain picoquic with a port per peer, no ECN), 8 peers, four more single links, absolute delays |
| 11 | `ba9033e` | 49981541419 | Paced progress with train mode off, on every link type |
| Side run | `a5e738a` | 49982739919 | fq_codel+ECN, 65,536 buckets, 16/32 peers: paced progress and train mode crossed, the ACK clock per link |

All 12 wave 9 jobs and all 16 wave 10 jobs were green, with no failed runs and no sampler errors.

**Status: paced progress meets the bar on the FIFO and at 8 peers, not yet everywhere.**
- **No worse than plain picoquic and d3:** the FIFO at 8–32 peers, fq_codel at 8 peers, Wi-Fi on absolute delays.
- **Not yet:**
  - behind fq_codel at 16–32 peers, ours' worst-link tail and lone stalls;
  - single-link goodput;
  - a small event p50 cost on near-empty queues.

Wave 11 and the side run flipped train mode with it. The outcome is "The final pick": D3 plus paced progress, train mode on.

### What changed in the bench

- **The bottleneck sees single packets.**
  - The bucket is now `tbf … peakrate 10gbit mtu 1514`. That makes its `max_size` 1,514 bytes, so `tbf_enqueue` splits every GSO train before queueing it (kernel `sch_tbf.c`, `tbf_segment`).
  - Packets lost now equal the bucket's drops: the excess is 0 for both stacks on both runners (wave 8, 500 Mbit/s × 300 ms, FIFO and fq_codel).
- **A fair receiver layout** (`--rx-thread one`).
  - Before, our bench receiver ran one QuicStack per peer, each with its own loop thread and verifier thread: about 65 threads for 32 peers on 2 cores. Plain picoquic's receiver runs one thread for all its peers.
  - A real iPad runs one stack on its own CPU, so neither layout's CPU contention is real. The fair equivalent is one thread for all peers, for both stacks.
  - `one` drives every stack with `QuicStack::step(0)`. It sleeps in one epoll over all the stacks' descriptors, with a timer for the earliest due wake. This is bench only, through `QuicStackTesting::wait_fd` and `next_wait_us`.
- **Backlog every 5 ms over netlink** (`backlog_nl.py`): about 860–1,000 samples per window instead of about 25.
- **New figures per repeat:**
  - stalled links (added p99 over 100 ms);
  - data per receiver packet;
  - data per ACK frame heard by the sender's congestion controller, for both stacks;
  - control writes per receiver packet;
  - the receivers' ACK gap and delay as picoquic holds them.
- **Runner CPUs differ per job:** Neoverse-N2/V3, EPYC 7763/9V74, Xeon 8370C/8573C/6973P/6975P. Every comparison below is inside one job.

### Step 4 (wave 8b): what it showed

**Our many-peer FIFO result depends on the runner CPU.** d3 at 32 peers on the split bench:

| Runner | Receiver run queue | Queue p50 | Summed flight |
|---|---|---|---|
| Neoverse-N2 (fifo and control jobs) | 1.8 s/s | 1.6–1.8 ms | 55 ms |
| Xeon 6975P (control job) | 0.88 s/s | 31.9 ms | 86 ms |
| Xeon 8573C (fifo job) | 0.99 s/s | 73.7 ms | 127 ms |

- On the Xeon 8573C, plain picoquic is better (ranges apart): ev p50 44.3 against 74.8 ms, worst p99 67.2 against 84.5 ms, goodput 416 against 383 Mbit/s.
- Starved receivers had hidden the overfill. Wave 8's "the R7 gap is gone" held only on slow runners.

**R7's queue numbers came partly from the unsplit bench.** The R7 control at 32 peers, queue p50:

| Runner | Split | Unsplit (R7) | Unsplit, 2 receiver processes |
|---|---|---|---|
| Neoverse-N2 | 1.62 ms | 59.9 ms (moved) | 68.8 ms (moved) |
| Xeon 6975P | 31.9 ms | 76.3 ms (moved) | 74.6 ms |

- On the Neoverse-N2, splitting removes R7's numbers.
- On the Xeon 6975P, the unsplit bench raises the queue and stalls all 32 links in every repeat (worst p99 123–134 ms). Even split, ours fills the FIFO in 3 of 5 repeats.
- Plain picoquic is unchanged by the split.

**Neither of plain picoquic's send rules is a fix.**

- `passtime` is worse than d3 on the FIFO at 8 peers on the Xeon 8573C (ev p50 22.8 against 2.24 ms) and at 16 peers on the Neoverse-N2 (12.1 against 1.53 ms). It is also worse on fq_codel+ECN at 16 peers on the EPYC 7763 (ev p50 1.15 against 0.96 ms).
- `sockloop` is worse in three small cells:
  - fq_codel+ECN at 8 peers on the EPYC 7763, ev p50 0.98 against 0.89 ms;
  - sender CPU at 16 peers on fq_codel+ECN, +3.5%;
  - sender CPU on 500 Mbit/s × 300 ms, +1.5%.
- Neither removes the overfill or the fq_codel stalls.

**Single links (six types), d3 against plain picoquic, ranges apart on both runners:**

| Link | d3 | Plain picoquic |
|---|---|---|
| Wi-Fi, worst p99 | 16.3–16.7 ms | 10.6–11.1 ms |
| 500 Mbit/s × 300 ms, ev p50 | 3.8 ms | 3.4 ms |
| 500 Mbit/s × 300 ms, worst p99 | 65.5–67.7 ms | 63.1 ms |
| 50 Mbit/s × 50 ms, goodput | 44.4–44.7 Mbit/s | 46.7 Mbit/s |

Everywhere else d3 is equal or better. On Wi-Fi, plain picoquic's event p50 is far worse (13.9–14.6 against 2.4–3.1 ms).

### Why our receivers send so many packets

**Most of our receivers' packets carry no new ACK.** In wave 9 at 32 peers on the FIFO:
- with progress written per read, the receivers sent a packet every 1.7–2.2 data packets;
- the hub's congestion controller heard an ACK frame of new packets only every 9.2–9.3;
- so 77–81% of their packets carry no new ACK.

**Those packets are our Progress messages.**
1. Every fragment handed up queues a progress entry (`receive.cpp` `track_handed_up`).
2. The read wakes the loop (`quic_stack.cpp:412`).
3. `drive_link` calls `send_control` on every pass (`link.cpp:453`).
4. `send_control` writes the entry to the control stream (`receive.cpp:509`, `picoquic_add_to_stream` at :533).
5. Each write is an ACK-eliciting STREAM frame, and the loop sends it at once, usually in a packet of its own.

**picoquic decides ACKs the same way in both stacks:**
- the gap/delay rule, `frames.c:4456–4500`;
- a packet carries an ACK only when that rule says so, `sender.c:3061–3066`;
- the hub sets each receiver's ACK frequency with ACK_FREQUENCY frames (`frames.c:3015–3153`).

**Wave 9 measured it directly:**
- **ACK gap and delay.** On the FIFO the receivers hold the same ACK gap in both stacks (40–42 at 32 peers, 62–64 at 16) and the same 10 ms ACK delay.
- **ACK frames heard.** Ours hears one every 8.8–9.3 data packets at 32 peers and every 15.7–17.2 at 16; plain picoquic every 10.0–10.1 and 18.7–19.0.
- **Control writes per receiver packet:** 1.3–2.7 with progress per read, 0.54–0.56 paced.

### Wave 9 tables

All results are inside one job.

- Event p50 and worst p99 are median [min–max] over 5 repeats. The other columns are medians.
- ↑/↓ means the 5-run range clears d3's range in the same job.
- "stalled" is the number of stalled links in each repeat.
- q p50 and q p99 cover the window when every link is sending; q max covers the bulk.
- "flight sum" and "bw sum x" are the sender's summed bytes in flight (ms of the link) and its summed BBR bandwidth estimate (× the link). Each is a p50 over 10 ms samples.
- "data/ACK heard" counts ACK frames of new packets heard by the sender's congestion controller. That is `probe.c` for ours, and the same wrapper in `rt_picoquic.c` for plain picoquic.
- Busy shares are the share of the two cores each side has. "rx runq" is the receivers' run-queue wait, in ms per second.
- "data/rx pkt" is the hub's data packets per receiver packet, and "ctl/rx pkt" is control writes per receiver packet. "rx ack gap" is the ACK gap the receivers hold (median link).

The cases:

- `d3` is today's stack with today's bench layout.
- `one` is the fair receiver layout.
- `paced` writes progress at most once per min(rtt/4, 10 ms). That is the ACK delay picoquic asks of a peer (`frames.c:3065–3082`).
- `sockloop` is plain picoquic's send loop: 10 packets per pass, one time per pass.
- `raw` is plain picoquic.

#### w9_fifo32, arm64 (Neoverse-V3; fast500_rtt50_s, 32 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 69.6 [61.5-73.2] | 82.8 [77.1-86.3] | 0,0,0,0,0 | 405 | 18.1 | 28.0 | 488 | 2.07 | 9.3 | 1.31 | 68.5 | 89.0 | 103 | 123 | 1.08 | 42.0 |
| one | 67.7 [52.9-69.3] | 79.0 [78.5-80.7] | 0,0,0,0,0 | 411 | 15.3 ↓ | 44.9 ↑ | 1.2 ↓ | 1.74 | 9.28 | 1.57 ↑ | 60.6 | 97.1 | 103 | 115 | 1.07 | 41.0 |
| paced | 44.2 [24.7-51.6] ↓ | 77.8 [62.5-85.2] | 0,0,0,0,0 | 399 | 16.1 ↓ | 25.6 ↓ | 391 ↓ | 4.07 ↑ | 8.97 | 0.56 ↓ | 37.4 ↓ | 73.0 ↓ | 76.8 ↓ | 92.7 ↓ | 1.02 ↓ | 41.0 |
| one_paced | 33.8 [26.7-49.5] ↓ | 75.2 [72.9-93.5] | 0,0,0,0,0 | 411 | 11.9 ↓ | 44.5 ↑ | 0.4 ↓ | 4.1 ↑ | 9.06 | 0.56 ↓ | 27.7 ↓ | 71.9 ↓ | 75.3 ↓ | 84.1 ↓ | 1.02 ↓ | 42.0 |
| one_sockloop | 67.2 [61.9-68.8] | 78.5 [78.1-81.0] | 0,0,0,0,0 | 408 | 15.5 ↓ | 44.7 ↑ | 1.3 ↓ | 1.73 | 9.24 | 1.57 ↑ | 63.3 | 96.0 ↑ | 105 | 119 | 1.06 | 41.0 |
| one_paced_sockloop | 40.1 [30.2-48.6] ↓ | 77.6 [75.7-93.3] | 0,0,0,0,0 | 411 | 12.8 ↓ | 44.7 ↑ | 0.7 ↓ | 4.1 ↑ | 9.05 | 0.56 ↓ | 35.3 ↓ | 72.6 ↓ | 75.7 ↓ | 90.9 ↓ | 1.02 ↓ | 42.0 |
| raw | 46.4 [35.2-50.7] ↓ | 68.1 [64.9-79.0] | 0,0,0,0,0 | 419 | 9.4 ↓ | 10.4 ↓ | 2.8 ↓ | 4.62 ↑ | 9.99 ↑ | - | 39.6 ↓ | 76.0 ↓ | 78.6 ↓ | 98.3 ↓ | 1.02 ↓ | 42.0 |

#### w9_fifo32, x64 (Intel(R) Xeon(R) 6975P-C; fast500_rtt50_s, 32 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 62.0 [1.86-70.5] | 81.8 [17.3-86.1] | 0,0,0,0,0 | 389 | 34.2 | 42.4 | 768 | 2.16 | 9.26 | 1.34 | 57.0 | 85.8 | 95.8 | 112 | 1.09 | 42.0 |
| one | 37.2 [28.1-61.0] | 75.0 [69.4-79.6] | 0,0,0,0,0 | 402 | 31.6 ↓ | 44.6 | 1.9 ↓ | 1.74 | 9.2 | 1.46 ↑ | 34.7 | 91.8 | 103 | 89.5 | 1.07 | 41.0 |
| paced | 2.37 [2.22-4.44] | 43.3 [16.4-49.6] | 0,0,0,0,0 | 397 | 32.0 ↓ | 39.6 ↓ | 616 ↓ | 4 ↑ | 8.78 ↓ | 0.55 ↓ | 2.23 | 67.7 ↓ | 71.8 ↓ | 57.6 | 1.01 ↓ | 40.0 |
| one_paced | 5.25 [4.42-20.7] | 16.8 [13.7-49.8] | 0,0,0,0,0 | 412 ↑ | 28.9 ↓ | 44.4 | 0.9 ↓ | 4.05 ↑ | 8.92 | 0.55 ↓ | 4.53 | 67.5 ↓ | 70.8 ↓ | 60.0 | 1.01 ↓ | 42.0 |
| one_sockloop | 56.2 [53.8-65.0] | 80.1 [78.1-81.8] | 0,0,0,0,0 | 397 | 31.1 ↓ | 43.9 | 1.9 ↓ | 1.8 | 9.16 | 1.51 ↑ | 52.3 | 91.9 | 102 | 108 | 1.08 | 42.0 |
| one_paced_sockloop | 9.98 [5.97-14.4] | 23.4 [16.2-42.1] | 0,0,0,0,0 | 409 ↑ | 29.7 ↓ | 44.3 | 1.4 ↓ | 4.06 ↑ | 8.92 | 0.55 ↓ | 8.33 | 67.4 ↓ | 70.9 ↓ | 64.1 | 1.01 ↓ | 42.0 |
| raw | 39.7 [1.65-52.5] | 67.8 [63.9-74.4] | 0,0,0,0,0 | 414 | 24.9 ↓ | 17.2 ↓ | 4.3 ↓ | 4.66 ↑ | 10.1 ↑ | - | 38.2 | 74.5 | 76.8 ↓ | 97.3 | 1.02 ↓ | 42.0 |

#### w9_fifo16, arm64 (Neoverse-N2; fast500_rtt50_s, 16 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 1.44 [1.25-1.51] | 18.5 [16.0-20.2] | 0,0,0,0,0 | 375 | 33.4 | 48.9 | 867 | 2.64 | 15.9 | 1.39 | 1.62 | 79.0 | 85.5 | 54.5 | 1.05 | 62.0 |
| one | 1.63 [1.54-1.85] ↑ | 17.4 [15.2-35.7] | 0,0,0,0,0 | 391 | 28.7 | 43.0 ↓ | 2.6 ↓ | 2.54 | 16.6 ↑ | 2.11 ↑ | 1.72 | 107 ↑ | 110 ↑ | 55.9 | 1.04 | 64.0 |
| paced | 1.91 [1.78-2.01] ↑ | 16.8 [13.0-36.8] | 0,0,0,0,0 | 383 | 32.3 | 43.8 ↓ | 638 ↓ | 7.2 ↑ | 15.7 ↓ | 0.54 ↓ | 1.6 | 65.4 ↓ | 70.0 ↓ | 55.0 | 1.01 ↓ | 64.0 |
| one_paced | 1.83 [1.65-1.89] ↑ | 56.9 [14.6-88.2] | 0,0,0,0,0 | 401 | 27.3 | 43.3 ↓ | 2.5 ↓ | 7.44 ↑ | 16.1 | 0.55 ↓ | 1.87 | 68.8 | 72.0 | 55.6 | 1 ↓ | 64.0 |
| one_sockloop | 43.9 [1.6-72.2] ↑ | 75.8 [16.0-81.7] | 0,0,0,0,0 | 403 | 29.6 ↓ | 43.7 ↓ | 2.1 ↓ | 3.19 | 17.2 ↑ | 2.66 ↑ | 38.6 | 105 ↑ | 110 ↑ | 96.7 | 1.08 | 64.0 |
| one_paced_sockloop | 2.1 [1.73-10.6] ↑ | 26.2 [14.3-61.0] | 0,0,0,0,0 | 379 | 28.6 ↓ | 40.9 ↓ | 1.8 ↓ | 7.23 ↑ | 15.8 | 0.55 ↓ | 2.01 | 66.9 ↓ | 69.7 ↓ | 56.5 | 1.01 ↓ | 64.0 |
| raw | 36.6 [26.6-60.4] ↑ | 69.5 [64.4-76.8] ↑ | 0,0,0,0,0 | 404 | 20.9 ↓ | 16.6 ↓ | 6.4 ↓ | 8.76 ↑ | 18.7 ↑ | - | 44.9 ↑ | 73.5 ↓ | 75.2 ↓ | 104 ↑ | 1.02 ↓ | 64.0 |

#### w9_fifo16, x64 (INTEL(R) XEON(R) PLATINUM 8573C; fast500_rtt50_s, 16 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 4.71 [2.96-23.2] | 18.7 [16.3-59.1] | 0,0,0,0,0 | 397 | 29.3 | 40.2 | 593 | 2.84 | 16.5 | 1.55 | 4.63 | 82.0 | 87.7 | 59.8 | 1.04 | 62.0 |
| one | 8.12 [1.77-18.1] | 27.3 [14.1-53.9] | 0,0,0,0,0 | 390 | 24.3 ↓ | 41.8 | 2.3 ↓ | 2.37 | 16.7 | 2.13 | 7.82 | 101 ↑ | 105 ↑ | 63.1 | 1.03 | 64.0 |
| paced | 2.18 [1.98-2.38] ↓ | 41.4 [13.7-64.1] | 0,0,0,0,0 | 386 | 25.8 ↓ | 35.2 ↓ | 460 ↓ | 7.2 ↑ | 15.7 ↓ | 0.54 ↓ | 1.91 ↓ | 66.5 ↓ | 70.0 ↓ | 56.1 ↓ | 1 ↓ | 64.0 |
| one_paced | 2.29 [1.93-6.17] | 16.8 [14.2-51.6] | 0,0,0,0,0 | 400 | 22.5 ↓ | 41.3 | 2.4 ↓ | 7.34 ↑ | 16.1 ↓ | 0.55 ↓ | 2.35 | 65.7 ↓ | 70.2 ↓ | 56.9 | 1.01 ↓ | 64.0 |
| one_sockloop | 28.2 [1.98-72.2] | 63.8 [15.6-80.7] | 0,0,0,0,0 | 388 | 23.5 ↓ | 41.0 | 2.4 ↓ | 2.95 | 17.0 | 2.67 | 29.1 | 101 ↑ | 105 ↑ | 84.4 | 1.03 | 64.0 |
| one_paced_sockloop | 4.39 [2.01-9.94] | 19.0 [13.2-62.0] | 0,0,0,0,0 | 401 | 23.0 ↓ | 42.1 | 2 ↓ | 7.39 ↑ | 16.2 ↓ | 0.55 ↓ | 3.73 | 66.5 ↓ | 69.3 ↓ | 58.4 | 1 ↓ | 64.0 |
| raw | 34.9 [0.64-43.3] | 68.0 [62.6-74.5] ↑ | 0,0,0,0,0 | 354 | 18.8 ↓ | 14.3 ↓ | 5.5 ↓ | 8.95 ↑ | 19.0 ↑ | - | 36.4 ↑ | 71.5 ↓ | 74.2 ↓ | 94.7 ↑ | 1.01 ↓ | 64.0 |

#### w9_fqe32, arm64 (Neoverse-V3; fast500_rtt50_fqce_s, 32 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 1.3 [1.16-1.37] | 36.9 [15.5-287] | 1,0,0,7,0 | 370 | 19.1 | 35.6 | 1040 | 1.23 | 8.43 | 1.16 | 1.21 | 85.6 | 94.0 | 45.0 | 0.76 | 45.0 |
| one | 1.53 [1.37-1.66] | 131 [12.4-627] | 0,2,2,0,2 | 377 | 16.1 ↓ | 43.9 | 4.2 ↓ | 1.27 | 8.49 | 1.2 ↑ | 1.24 | 85.3 | 95.9 | 46.0 | 0.78 | 47.0 |
| paced | 1.84 [1.62-1.95] ↑ | 158 [12.6-350] | 2,2,2,0,1 | 375 | 16.4 ↓ | 28.9 ↓ | 700 ↓ | 3.81 ↑ | 8.34 | 0.55 ↓ | 1.6 | 62.6 ↓ | 64.2 ↓ | 51.5 | 0.88 | 37.0 ↓ |
| one_paced | 1.85 [1.78-1.93] ↑ | 58.6 [13.2-200] | 2,2,0,0,0 | 378 | 13.0 ↓ | 42.4 | 0.9 ↓ | 3.84 ↑ | 8.42 | 0.55 ↓ | 1.5 ↑ | 60.8 ↓ | 62.3 ↓ | 53.0 | 0.91 | 37.0 |
| one_sockloop | 1.62 [1.48-1.66] ↑ | 24.2 [15.0-431] | 0,0,0,0,2 | 384 | 16.7 ↓ | 44.6 ↑ | 4.1 ↓ | 1.31 ↑ | 8.58 | 1.22 ↑ | 1.26 | 86.6 | 97.3 | 47.6 | 0.77 | 48.0 |
| one_paced_sockloop | 1.94 [1.76-2.03] ↑ | 145 [12.7-159] | 2,2,0,2,0 | 367 | 13.1 ↓ | 41.6 ↑ | 0.9 ↓ | 3.81 ↑ | 8.35 | 0.55 ↓ | 1.65 ↑ | 62.1 ↓ | 63.1 ↓ | 54.5 | 0.92 ↑ | 37.0 ↓ |
| raw | 9.94 [3.26-11.1] ↑ | 23.6 [21.8-27.8] | 0,0,0,0,0 | 386 | 9.3 ↓ | 10.0 ↓ | 3.4 ↓ | 4.49 ↑ | 9.72 ↑ | - | 19.0 ↑ | 75.3 ↓ | 77.6 ↓ | 77.3 ↑ | 0.99 ↑ | 43.0 |

#### w9_fqe32, x64 (AMD EPYC 9V74 80-Core Processor; fast500_rtt50_fqce_s, 32 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 1.3 [1.19-1.38] | 34.5 [14.7-84.0] | 0,0,0,0,0 | 368 | 32.9 | 77.2 | 3862 | 1.29 | 8.46 | 1.19 | 1.09 | 81.6 | 90.0 | 47.3 | 0.81 | 39.0 |
| one | 1.44 [1.29-1.56] | 80.4 [38.9-321] | 0,0,2,0,1 | 363 | 28.0 ↓ | 44.6 ↓ | 4.2 ↓ | 1.31 | 8.37 | 1.21 | 1.16 | 86.1 | 95.4 | 44.6 | 0.77 | 42.0 |
| paced | 1.65 [1.47-1.69] ↑ | 83.9 [50.1-254] | 0,0,0,3,2 | 375 | 29.4 ↓ | 62.3 ↓ | 2054 ↓ | 3.85 ↑ | 8.45 | 0.55 ↓ | 1.6 ↑ | 60.8 ↓ | 62.6 ↓ | 52.4 ↑ | 0.91 ↑ | 37.0 ↓ |
| one_paced | 1.74 [1.61-1.78] ↑ | 96.6 [48.0-210] | 2,0,0,2,0 | 350 | 24.1 ↓ | 40.0 ↓ | 2.7 ↓ | 3.75 ↑ | 8.27 | 0.55 ↓ | 1.62 ↑ | 60.3 ↓ | 61.6 ↓ | 53.9 ↑ | 0.94 ↑ | 36.0 ↓ |
| one_sockloop | 1.43 [1.23-1.5] | 146 [74.0-374] | 1,2,2,4,0 | 357 | 28.4 ↓ | 43.9 ↓ | 4.8 ↓ | 1.33 | 8.43 | 1.22 | 1.4 | 87.0 | 94.4 | 48.1 | 0.82 | 40.0 |
| one_paced_sockloop | 1.64 [1.42-1.76] ↑ | 56.9 [26.6-163] | 0,0,1,0,0 | 369 | 24.5 ↓ | 42.0 ↓ | 2.1 ↓ | 3.83 ↑ | 8.35 | 0.55 ↓ | 1.43 ↑ | 60.3 ↓ | 62.1 ↓ | 52.8 | 0.92 ↑ | 36.0 ↓ |
| raw | 6.56 [1.24-12.5] | 73.4 [18.8-239] | 0,6,0,10,0 | 379 | 20.6 ↓ | 18.1 ↓ | 7.5 ↓ | 4.55 ↑ | 9.85 ↑ | - | 12.7 ↑ | 74.0 ↓ | 76.2 ↓ | 70.8 ↑ | 0.98 ↑ | 43.0 |

#### w9_fqe16, arm64 (Neoverse-N2; fast500_rtt50_fqce_s, 16 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.99 [0.85-1.02] | 82.4 [61.4-166] | 0,1,0,0,0 | 360 | 33.9 | 61.8 | 2160 | 1.73 | 15.1 | 1.55 | 1.02 | 88.9 | 93.8 | 43.3 | 0.77 | 64.0 |
| one | 1.2 [1.03-1.24] ↑ | 38.8 [19.8-167] | 0,0,1,0,1 | 362 | 28.0 ↓ | 42.3 ↓ | 5.1 ↓ | 1.89 | 15.3 | 1.75 | 0.99 | 91.7 | 97.0 | 43.8 | 0.77 | 64.0 |
| paced | 1.44 [1.37-1.56] ↑ | 73.6 [13.8-75.1] | 0,0,0,0,0 | 363 | 32.6 | 50.5 ↓ | 1344 ↓ | 6.91 ↑ | 15.0 | 0.54 ↓ | 1.19 | 61.1 ↓ | 62.2 ↓ | 48.0 ↑ | 0.86 ↑ | 57.0 |
| one_paced | 1.36 [1.18-1.54] ↑ | 48.7 [38.7-264] | 1,0,0,1,0 | 360 | 24.4 ↓ | 39.6 ↓ | 2.7 ↓ | 6.92 ↑ | 15.0 | 0.54 ↓ | 1.14 | 60.2 ↓ | 61.5 ↓ | 46.9 ↑ | 0.83 ↑ | 60.0 |
| one_sockloop | 1.14 [1-1.28] | 90.7 [19.5-340] | 0,1,1,0,0 | 356 | 27.1 | 41.7 ↓ | 4.9 ↓ | 1.82 | 15.3 | 1.7 | 1.02 | 93.0 | 97.2 | 42.7 | 0.74 | 64.0 |
| one_paced_sockloop | 1.46 [1.38-1.55] ↑ | 22.0 [13.5-65.2] | 0,0,0,0,0 | 360 | 26.9 ↓ | 39.6 ↓ | 2.4 ↓ | 6.95 ↑ | 15.1 | 0.54 ↓ | 1.24 | 58.7 ↓ | 60.4 ↓ | 47.6 ↑ | 0.83 | 63.0 |
| raw | -0.03 [-0.72-1.82] | 16.1 [12.5-88.2] | 0,0,0,0,0 | 404 | 21.6 ↓ | 16.5 ↓ | 6.7 ↓ | 8.45 ↑ | 18.1 ↑ | - | 4.43 ↑ | 70.9 ↓ | 73.7 ↓ | 62.2 ↑ | 0.96 ↑ | 64.0 |

#### w9_fqe16, x64 (Intel(R) Xeon(R) 6975P-C; fast500_rtt50_fqce_s, 16 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.95 [0.94-1.06] | 36.0 [13.1-290] | 0,0,1,0,0 | 358 | 28.6 | 44.4 | 1103 | 1.77 | 15.3 | 1.63 | 1.07 | 90.1 | 95.7 | 45.0 | 0.8 | 64.0 |
| one | 1 [0.93-1.22] | 92.2 [27.3-133] | 0,0,1,0,1 | 355 | 24.3 ↓ | 39.1 ↓ | 4.6 ↓ | 1.84 | 15.2 | 1.75 | 0.9 | 91.7 ↑ | 99.4 | 41.5 | 0.73 | 64.0 |
| paced | 1.43 [1.38-1.68] ↑ | 45.6 [11.5-125] | 0,0,0,0,1 | 363 | 27.4 | 37.6 ↓ | 814 ↓ | 6.9 ↑ | 14.9 | 0.54 ↓ | 1.11 | 59.9 ↓ | 62.7 ↓ | 47.3 | 0.84 | 57.0 |
| one_paced | 1.29 [1.1-1.34] ↑ | 87.5 [11.8-247] | 1,0,0,1,0 | 367 | 23.1 ↓ | 36.5 ↓ | 1.6 ↓ | 6.97 ↑ | 15.1 | 0.54 ↓ | 1.31 | 61.3 ↓ | 62.2 ↓ | 50.8 | 0.86 | 57.0 |
| one_sockloop | 1.18 [1.01-1.33] | 17.6 [13.4-140] | 1,0,0,0,0 | 366 | 25.0 ↓ | 39.6 ↓ | 5.1 ↓ | 1.75 | 15.3 | 1.66 | 1.04 | 90.0 | 99.0 | 46.5 | 0.78 | 64.0 |
| one_paced_sockloop | 1.3 [1.25-1.41] ↑ | 18.5 [13.0-237] | 1,0,1,0,0 | 370 | 22.6 ↓ | 37.0 ↓ | 2.1 ↓ | 7 ↑ | 15.1 | 0.54 ↓ | 1.19 | 60.7 ↓ | 63.0 ↓ | 48.5 | 0.84 | 59.0 |
| raw | 0.67 [0.37-6.28] | 14.2 [13.5-17.6] | 0,0,0,0,0 | 371 | 21.7 ↓ | 14.6 ↓ | 4.1 ↓ | 8.33 ↑ | 17.9 ↑ | - | 6.02 ↑ | 72.6 ↓ | 75.0 ↓ | 63.7 ↑ | 0.97 ↑ | 64.0 |

#### w9_lanmax, arm64 (Neoverse-N2; lanmax_rtt0.5, 1 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.39 [0.37-0.45] | 0.94 [0.89-1] | 0,0,0,0,0 | 3995 | 48.4 | 56.2 | 18.2 | 126 | - | 0.84 | - | - | - | - | - | 6 |
| paced | 0.39 [0.26-0.44] | 0.92 [0.5-1.56] | 0,0,0,0,0 | 4037 | 48.0 | 56.3 | 22.2 | 136 | - | 0.81 | - | - | - | - | - | 6 |
| sockloop | 0.39 [0.38-0.44] | 0.7 [0.68-0.9] | 0,0,0,0,0 | 4061 | 48.0 | 56.6 | 19.3 | 129 | - | 0.84 | - | - | - | - | - | 4 |
| paced_sockloop | 0.41 [0.39-0.43] | 0.83 [0.76-1.06] | 0,0,0,0,0 | 4047 | 48.1 | 56.8 | 21.8 | 130 | - | 0.8 ↓ | - | - | - | - | - | 4 |
| raw | 0.56 [0.44-0.58] | 1.06 [0.82-1.1] | 0,0,0,0,0 | 4158 ↑ | 47.9 | 49.4 ↓ | 7.5 | 31.9 ↓ | 32.0 | - | - | - | - | - | - | 32.0 ↑ |

#### w9_lanmax, x64 (Intel(R) Xeon(R) Platinum 8370C CPU @ 2.80GHz; lanmax_rtt0.5, 1 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.39 [0.29-0.4] | 0.93 [0.58-1.06] | 0,0,0,0,0 | 4908 | 50.6 | 60.1 | 15.2 | 138 | - | 0.73 | - | - | - | - | - | 6 |
| paced | 0.38 [0.34-0.45] | 0.88 [0.74-1.04] | 0,0,0,0,0 | 4908 | 49.7 | 60.3 | 13.6 | 146 | - | 0.68 | - | - | - | - | - | 6 |
| sockloop | 0.27 [0.24-0.34] | 0.59 [0.56-0.89] | 0,0,0,0,0 | 5016 | 50.7 | 60.8 | 15.2 | 121 | - | 0.72 | - | - | - | - | - | 6 |
| paced_sockloop | 0.36 [0.29-0.4] | 0.78 [0.67-0.8] | 0,0,0,0,0 | 4957 | 49.6 | 60.6 | 14.6 | 144 | - | 0.75 | - | - | - | - | - | 5 |
| raw | 0.61 [0.61-0.62] ↑ | 0.98 [0.92-1.07] | 0,0,0,0,0 | 4190 ↓ | 48.8 | 49.3 ↓ | 2.8 ↓ | 31.9 ↓ | 32.0 | - | - | - | - | - | - | 32.0 |

#### w9_net50, arm64 (Neoverse-V3; shaped50_rtt50_s, 1 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.84 [0.81-0.88] | 11.6 [10.6-11.8] | 0,0,0,0,0 | 44.9 | 3 | 1.7 | 1.1 | 3.55 | 37.3 | 3.26 | 1.21 | 53.5 | 99.6 | 55.1 | 0.98 | 87.0 |
| paced | 0.99 [0.91-1.08] ↑ | 10.5 [9.62-11.7] | 0,0,0,0,0 | 44.7 | 2.6 ↓ | 1.4 ↓ | 0.7 ↓ | 17.4 ↑ | 35.8 ↓ | 0.52 ↓ | 1.21 | 29.3 ↓ | 66.4 ↓ | 55.1 | 0.98 | 82.0 |
| sockloop | 0.85 [0.78-0.95] | 10.6 [9.93-11.1] | 0,0,0,0,0 | 44.9 | 3.1 | 1.8 | 1.2 | 3.11 | 37.1 | 2.85 | 1.21 | 54.7 | 95.8 | 55.3 | 0.98 | 90.0 |
| paced_sockloop | 0.94 [0.91-1.04] ↑ | 11.1 [10.2-11.5] | 0,0,0,0,0 | 44.8 | 2.8 | 1.5 | 0.6 | 17.4 ↑ | 36.0 ↓ | 0.52 ↓ | 1.21 | 31.2 ↓ | 66.4 ↓ | 55.1 | 0.98 | 88.0 |
| raw | 4.66 [1.04-7.16] ↑ | 20.6 [17.7-27.9] ↑ | 0,0,0,0,0 | 46.8 ↑ | 1.8 ↓ | 1.3 | 0.5 | 17.9 ↑ | 39.7 ↑ | - | 3.32 ↑ | 48.6 | 76.2 ↓ | 61.3 ↑ | 0.98 | 89.0 |

#### w9_net50, x64 (Intel(R) Xeon(R) 6975P-C; shaped50_rtt50_s, 1 peers)

| case | ev p50 | worst p99 | stalled | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum ms | bw sum x | rx ack gap |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.7 [0.68-0.73] | 10.9 [9.73-12.0] | 0,0,0,0,0 | 44.5 | 3 | 3.1 | 2.2 | 3.38 | 37.1 | 2.96 | 1.21 | 50.2 | 91.2 | 54.6 | 0.98 | 90.0 |
| paced | 0.91 [0.83-0.99] ↑ | 11.0 [10.7-11.3] | 0,0,0,0,0 | 44.4 | 2.7 | 2.6 | 1.3 ↓ | 17.4 ↑ | 35.7 ↓ | 0.52 ↓ | 1.21 | 30.1 ↓ | 65.2 ↓ | 54.4 | 0.98 | 86.0 |
| sockloop | 0.75 [0.65-0.84] | 11.0 [9.61-12.8] | 0,0,0,0,0 | 44.6 | 2.9 | 3.2 | 2.2 | 3.52 | 37.3 | 3.08 | 1.21 | 54.0 | 96.9 | 54.9 | 0.98 | 88.0 |
| paced_sockloop | 0.92 [0.87-0.97] ↑ | 11.1 [10.2-11.2] | 0,0,0,0,0 | 44.5 | 2.8 | 2.5 ↓ | 1.2 ↓ | 17.4 ↑ | 35.8 ↓ | 0.52 ↓ | 1.21 | 30.0 ↓ | 67.1 ↓ | 54.9 | 0.98 ↑ | 86.0 |
| raw | 9.41 [4.43-10.4] ↑ | 57.2 [47.0-74.5] ↑ | 0,0,0,0,0 | 46.7 ↑ | 2.9 | 2 ↓ | 0.5 ↓ | 18.2 ↑ | 40.2 ↑ | - | 11.1 ↑ | 70.7 ↑ | 85.4 | 68.0 ↑ | 0.99 ↑ | 86.0 |

### Verdicts

**(a) Does the fair layout (`one`) remove the stalls and the receivers' run queue?**

- **The run queue: yes, proven.** It falls to 1.2–5.1 ms/s against d3's 488–3,862 ms/s, moved in all 8 many-peer jobs. Plain picoquic's is 2.8–7.5.
  - The receivers are still busier than plain picoquic's: 39–45% of their two cores against 10–18%.
- **The fq_codel stalls: no, proven.** With `one`, links stalled in 2–3 of 5 repeats in every fq_codel job (d3: 0–2 of 5).
  - No case stalled on the FIFO in wave 9.
- **Our FIFO overfill: no, proven.** Against plain picoquic, ranges apart:
  - at 32 peers on the Neoverse-V3: ev p50 67.7 against 46.4 ms, q p50 60.6 against 39.6, q p99 97.1 against 76.0;
  - at 32 peers on the Xeon 6975P: q p99 91.8 against 74.5 ms;
  - at 16 peers on both runners: q p99 101–107 against 71.5–73.5 ms.

**(b) With unstarved receivers, does ours still overfill the FIFO at 32 peers? If so, what in our sender does it?**

**Yes, proven:** see (a). The cause is our sender's bandwidth estimate. Its cwnd and extra_acked likely play no part.

FIFO, medians over the bulk:

| | d3 | one | paced / one_paced | plain picoquic |
|---|---|---|---|---|
| Per-link BBR bandwidth, × fair share | 1.04–1.08 | 1.03–1.07 | 1.01–1.03 | 0.97–1.00 |
| Summed pacing rate, × link | 1.03–1.08 | 1.02–1.06 | 0.99–1.01 | 1.00–1.01 |
| Summed cwnd, ms of link | 120–135 | 120–129 | 116–132 | 135–138 |
| ACK frames at the sender, gap p50 | 1,024–2,048 µs | 1,024 µs | 4,096 µs | 4,096 µs |
| Share of those gaps under 1 ms | 20–38% | 32–50% | 5–7% | 5% |

- **Proven by the paced flip.** Paced progress changes only when the receivers write. It moved the summed bandwidth estimate down in all four FIFO jobs (1.04–1.09 → 1.00–1.02) and the bucket's p99 down in all four (79–89 → 65–73 ms).
- **Likely, the chain in between** (picoquic's rate samples are not logged):
  1. Per-read Progress makes the receivers' packets, and the ACK frames riding in them, leave in bursts after each read. 20–50% of ACK arrivals at the sender are under 1 ms apart, against 5–7% paced or with plain picoquic.
  2. picoquic takes a rate sample per ACK over max(send interval, receive interval) (`frames.c:2894–2905`). The receive interval need only exceed 1 ms (`PICOQUIC_BANDWIDTH_TIME_INTERVAL_MIN`, `picoquic_internal.h:76`). A bunched ACK shortens the receive interval, so the sample approaches the send rate, which in BBR's probe-up phase is above the link.
  3. BBR uses each sample as its delivery rate (`bbr.c:2405–2409`) and keeps the windowed maximum (`BBRUpdateMaxBw`, `bbr.c:1173–1180`).
  4. So the pacing rates sum to 1.02–1.08× the link. The bucket fills until the flight meets the cwnd (`BBRUpdateMaxInflight`, `bbr.c:983–996`: BDP × gain + extra_acked).
- **Not cwnd or extra_acked (likely).** Our summed cwnd is not larger than plain picoquic's: 116–135 against 135–138 ms. extra_acked itself is not logged.
- **At 16 peers the overfill is spikes, not a standing queue.** With `one`, q p50 is 1.7–7.8 ms (plain picoquic's 36–45 ms), but q max reaches 105–110 ms against 74–75.

**(c) Does paced progress close the gap without costing anything on single links?**

- **FIFO, 16 and 32 peers: it closes the gap, proven.**
  - Neither `paced` nor `one_paced` is worse than plain picoquic on any mark in the four FIFO jobs: no range is apart against them.
  - Where ranges are apart, it is better than plain picoquic:
    - worst p99 at 32 peers on the Xeon 6975P: 16.8 (`one_paced`) and 43.3 (`paced`) against 67.8 ms;
    - ev p50 at 16 peers on the Neoverse-N2: 1.91 / 1.83 against 36.6 ms.
  - Against d3, ev p50 moved down at 32 peers on the Neoverse-V3 (69.6 → 44.2 ms) and at 16 peers on the Xeon 8573C (4.71 → 2.18 ms). Goodput moved only up: 389 → 412 Mbit/s, `one_paced` at 32 peers on the Xeon 6975P.
- **fq_codel+ECN:**
  - **Gain:** it cuts the bucket's p99 in all four jobs (82–90 → 60–63 ms, below plain picoquic's 71–75).
  - **Not closed:** the stalls remain (see below), and goodput did not move.
- **Its cost: event p50, where the queue was already near empty** (moved):

  | Row | d3 | paced |
  |---|---|---|
  | 50 Mbit/s × 50 ms, Neoverse-V3 | 0.84 ms | 0.99 ms |
  | 50 Mbit/s × 50 ms, Xeon 6975P | 0.70 ms | 0.91 ms |
  | 16 peers on the FIFO, Neoverse-N2 | 1.44 ms | 1.91 ms |
  | Every fq_codel job | 0.95–1.3 ms | 1.43–1.84 ms |

  - That is +0.15 to +0.55 ms. The cause is not isolated. One candidate is the sender's pacer: the cost grows with the per-link packet time, which is 0.23 ms at 50 Mbit/s and about 1 ms per link at 32 peers.
- **What it saves on single links:**
  - On the 50 Mbit/s link, the bucket's p99 fell from 53.5 to 29.3 ms and from 50.2 to 30.1 ms.
  - Stack CPU per KiB fell 16% / 19% at the sender and 7% / 13% at the receiver.
  - Worst p99 and goodput did not move.
  - On the unshaped LAN (4–5 Gbit/s), nothing moved.
- **Not closed:** the single-link goodput gap at 50 Mbit/s against plain picoquic (44.4–44.9 against 46.7–46.8 Mbit/s). It is there for every candidate.

### The fq_codel stalls

**Where and how often.**
- Only behind fq_codel+ECN.
- Ours stalls in 0–4 of 5 repeats per case: 42 of its 120 repeats.
- **Plain picoquic stalls too.** On the EPYC 9V74 it stalled in 2 of 5 repeats, 6 links at once in one and 10 in the other. In the other three jobs it did not stall. So the wave 9 shorthand "plain picoquic does not stall" was wrong.

**Their shape.**
- **At 32 peers they come in pairs.** In 17 of the 26 stalled repeats, exactly two links stalled, with p99 within 10% of each other: for example 627 / 627, 342 / 341, 210 / 210 and 158 / 158 ms. The median link was at 10–16 ms in those repeats (43–53 ms in two `one_paced` repeats on the EPYC 9V74).
- **At 16 peers every stall is a single link** (16 of 16). The next-worst link is at 11–86 ms.

**Likely, at 32 peers: two links sharing one fq_codel flow bucket.**
- Two links with the same p99 share one queue.
- fq_codel hashes each 5-tuple into 1,024 buckets. With 32 links, at least one bucket is shared in about 38% of repeats; with 16 links, about 11%.
- At 32 peers that predicts about 23 of our 60 repeats, against 26 stalled. It does not explain the lone stalls at 16 peers.

**The comparison with plain picoquic has not been like for like behind fq_codel.**
- Plain picoquic's receiver serves all its peers on one port, and its sender uses one socket. The client connects link k to `port + k % ports` (`rt_picoquic.c:773`), and the bench passes `--ports` = the number of receiver processes, which is 1 since wave 8.
- So all its links are one 5-tuple, one fq_codel bucket, a single CoDel queue. They can never share a bucket with each other in pairs.
- Ours listens on a port per peer, so its links spread over the buckets.
- The fq_codel comparisons in waves 8–9 all have this asymmetry. R5–R7 used 2 receiver processes or one per peer, so 2 or N buckets.

**What wave 10 flipped** (fq_codel+ECN at 16 and 32 peers; results under "Wave 10: what it showed"):

| Case | What it tests |
|---|---|
| `flows 65536` | Shared buckets. At 32 links the chance of a shared bucket falls to 0.8% |
| `raw_pp` | Plain picoquic with a port and a receiver process per peer, so both stacks face the same buckets |
| `one_paced_noecn` | Ours without ECN, so CoDel drops instead of marking. Tests whether the lone stalls come from the response to CE marks |
| Active buckets every 5 ms | Read beside the backlog |

### Wave 10: what it showed

All 16 jobs were green, with no failed runs (run 49867019933, commit `7ce3816`). Every comparison is inside one job.

| Group | arm64 | x64 |
|---|---|---|
| fq_codel+ECN, 32 peers | Neoverse-N2 | Xeon 6973P |
| fq_codel+ECN, 16 peers | Neoverse-N2 | EPYC 9V45 |
| FIFO, 8 peers | Neoverse-N2 | Xeon 6975P |
| fq_codel+ECN, 8 peers | Neoverse-N2 | Xeon 6975P |
| Wi-Fi | Neoverse-N2 | EPYC 9V74 |
| 1 Gbit/s LAN | Neoverse-N2 | EPYC 7763 |
| 200 Mbit/s × 150 ms | Neoverse-N2 | EPYC 7763 |
| 500 Mbit/s × 300 ms | Neoverse-N2 | Xeon 6975P |

**New in wave 10:**

- **`raw_pp`** is plain picoquic with a port and a receiver process per peer, so its links meet fq_codel's buckets as ours do. The active-bucket count confirms it: plain picoquic's links occupy 1 bucket; `raw_pp`'s and ours occupy one per peer.
- **`f64k`** is fq_codel with 65,536 flow buckets instead of 1,024.
- **`noecn`** is ours without ECN, so CoDel drops instead of marking.
- **Absolute one-way delays.** "base" is the baseline before the bulk, and "steady" is during it. The "added" figures used so far (ev p50, worst p99) subtract each stack's own baseline, and plain picoquic's baseline is higher on most links:
  - p99: 16.3 against 8.1–8.2 ms on Wi-Fi, 164 against 157 ms at 500 Mbit/s × 300 ms, and 32–36 against 28 ms with 8–32 peers;
  - p50: 1.3–1.9 ms higher with many peers.

  So the added figures flatter plain picoquic. The absolute ones are what an event actually waits.

**Plain picoquic stalls too.** In one bucket it stalled 6 and 10 links at once on the EPYC 9V74 (wave 9) and 12 links at once on the Neoverse-N2 (16 peers, wave 10). With a port per peer, it had one paired stall on the Xeon 6973P (32 peers).

#### (a) The fq_codel stalls

Stalls in wave 10, as repeats of 10 (both runners):

| Case | Peers | Paired stalls | Lone stalls |
|---|---|---|---|
| ours (`one`, `one_paced`), 1,024 buckets | 32 | 6 of 20, and 1 with two unequal links | 1 of 20 |
| ours (`one_f64k`, `one_paced_f64k`), 65,536 buckets | 32 | 0 of 20 | 3 of 20 |
| ours, ECN, 1,024 buckets | 16 | 0 of 20 | 4 of 20 |
| ours, 65,536 buckets | 16 | 0 of 20 | 1 of 20 |
| ours without ECN (`one_paced_noecn`) | 16 + 32 | 0 of 20, and 1 with two unequal links | 6 of 20 |
| `raw_pp`, 1,024 buckets | 32 | 1 of 10 | 0 of 10 |
| `raw_pp`, all cases | 8–32 | 1 of 50 | 0 of 50 |

- **Does `raw_pp` stall like ours? Paired stalls, yes; lone stalls, no.**
  - With a port per peer, plain picoquic had one paired stall (1 of 10 repeats at 32 peers, 1,024 buckets).
  - It had no lone stall in 50 repeats.
- **Do 65,536 buckets remove the paired stalls? Yes, likely (strong).**
  - Ours: 6 of 20 → 0 of 20 repeats at 32 peers. `raw_pp`: 1 of 10 → 0 of 10.
  - A stall count's 5-run range includes 0 on both sides, so the range rule cannot call it moved. Fisher's exact test on ours gives p ≈ 0.02.
  - So the pairs are two links hashed into one bucket. That is a property of fq_codel's hashing, and it hits plain picoquic too.
- **Does no-ECN remove the lone stalls? No, proven.**
  - Without ECN, lone stalls occurred in 6 of 20 repeats, against 3 of 20 for the same case with ECN.
  - CoDel dropped 75–162 packets per run instead of marking them. Nothing else moved.
- **Is any stall ours alone once the comparison is fair? Yes: the lone stalls.**
  - Ours: 18 of 130 repeats across all our fq_codel cases, including 4 of 40 with 65,536 buckets.
  - `raw_pp`: 0 of 50.
  - With ECN, nothing is lost (lost 0, fq drops 0), so a lone stall is not loss recovery. Its cause is not isolated.
- **Even without any stall, ours' worst link waits longer than `raw_pp`'s behind fq_codel.** Ranges apart, 65,536 buckets, Neoverse-N2:

  | Peers | Measure | `one_f64k` | `raw_pp_f64k` |
  |---|---|---|---|
  | 32 | Worst p99, added | 19.3 ms | 9.3 ms |
  | 32 | Steady p99, absolute | 47.7 ms | 44.8 ms |
  | 16 | Worst p99, added | 36.7 ms | 14.9 ms |
  | 16 | Steady p99, absolute | 64.9 ms | 50.0 ms |

  - Ours' goodput is also lower in both Neoverse-N2 jobs: 356–368 against 373–398 Mbit/s.
  - Ours is better on event p50 in most cells, and with paced progress on the bucket's p99 and max (59–61 against 64–67 ms).
- **The active-bucket count cannot tell a shared bucket from an idle flow.** It read below the peer count in 4 of 5 `one_f64k` repeats at 32 peers, where sharing has a 0.8% chance. So it decides nothing here.

#### (b) 8 peers

**`one_paced` is no worse than plain picoquic and no worse than d3, on the FIFO and behind fq_codel+ECN, on both runners. Proven: no range is apart against it.**

- **FIFO, better than plain picoquic:**
  - worst p99 30.7 against 71.5 and 20.8 against 70.2 ms;
  - absolute steady p99 58.9 against 101 and 48.9 against 99.9 ms;
  - queue p50 2.2 against 38.5 and 2.4 against 36.4 ms.
- **The fair layout alone (`one`) overfills even at 8 peers.**
  - On the Xeon 6975P it is worse than d3: ev p50 43.0 against 1.79 ms, q p99 80.9 against 64.6.
  - Paced progress removes it: `one_paced` against `one`, q p99 62.9 against 80.3 and 62.3 against 80.9 ms (moved on both).
- **fq_codel+ECN:**
  - `one_paced` is better than `raw_pp` on q p99 and q max in both jobs, and on ev p50 on the Neoverse-N2.
  - It is better than d3 on q p99 and q max.
  - Against plain picoquic in one bucket, its added ev p50 is worse on the Xeon 6975P (1.23 against −0.11 ms). The absolute steady p50 is the same (27.7 against 27.8 ms): plain picoquic's baseline is 1.6 ms higher.

#### (c) Wi-Fi

**On absolute one-way delays, ours is not worse than plain picoquic at the worst p99. Proven.**

| Runner | d3 steady p99 | Plain picoquic steady p99 |
|---|---|---|
| Neoverse-N2 | 24.6 ms (23.0–25.1) | 26.8 ms (24.9–28.0), overlapping |
| EPYC 9V74 | 24.2 ms (23.8–25.6) | 27.6 ms (25.8–28.1), ours better, moved |

- Step 4's "worse" came from the metric. Plain picoquic's baseline p99 is 16.3 ms against our 8.1–8.2 (moved on both), so its added p99 is small.
- At the median, ours is far better: steady p50 9.4–11.0 against 20.3–20.6 ms (moved on both).
- **Paced progress is no worse than plain picoquic either:** steady p99 25.6 / 26.4 ms, overlapping with plain picoquic and with d3. The median is +1.0 / +2.2 ms against d3, not moved.
- **Goodput:** every case of ours is 0.5% below plain picoquic (94.0–94.3 against 94.6 Mbit/s, moved on both). See (e).

#### (d) Paced progress on the other single links, and its event p50 cost

| Link | Paced against d3 |
|---|---|
| 1 Gbit/s LAN | Nothing moved |
| 500 Mbit/s × 300 ms | Nothing moved |
| Wi-Fi | Nothing moved |
| 200 Mbit/s × 150 ms | ev p50 7.53 against 5.32 and 8.54 against 5.37 ms (ranges overlap). Bucket p99 76.2 against 59.6 ms on the EPYC 7763 (moved, worse) |

**The cost is real where it moved:**
- 50 Mbit/s, +0.15 / +0.21 ms ev p50 on both runners (wave 9);
- the bucket p99 at 200 Mbit/s × 150 ms on one runner;
- fq_codel at 16 and 32 peers, +0.15 / +0.27 ms ev p50 against `one`, in two of four jobs.

It did not move at 8 peers, on the LAN, at 500 Mbit/s × 300 ms, or on Wi-Fi.

**Cause: likely a coarser ACK clock.**
- At 200 Mbit/s × 150 ms, paced progress halves the ACK frames the sender hears: one per 73.6 → 151 and 74.9 → 112 data packets. The bucket's p50 grows by 1.9 / 2.1 ms.
- With progress per read, the receivers send more packets, and picoquic puts an ACK into some of them. Paced, the sender gets ACKs only on picoquic's own rule, so it sends in larger bursts.
- At 50 Mbit/s the ACK count did not fall (one per 37.3 → 35.8 data packets), so the 0.15–0.21 ms there is not explained. Not isolated.

#### (e) The 50 Mbit/s goodput gap

**Real, not the measurement.**

- **The link sits idle.**
  - The same bytes cross the bucket: 142.0–142.1 MB ours, 141.8 MB plain picoquic.
  - In the middle 80% of the bulk window, the bucket is empty in 11–13% of the 5 ms samples with ours, against 0.9–1.3% with plain picoquic.
- **Our sender keeps less in flight.** It holds 1.09–1.10 BDP at the median, and less than 1 BDP in 4–10% of 10 ms samples. Plain picoquic holds 1.22–1.24 BDP and is never under 1. Both have the same bandwidth estimate (0.97–0.98 of the link) and pacing (0.96–0.97).
- **The same gap, smaller, on every other shaped link:**

  | Link | Ours | Plain picoquic | Gap | Moved |
  |---|---|---|---|---|
  | Wi-Fi | 94.0–94.3 | 94.6 | −0.5% | both runners |
  | 200 Mbit/s × 150 ms | 185 | 186 | −0.5% | EPYC 7763 |
  | 500 Mbit/s × 300 ms | 440–446 | 450–456 | −1% to −2% | for paced |

  On the 1 Gbit/s LAN, ours is equal or better.
- **Likely train mode.**
  - In train mode, a link that has emptied its pacing bucket waits until up to 10 packet times have built up, then sends them together (`pacing.c:80–86`).
  - R1 measured train mode at −3.8% to −4.5% goodput at 50 Mbit/s (`d3_notrain`), the size of this gap.
  - Wave 11 flipped it: train off recovers the goodput and costs event delay and CPU ("The final pick").

**One more small gap, ours alone:** on the 1 Gbit/s LAN, ours adds about 0.2 ms one-way, idle and loaded. Baseline p50 0.47–0.49 against 0.29–0.30 ms, and steady p50 1.22 against 1.00 and 1.76 against 1.58 ms (moved on both runners). It is not flipped.

### Wave 10 tables

The columns are as in the wave 9 tables, plus:
- the absolute one-way delays: median baseline and steady p50, and the largest baseline and steady p99 over the links;
- the fq_codel figures: active buckets, CE marks, drops and lost packets.

↑/↓ marks a range apart from the job's base case: d3, or `one` where d3 did not run.

#### w10_fifo8, arm64 (Neoverse-N2; fast500_rtt50_s, 8 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 1.69 [1.55-1.99] | 20.4 [12.5-26.6] | 0,0,0,0,0 | 26.7 | 28.4 | 28.3 | 48.7 [40.7-54.8] | 406 | 23.0 | 36.2 | 286 | 4.1 | 31.0 | 1.34 | 2.11 | 65.7 | 72.8 | 57.4 | 1.02 | 0 |
| one | 2.13 [1.96-31.2] | 23.6 [14.2-69.0] | 0,0,0,0,0 | 26.5 ↓ | 28.5 | 28.1 ↓ | 51.8 [42.4-97.1] | 409 | 20.5 | 38.6 | 5.3 ↓ | 2.75 ↓ | 31.8 | 2.49 ↑ | 2.28 | 80.3 ↑ | 85.8 ↑ | 58.2 | 1.04 | 0 |
| one_paced | 1.92 [1.73-3.08] | 30.7 [12.2-33.9] | 0,0,0,0,0 | 26.4 ↓ | 28.3 | 28.1 ↓ | 58.9 [40.4-62.0] | 422 | 18.0 ↓ | 37.6 | 3.2 ↓ | 14.4 ↑ | 31.1 | 0.54 ↓ | 2.18 | 62.9 | 69.3 | 57.2 | 1 ↓ | 0 |
| raw | 28.9 [0.96-60.2] | 71.5 [65.2-77.2] ↑ | 0,0,0,0,0 | 28.2 ↑ | 55.2 | 32.3 ↑ | 101 [97.3-109] ↑ | 364 | 16.1 ↓ | 15.2 ↓ | 4.1 ↓ | 16.4 ↑ | 34.4 ↑ | - | 38.5 ↑ | 73.1 | 79.0 | 97.0 ↑ | 1.02 | 0 |

#### w10_fifo8, x64 (Intel(R) Xeon(R) 6975P-C; fast500_rtt50_s, 8 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 1.79 [1.52-2.08] | 12.6 [11.2-28.2] | 0,0,0,0,0 | 26.8 | 28.5 | 28.3 | 41.0 [39.5-56.5] | 402 | 25.1 | 28.5 | 194 | 4.03 | 31.0 | 1.33 | 2.23 | 64.6 | 70.0 | 57.6 | 1.01 | 0 |
| one | 43.0 [2.28-59.5] ↑ | 73.6 [19.1-79.9] | 0,0,0,0,0 | 26.6 | 68.8 ↑ | 28.2 | 102 [47.3-108] | 400 | 22.8 ↓ | 33.1 ↑ | 5.1 ↓ | 2.78 | 31.9 ↑ | 2.39 ↑ | 34.1 ↑ | 80.9 ↑ | 88.9 ↑ | 88.6 ↑ | 1.04 ↑ | 0 |
| one_paced | 2.25 [1.83-5.17] | 20.8 [12.4-27.1] | 0,0,0,0,0 | 26.5 ↓ | 28.6 | 28.1 ↓ | 48.9 [40.5-55.2] | 417 | 23.1 | 32.1 ↑ | 2.7 ↓ | 14.3 ↑ | 31.0 | 0.54 ↓ | 2.42 | 62.3 | 69.6 | 57.9 | 1 | 0 |
| raw | 22.9 [-1.73-42.8] | 70.2 [48.3-72.1] ↑ | 0,0,0,0,0 | 28.1 ↑ | 44.9 | 32.6 ↑ | 99.9 [79.4-104] ↑ | 384 | 22.9 ↓ | 14.0 ↓ | 2.6 ↓ | 16.5 ↑ | 34.8 ↑ | - | 36.4 ↑ | 73.2 ↑ | 74.1 | 93.9 ↑ | 1.01 | 0 |

#### w10_fqe8, arm64 (Neoverse-N2; fast500_rtt50_fqce_s, 8 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | fq buckets p50 | fq buckets max | CE marks | fq drops | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.86 [0.68-1.14] | 16.2 [10.2-197] | 0,0,0,1,1 | 26.7 | 27.6 | 28.3 | 44.4 [38.5-225] | 358 | 22.6 | 42.8 | 714 | 2.71 | 28.9 | 1.77 | 1.07 | 79.4 | 87.5 | 45.9 | 0.81 | 8 | 8 | 49.0 | 0 | 0 |
| one | 1.29 [0.88-1.34] | 13.9 [13.1-21.1] | 0,0,0,0,0 | 26.5 ↓ | 27.7 | 28.1 ↓ | 41.9 [41.2-49.2] | 369 | 19.6 | 38.0 ↓ | 6.2 ↓ | 1.7 ↓ | 29.3 | 1.64 | 1.14 | 73.8 ↓ | 79.2 ↓ | 51.6 | 0.92 | 8 | 8 | 42.0 ↓ | 0 | 0 |
| one_paced | 1.26 [0.94-1.36] | 14.4 [11.6-134] | 0,1,0,0,0 | 26.4 ↓ | 27.7 | 28.1 ↓ | 42.5 [39.7-162] | 366 | 16.5 ↓ | 34.3 ↓ | 3.1 ↓ | 13.2 ↑ | 28.5 | 0.53 ↓ | 1.16 | 59.1 ↓ | 62.4 ↓ | 47.4 | 0.8 | 8 | 8 | 33.0 | 0 | 0 |
| raw | -0.07 [-1.02-1.57] | 14.8 [14.2-27.0] | 0,0,0,0,0 | 28.1 ↑ | 28.0 | 31.9 ↑ | 45.7 [43.6-58.9] | 312 | 15.6 ↓ | 12.8 ↓ | 5 ↓ | 15.6 ↑ | 33.1 ↑ | - | 2.63 ↑ | 67.8 ↓ | 72.1 ↓ | 60.2 ↑ | 0.96 ↑ | 1 ↓ | 1 ↓ | 39.0 | 0 | 0 |
| raw_pp | 1.61 [1.46-1.85] ↑ | 13.5 [9.69-72.6] | 0,0,0,0,0 | 26.1 ↓ | 27.7 | 35.5 ↑ | 48.2 [44.4-107] | 371 ↑ | 20.2 | 30.8 ↓ | 24.4 ↓ | 15.4 ↑ | 32.8 ↑ | - | 1.35 | 65.3 ↓ | 67.1 ↓ | 53.5 ↑ | 0.88 | 8 | 8 | 45.0 | 0 | 0 |

#### w10_fqe8, x64 (Intel(R) Xeon(R) 6975P-C; fast500_rtt50_fqce_s, 8 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | fq buckets p50 | fq buckets max | CE marks | fq drops | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.94 [0.73-1.3] | 14.9 [7.79-109] | 0,0,0,0,2 | 26.8 | 27.7 | 28.3 | 43.2 [36.0-137] | 372 | 22.6 | 32.8 | 463 | 3.06 | 29.4 | 2.06 | 1.21 | 79.0 | 88.4 | 47.0 | 0.8 | 8 | 8 | 48.0 | 0 | 0 |
| one | 1.05 [1.02-1.23] | 15.5 [10.3-33.1] | 0,0,0,0,0 | 26.5 ↓ | 27.6 | 28.2 ↓ | 43.6 [38.5-61.3] | 358 | 21.7 | 31.9 | 7.4 ↓ | 1.56 ↓ | 28.8 | 1.52 ↓ | 1.14 | 74.1 ↓ | 81.4 ↓ | 47.6 | 0.81 | 8 | 8 | 41.0 | 0 | 0 |
| one_paced | 1.23 [1.08-1.37] | 21.3 [12.3-31.4] | 0,0,0,0,0 | 26.5 ↓ | 27.7 | 28.1 ↓ | 49.4 [40.4-59.5] | 366 | 20.0 | 28.4 | 2.2 ↓ | 13.3 ↑ | 28.7 | 0.53 ↓ | 1.31 | 60.2 ↓ | 61.8 ↓ | 50.0 | 0.85 | 8 | 8 | 36.0 | 0 | 0 |
| raw | -0.11 [-1.11-0.59] ↓ | 13.7 [0.24-74.5] | 0,0,0,0,0 | 28.1 ↑ | 27.8 | 32.3 ↑ | 45.3 [29.9-104] | 368 | 20.9 | 12.2 ↓ | 2.5 ↓ | 15.9 ↑ | 33.4 ↑ | - | 2.23 ↑ | 67.7 ↓ | 71.6 ↓ | 58.4 ↑ | 0.95 ↑ | 1 ↓ | 1 ↓ | 37.0 | 0 | 0 |
| raw_pp | 1.64 [0.97-1.9] | 30.7 [22.4-58.6] | 0,0,0,0,0 | 26.1 ↓ | 27.8 | 35.6 ↑ | 65.9 [57.2-92.0] | 385 | 24.1 | 21.7 ↓ | 12.5 ↓ | 15.8 ↑ | 33.5 ↑ | - | 1.59 | 69.7 ↓ | 72.3 ↓ | 56.7 | 0.94 | 8 | 8 | 46.0 | 0 | 0 |

#### w10_fqe32, arm64 (Neoverse-N2; fast500_rtt50_fqce_s, 32 peers; base one; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | fq buckets p50 | fq buckets max | CE marks | fq drops | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| one | 1.68 [1.57-1.79] | 21.1 [20.2-559] | 2,0,2,0,0 | 26.5 | 28.2 | 28.6 | 49.5 [48.6-587] | 358 | 39.8 | 45.2 | 4.6 | 1.34 | 8.32 | 1.22 | 1.11 | 71.7 | 77.5 | 46.8 | 0.89 | 31.0 | 32.0 | 221 | 0 | 0 |
| one_paced | 1.6 [1.43-1.63] | 81.2 [39.6-224] | 2,0,0,0,1 | 26.5 | 28.1 | 28.4 | 110 [67.8-252] | 368 | 38.1 | 43.3 | 3.1 | 3.83 ↑ | 8.31 | 0.55 ↓ | 1.38 | 60.6 | 62.4 | 51.6 | 0.93 | 32.0 | 32.0 | 162 | 0 | 0 |
| one_paced_noecn | 1.54 [1.4-1.55] ↓ | 59.6 [58.2-131] | 0,0,1,0,1 | 26.5 | 28.1 | 28.5 | 88.1 [86.7-159] | 369 | 39.3 | 43.5 | 2.6 | 3.83 ↑ | 8.24 | 0.55 ↓ | 1.28 | 59.7 | 61.2 ↓ | 49.6 | 0.88 | 31.0 | 32.0 | 0 ↓ | 162 ↑ | 161 ↑ |
| one_f64k | 1.73 [1.57-1.84] | 19.3 [18.6-43.3] | 0,0,0,0,0 | 26.6 | 28.4 | 28.5 | 47.7 [46.8-71.9] | 368 | 42.6 | 46.1 ↑ | 5.1 | 1.36 | 8.44 | 1.26 | 1.31 | 72.3 | 78.0 | 47.7 | 0.88 | 31.0 | 32.0 | 217 | 0 | 0 |
| one_paced_f64k | 1.62 [1.54-1.76] | 68.8 [39.7-140] | 0,0,0,0,1 | 26.5 | 28.1 | 28.4 | 97.2 [68.2-169] | 366 | 37.8 | 43.3 | 2.5 | 3.84 ↑ | 8.33 | 0.55 ↓ | 1.38 | 60.8 | 62.3 | 52.4 | 0.95 | 32.0 | 32.0 | 163 | 0 | 0 |
| raw | 9.71 [5.29-11.8] ↑ | 19.9 [17.9-23.9] | 0,0,0,0,0 | 27.9 ↑ | 37.1 ↑ | 32.1 ↑ | 52.0 [47.7-54.2] | 398 ↑ | 25.3 ↓ | 19.9 ↓ | 10.8 ↑ | 4.53 ↑ | 9.79 ↑ | - | 16.2 ↑ | 73.7 | 75.7 | 73.9 ↑ | 0.98 ↑ | 1 ↓ | 1 ↓ | 151 | 0 | 0 |
| raw_pp | 1.96 [1.78-2] | 8.3 [7.24-8.87] ↓ | 0,0,0,0,0 | 26.2 ↓ | 28.2 | 35.9 ↑ | 43.8 [42.7-44.4] ↓ | 394 ↑ | 25.4 ↓ | 46.5 | 243 ↑ | 4.44 ↑ | 9.52 ↑ | - | 1.64 ↑ | 64.4 | 66.9 | 56.7 ↑ | 0.92 | 32.0 ↑ | 33.0 | 160 | 0 | 0 |
| raw_pp_f64k | 1.91 [1.71-1.93] | 9.34 [8.16-10.5] ↓ | 0,0,0,0,0 | 26.3 ↓ | 28.2 | 36.0 ↑ | 44.8 [44.0-45.8] ↓ | 398 ↑ | 27.2 ↓ | 47.1 ↑ | 242 ↑ | 4.49 ↑ | 9.65 ↑ | - | 1.68 ↑ | 64.6 | 66.5 | 57.6 ↑ | 0.94 | 32.0 ↑ | 32.0 | 160 | 0 | 0 |

#### w10_fqe32, x64 (Intel(R) Xeon(R) 6973P-C; fast500_rtt50_fqce_s, 32 peers; base one; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | fq buckets p50 | fq buckets max | CE marks | fq drops | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| one | 1.5 [1.38-1.53] | 98.5 [14.7-365] | 0,2,2,0,0 | 26.4 | 27.9 | 28.2 | 127 [42.9-394] | 363 | 24.9 | 42.4 | 4.7 | 1.29 | 8.47 | 1.19 | 1.26 | 86.2 | 94.4 | 47.5 | 0.8 | 31.0 | 32.0 | 215 | 0 | 0 |
| one_paced | 1.77 [1.72-1.88] ↑ | 33.3 [20.2-211] | 0,0,2,0,2 | 26.4 | 28.1 ↑ | 28.2 | 61.4 [48.4-239] | 376 | 21.3 | 41.3 | 1.7 | 3.84 ↑ | 8.39 | 0.54 ↓ | 1.62 | 59.0 ↓ | 60.5 ↓ | 54.2 ↑ | 0.94 ↑ | 32.0 | 32.0 | 156 ↓ | 0 | 0 |
| one_paced_noecn | 1.69 [1.66-1.73] ↑ | 40.7 [28.8-146] | 2,0,0,0,0 | 26.4 | 28.1 ↑ | 28.3 | 68.9 [57.0-174] | 372 | 21.5 ↓ | 40.8 | 2.1 | 3.82 ↑ | 8.31 | 0.55 ↓ | 1.38 | 58.6 ↓ | 60.9 ↓ | 51.9 | 0.9 | 32.0 | 32.0 | 0 ↓ | 159 ↑ | 159 ↑ |
| one_f64k | 1.49 [1.47-1.66] | 37.5 [12.5-178] | 0,0,0,1,0 | 26.4 | 27.9 | 28.2 | 65.7 [40.6-206] | 365 | 24.3 | 43.3 | 4.6 | 1.28 | 8.38 | 1.2 | 1.16 | 83.6 | 97.1 | 46.6 | 0.8 | 32.0 | 32.0 | 238 | 0 | 0 |
| one_paced_f64k | 1.82 [1.67-1.92] ↑ | 54.4 [16.5-144] | 1,0,0,0,0 | 26.3 ↓ | 28.1 ↑ | 28.2 | 82.5 [44.5-172] | 385 | 22.3 | 42.3 | 1.8 | 3.87 ↑ | 8.45 | 0.54 ↓ | 1.5 | 58.7 ↓ | 61.0 ↓ | 53.4 | 0.93 | 32.0 | 33.0 | 159 ↓ | 0 | 0 |
| raw | 7.77 [-0.17-8.55] | 19.7 [15.8-21.1] | 0,0,0,0,0 | 28.1 ↑ | 35.7 | 32.5 ↑ | 52.2 [48.2-53.0] | 393 | 17.2 ↓ | 13.9 ↓ | 7.1 | 4.46 ↑ | 9.68 ↑ | - | 13.2 ↑ | 73.9 ↓ | 76.5 ↓ | 70.7 ↑ | 0.98 ↑ | 1 ↓ | 1 ↓ | 137 ↓ | 0 | 0 |
| raw_pp | 1.83 [1.79-1.98] ↑ | 9.47 [8.2-200] | 2,0,0,0,0 | 26.3 ↓ | 28.1 ↑ | 35.8 ↑ | 45.0 [43.5-235] | 384 | 18.1 ↓ | 30.6 ↓ | 95.1 | 4.4 ↑ | 9.47 ↑ | - | 1.52 | 64.7 ↓ | 66.1 ↓ | 55.8 ↑ | 0.9 | 32.0 | 32.0 | 161 ↓ | 0 | 0 |
| raw_pp_f64k | 1.82 [1.64-1.94] ↑ | 9.81 [8.73-14.3] ↓ | 0,0,0,0,0 | 26.3 ↓ | 28.1 | 36.0 ↑ | 45.4 [44.1-49.6] | 389 | 18.2 ↓ | 30.6 ↓ | 113 | 4.41 ↑ | 9.51 ↑ | - | 1.54 | 65.1 ↓ | 67.3 ↓ | 56.7 | 0.92 | 32.0 | 32.0 | 162 ↓ | 0 | 0 |

#### w10_fqe16, arm64 (Neoverse-N2; fast500_rtt50_fqce_s, 16 peers; base one; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | fq buckets p50 | fq buckets max | CE marks | fq drops | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| one | 1.24 [1.1-1.3] | 70.0 [28.0-85.0] | 0,0,0,0,0 | 26.4 | 27.7 | 28.2 | 98.3 [56.2-113] | 360 | 28.4 | 42.2 | 4.7 | 1.8 | 15.4 | 1.68 | 0.99 | 90.6 | 96.2 | 48.8 | 0.91 | 16.0 | 16.0 | 115 | 0 | 0 |
| one_paced | 1.39 [1.31-1.46] ↑ | 53.1 [36.5-197] | 0,0,1,0,1 | 26.3 | 27.7 | 28.2 | 81.3 [64.8-225] | 362 | 25.3 | 40.3 ↓ | 2.4 | 6.93 ↑ | 15.0 | 0.54 ↓ | 1.26 | 60.9 ↓ | 63.1 ↓ | 49.7 | 0.88 | 16.0 | 16.0 | 76.0 | 0 | 0 |
| one_paced_noecn | 1.29 [1.23-1.53] | 121 [15.0-234] | 0,0,1,1,1 | 26.4 | 27.7 | 28.2 | 149 [43.1-262] | 357 | 26.2 ↓ | 39.4 ↓ | 1.8 ↓ | 6.89 ↑ | 14.9 | 0.54 ↓ | 1.11 | 59.0 ↓ | 60.4 ↓ | 46.4 | 0.82 | 16.0 | 16.0 | 0 ↓ | 75.0 ↑ | 74.0 ↑ |
| one_f64k | 1.2 [1.09-1.33] | 36.7 [24.4-82.9] | 0,0,0,0,0 | 26.4 | 27.7 | 28.2 | 64.9 [52.6-111] | 358 | 28.2 | 42.1 | 5.4 | 1.85 | 15.3 | 1.72 | 0.97 | 89.8 | 96.9 | 44.7 | 0.79 | 16.0 | 16.0 | 114 | 0 | 0 |
| one_paced_f64k | 1.44 [1.34-1.53] ↑ | 29.1 [13.1-76.0] | 0,0,0,0,0 | 26.3 ↓ | 27.7 | 28.2 | 57.2 [41.1-104] | 356 | 25.8 | 38.9 ↓ | 2.3 ↓ | 6.93 ↑ | 15.0 ↓ | 0.54 ↓ | 1.14 ↑ | 59.5 ↓ | 61.2 ↓ | 49.2 | 0.88 | 16.0 | 16.0 | 78.0 ↓ | 0 | 0 |
| raw | 0.09 [-0.5-2.29] | 16.7 [15.0-108] | 0,0,0,12,0 | 28.2 ↑ | 28.2 ↑ | 32.9 ↑ | 46.5 [45.5-141] | 381 | 20.8 ↓ | 14.8 ↓ | 7.1 | 8.25 ↑ | 17.6 ↑ | - | 4.93 ↑ | 71.7 ↓ | 75.2 | 62.8 ↑ | 0.96 ↑ | 1 ↓ | 1 ↓ | 68.0 | 0 | 0 |
| raw_pp | 1.83 [1.74-1.93] ↑ | 10.1 [8.93-23.2] ↓ | 0,0,0,0,0 | 26.1 ↓ | 27.9 ↑ | 35.6 ↑ | 44.8 [44.1-57.7] | 383 ↑ | 22.3 | 39.4 ↓ | 94.4 ↑ | 8.18 ↑ | 17.4 ↑ | - | 1.52 ↑ | 65.4 ↓ | 66.8 ↓ | 55.4 ↑ | 0.9 | 16.0 | 16.0 | 80.0 ↓ | 0 | 0 |
| raw_pp_f64k | 1.84 [1.55-1.86] ↑ | 14.9 [7.71-17.0] ↓ | 0,0,0,0,0 | 26.1 ↓ | 27.9 ↑ | 35.5 ↑ | 50.0 [42.6-52.4] ↓ | 373 ↑ | 23.4 | 38.7 ↓ | 91.1 ↑ | 8.24 ↑ | 17.6 ↑ | - | 1.47 ↑ | 65.7 ↓ | 67.9 ↓ | 55.8 ↑ | 0.92 | 16.0 | 16.0 | 84.0 ↓ | 0 | 0 |

#### w10_fqe16, x64 (AMD EPYC 9V45 96-Core Processor; fast500_rtt50_fqce_s, 16 peers; base one; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | fq buckets p50 | fq buckets max | CE marks | fq drops | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| one | 1.23 [1.18-1.41] | 34.7 [17.2-141] | 0,1,1,0,0 | 26.4 | 27.6 | 28.1 | 62.8 [45.3-169] | 357 | 20.4 | 39.7 | 4.8 | 1.87 | 15.2 | 1.77 | 1.02 | 87.8 | 98.2 | 45.8 | 0.78 | 16.0 | 16.0 | 116 | 0 | 0 |
| one_paced | 1.36 [1.24-1.75] | 47.9 [24.6-84.5] | 0,0,0,0,0 | 26.4 | 27.8 | 28.1 | 76.0 [52.7-113] | 338 | 17.3 ↓ | 34.5 ↓ | 2.4 ↓ | 6.73 ↑ | 14.8 | 0.54 ↓ | 1.33 | 59.7 ↓ | 62.7 ↓ | 47.9 | 0.84 | 15.0 | 15.0 | 79.0 | 0 | 0 |
| one_paced_noecn | 1.34 [1.27-1.44] | 67.3 [29.4-264] | 0,0,0,0,1 | 26.3 ↓ | 27.6 | 28.1 ↓ | 95.4 [57.3-292] | 330 | 20.5 | 34.1 ↓ | 1.9 ↓ | 6.68 ↑ | 14.4 ↓ | 0.54 ↓ | 1.16 | 63.7 ↓ | 67.9 ↓ | 44.9 | 0.78 | 15.0 | 16.0 | 0 ↓ | 76.0 ↑ | 76.0 ↑ |
| one_f64k | 1.27 [1.02-1.4] | 17.8 [13.0-56.5] | 0,0,0,0,0 | 26.4 | 27.6 | 28.1 | 45.8 [41.1-84.6] | 361 | 20.7 | 39.4 | 6.7 | 1.71 | 15.3 | 1.62 | 1.11 | 90.7 | 100 | 46.1 | 0.8 | 16.0 | 16.0 | 113 | 0 | 0 |
| one_paced_f64k | 1.38 [1.25-1.44] | 37.0 [14.8-125] | 0,0,0,0,1 | 26.2 ↓ | 27.6 | 28.1 | 65.1 [42.9-153] | 352 | 18.0 | 36.7 ↓ | 2.9 | 6.79 ↑ | 14.8 | 0.54 ↓ | 1.09 | 58.8 ↓ | 60.9 ↓ | 47.0 | 0.82 | 16.0 | 16.0 | 80.0 ↓ | 0 | 0 |
| raw | 2.69 [-0.8-11.4] | 26.3 [6.61-40.5] | 0,0,0,0,0 | 28.3 ↑ | 30.6 | 32.5 ↑ | 59.4 [36.3-69.8] | 376 | 17.2 ↓ | 13.2 ↓ | 4.9 | 8.46 ↑ | 18.1 ↑ | - | 7.37 ↑ | 70.2 ↓ | 72.6 ↓ | 65.0 ↑ | 0.97 ↑ | 1 ↓ | 1 ↓ | 90.0 | 0 | 0 |
| raw_pp | 1.61 [1.28-1.77] | 20.3 [6.33-82.9] | 0,0,0,0,0 | 26.1 | 27.8 | 35.5 ↑ | 55.6 [42.1-118] | 374 | 16.6 | 21.5 ↓ | 29.8 ↑ | 8.1 ↑ | 17.4 ↑ | - | 1.47 | 67.2 ↓ | 69.7 ↓ | 54.8 ↑ | 0.91 | 16.0 | 16.0 | 101 | 0 | 0 |
| raw_pp_f64k | 1.6 [1.47-1.73] ↑ | 10.6 [6.46-26.6] | 0,0,0,0,0 | 26.1 ↓ | 27.7 | 35.3 ↑ | 45.9 [41.8-62.0] | 379 | 17.5 ↓ | 21.9 ↓ | 39.9 ↑ | 7.92 ↑ | 16.9 ↑ | - | 1.33 | 66.3 ↓ | 68.2 ↓ | 52.9 | 0.87 | 16.0 | 16.0 | 135 | 0 | 0 |

#### w10_wifi, arm64 (Neoverse-N2; wifi100_rtt10_s, 1 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 4.54 [1.91-5.43] | 16.4 [14.8-16.9] | 0,0,0,0,0 | 6.54 | 11.0 | 8.19 | 24.6 [23.0-25.1] | 94.1 | 6.3 | 6.7 | 3.3 | 2.35 | 22.8 | 1.14 | 3.88 | 18.6 | 22.9 | 17.3 | 1.03 | 0 |
| paced | 3.7 [2.08-4.43] | 17.4 [16.5-19.1] | 0,0,0,0,0 | 6.51 | 10.1 | 8.16 | 25.6 [24.7-27.2] | 94.1 | 5.8 | 5.4 ↓ | 2.4 ↓ | 13.7 ↑ | 22.2 | 0.41 ↓ | 3.63 | 20.0 | 22.5 | 16.8 | 1.03 | 0 |
| sockloop | 4.25 [2.84-5.96] | 16.6 [16.4-18.4] | 0,0,0,0,0 | 6.45 | 10.6 | 8.13 | 24.8 [24.5-26.5] | 94.0 | 6.4 | 7.1 | 3.4 | 2.35 | 24.0 | 1.14 | 4 | 18.6 | 23.1 | 17.4 | 1.03 | 0 |
| paced_sockloop | 3.93 [2.73-4.55] | 18.1 [16.2-18.4] | 0,0,0,0,0 | 6.52 | 10.4 | 8.19 | 26.2 [24.4-26.6] | 94.3 | 5.9 | 5.6 ↓ | 2.5 | 14.1 ↑ | 23.1 | 0.41 ↓ | 3.88 | 20.4 | 24.1 | 17.0 | 1.03 | 0 |
| raw | 13.0 [11.0-13.5] ↑ | 10.5 [8.63-11.7] ↓ | 0,0,0,0,0 | 7.57 ↑ | 20.6 ↑ | 16.3 ↑ | 26.8 [24.9-28.0] | 94.6 ↑ | 6.7 | 4.9 ↓ | 1.3 ↓ | 17.1 ↑ | 22.6 | - | 14.9 ↑ | 21.5 ↑ | 24.8 | 27.6 ↑ | 1.01 ↓ | 0 |

#### w10_wifi, x64 (AMD EPYC 9V74 80-Core Processor; wifi100_rtt10_s, 1 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 2.94 [2.29-4.94] | 16.1 [15.7-17.5] | 0,0,0,0,0 | 6.44 | 9.38 | 8.11 | 24.2 [23.8-25.6] | 94.0 | 5 | 8.9 | 3.8 | 2.44 | 23.0 | 1.12 | 3.27 | 18.5 | 21.7 | 16.8 | 1.03 | 0 |
| paced | 3.17 [2.02-4.78] | 18.3 [16.8-19.3] | 0,0,0,0,0 | 6.44 | 9.61 | 8.15 | 26.4 [24.9-27.5] | 94.1 | 4.7 ↓ | 9 | 3 ↓ | 14.0 ↑ | 23.1 | 0.42 ↓ | 3.51 | 20.4 | 23.6 | 16.8 | 1.03 | 0 |
| sockloop | 2.62 [2.21-5.73] | 15.5 [14.5-17.8] | 0,0,0,0,0 | 6.42 | 9.02 | 8.13 | 23.5 [22.7-25.9] | 94.1 | 5 | 9 | 4 | 2.49 | 22.7 | 1.14 | 3.03 | 17.8 | 20.5 | 16.6 | 1.02 | 0 |
| paced_sockloop | 3.48 [2.26-6.18] | 18.3 [17.1-19.2] | 0,0,0,0,0 | 6.41 | 9.88 | 8.13 | 26.5 [25.2-27.4] | 94.1 | 4.8 | 8.6 | 3.1 ↓ | 13.9 ↑ | 23.1 | 0.41 ↓ | 3.15 | 20.5 | 23.5 ↑ | 16.6 | 1.03 | 0 |
| raw | 12.9 [11.8-15.5] ↑ | 11.3 [9.42-11.8] ↓ | 0,0,0,0,0 | 7.55 ↑ | 20.3 ↑ | 16.3 ↑ | 27.6 [25.8-28.1] ↑ | 94.6 ↑ | 5.7 ↑ | 4.1 ↓ | 1.4 ↓ | 17.1 ↑ | 22.5 | - | 14.6 ↑ | 21.7 ↑ | 25.2 ↑ | 27.5 ↑ | 1.01 ↓ | 0 |

#### w10_lan1g, arm64 (Neoverse-N2; lan1g_rtt0.5_s, 1 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 0.75 [0.73-0.85] | 1.03 [0.9-1.18] | 0,0,0,0,0 | 0.47 | 1.22 | 0.6 | 1.63 [1.49-1.78] | 930 | 35.2 | 37.6 | 22.7 | 11.4 | 31.7 | 0.69 | 0.74 | 1.19 | 2.39 | 1.58 | 0.98 | 0 |
| paced | 0.73 [0.72-0.75] | 1.05 [0.92-1.2] | 0,0,0,0,0 | 0.47 | 1.2 | 0.6 | 1.65 [1.53-1.79] | 930 | 34.5 | 36.5 | 24.4 ↑ | 15.3 ↑ | 31.5 ↓ | 0.53 ↓ | 0.72 | 1.27 | 2.25 | 1.58 | 0.98 | 0 |
| raw | 0.69 [0.65-0.75] | 1.1 [0.89-1.15] | 0,0,0,0,0 | 0.29 ↓ | 1 ↓ | 0.34 ↓ | 1.42 [1.27-1.49] | 931 | 38.0 | 30.1 ↓ | 15.3 ↓ | 30.0 ↑ | 31.9 ↑ | - | 0.69 | 1.52 | 2.53 | 1.31 ↓ | 0.98 ↓ | 0 |

#### w10_lan1g, x64 (AMD EPYC 7763 64-Core Processor; lan1g_rtt0.5_s, 1 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 1.3 [1.21-1.38] | 1.84 [1.64-2.01] | 0,0,0,0,0 | 0.49 | 1.76 | 0.59 | 2.43 [2.25-2.59] | 936 | 50.8 | 40.9 | 37.1 | 13.2 | 32.5 | 0.66 | 0.78 | 1.82 | 2.19 | 1.57 | 1.06 | 0 |
| paced | 1.25 [1-1.33] | 1.83 [1.75-2.3] | 0,0,0,0,0 | 0.49 | 1.75 | 0.59 | 2.43 [2.33-2.89] | 936 | 50.6 | 40.4 | 30.2 | 17.2 ↑ | 32.4 | 0.5 ↓ | 0.76 | 1.78 | 2.19 | 1.62 | 1.05 | 0 |
| raw | 1.28 [1.21-1.32] | 2.38 [2.18-2.45] ↑ | 0,0,0,0,0 | 0.3 ↓ | 1.58 ↓ | 0.32 ↓ | 2.7 [2.5-2.78] | 930 ↓ | 47.4 ↓ | 34.4 ↓ | 18.7 ↓ | 30.2 ↑ | 32.1 ↓ | - | 1 ↑ | 2.11 ↑ | 2.69 ↑ | 1.8 ↑ | 1.02 ↓ | 36.0 |

#### w10_f200, arm64 (Neoverse-N2; fast200_rtt150_s, 1 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 5.32 [5.07-8.36] | 37.8 [36.8-61.7] | 0,0,0,0,0 | 77.5 | 82.7 | 82.3 | 120 [119-144] | 185 | 9.5 | 10.7 | 2.8 | 21.5 | 73.6 | 5.2 | 5.27 | 56.0 | 239 | 158 | 0.98 | 824 |
| paced | 7.53 [5.98-10.1] | 49.6 [41.9-53.4] | 0,0,0,0,0 | 77.5 | 85.0 | 82.3 | 132 [124-136] | 186 | 9.1 | 10.1 | 2.3 | 75.3 ↑ | 151 | 0.5 ↓ | 7.15 | 67.1 | 239 | 163 | 0.98 | 747 |
| raw | 11.8 [10.5-15.6] ↑ | 62.3 [50.7-105] | 0,0,1,0,0 | 78.0 ↑ | 89.7 ↑ | 90.0 ↑ | 152 [141-195] | 186 | 9.8 | 7.4 ↓ | 1.7 | 65.8 ↑ | 118 | - | 11.4 ↑ | 88.3 | 240 | 167 ↑ | 0.99 ↑ | 1060 |

#### w10_f200, x64 (AMD EPYC 7763 64-Core Processor; fast200_rtt150_s, 1 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 5.37 [5.12-10.3] | 38.5 [36.5-55.9] | 0,0,0,0,0 | 77.4 | 82.7 | 82.0 | 120 [119-138] | 185 | 10.9 | 11.1 | 4.8 | 21.6 | 74.9 | 4.86 | 5.45 | 59.6 | 240 | 158 | 0.98 | 822 |
| paced | 8.54 [8.04-10.9] | 55.0 [51.8-63.1] | 0,0,0,0,0 | 77.6 | 86.2 | 82.2 | 137 [134-145] | 185 | 10.6 | 10.5 ↓ | 4.3 | 65.1 ↑ | 112 | 0.43 ↓ | 7.51 | 76.2 ↑ | 240 | 163 | 0.98 | 763 |
| raw | 13.8 [10.4-16.9] ↑ | 59.3 [53.9-60.8] | 0,0,0,0,0 | 78.0 ↑ | 91.8 ↑ | 90.0 ↑ | 149 [144-151] ↑ | 186 ↑ | 13.8 ↑ | 9.9 ↓ | 2.6 | 56.1 ↑ | 95.5 | - | 13.2 ↑ | 78.0 ↑ | 239 | 168 ↑ | 0.99 | 1000 |

#### w10_n500, arm64 (Neoverse-N2; net500_rtt300_s, 1 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 3.87 [3.69-3.98] | 67.4 [66.7-68.6] | 0,0,0,0,0 | 153 | 156 | 157 | 225 [224-226] | 443 | 19.8 | 22.9 | 5.7 | 52.4 | 90.2 | 4.85 | 4.05 | 174 | 240 | 297 | 0.97 | 10660 |
| paced | 3.93 [3.91-4.13] | 67.3 [66.3-67.9] | 0,0,0,0,0 | 152 | 156 | 157 | 225 [224-225] | 440 | 20.6 | 22.4 | 5.5 | 63.6 ↑ | 75.6 ↓ | 0.18 ↓ | 4 | 167 | 240 | 297 | 0.97 | 10777 |
| raw | 3.52 [3.18-3.68] ↓ | 63.8 [62.9-65.0] ↓ | 0,0,0,0,0 | 153 ↑ | 156 | 164 ↑ | 228 [227-229] ↑ | 450 | 20.1 | 16.9 ↓ | 3.4 ↓ | 72.2 ↑ | 89.1 | - | 4.27 ↑ | 180 | 240 | 302 ↑ | 0.97 ↑ | 4024 |

#### w10_n500, x64 (Intel(R) Xeon(R) 6975P-C; net500_rtt300_s, 1 peers; base d3; failed runs 0)

| case | ev p50 | worst p99 | stalled | base p50 | steady p50 | base p99 max | steady p99 max | goodput | tx busy% | rx busy% | rx runq ms/s | data/rx pkt | data/ACK heard | ctl/rx pkt | q p50 | q p99 | q max | flight sum | bw sum x | lost |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| d3 | 3.9 [3.69-4.14] | 67.5 [66.9-68.0] | 0,0,0,0,0 | 152 | 156 | 157 | 225 [224-225] | 442 | 22.2 | 17.0 | 2.7 | 53.5 | 94.4 | 5.44 | 3.92 | 164 | 240 | 297 | 0.97 | 10654 |
| paced | 3.93 [3.66-4] | 67.2 [66.6-67.6] | 0,0,0,0,0 | 152 | 156 | 157 | 224 [224-225] | 446 | 22.5 | 16.7 | 2.7 | 65.0 ↑ | 71.9 ↓ | 0.18 ↓ | 4 | 163 | 240 | 297 | 0.97 | 10140 |
| raw | 3.44 [3.13-3.61] ↓ | 63.7 [62.9-64.0] ↓ | 0,0,0,0,0 | 153 ↑ | 156 | 164 ↑ | 228 [227-229] ↑ | 456 | 26.0 ↑ | 14.9 ↓ | 1.8 ↓ | 72.6 ↑ | 89.6 | - | 4.36 ↑ | 183 | 240 | 303 ↑ | 0.97 ↑ | 4448 |

### The candidate, after wave 10

**Paced progress**: the receiver writes progress at most once per min(rtt/4, 10 ms).
- Source: picoquic's own ACK delay rule (`frames.c:3065–3082`).
- On this branch: `receive.cpp` `send_control` and `progress_due_us`, with a loop timer in `loop.cpp`.
- The bench pairs it with the fair receiver layout (`one_paced`). The layout is a bench change, not a stack change.

**Where it now meets the bar** (no worse than plain picoquic and no worse than d3):
- the FIFO at 8, 16 and 32 peers;
- fq_codel+ECN at 8 peers;
- Wi-Fi on absolute delays;
- the 1 Gbit/s LAN and 500 Mbit/s × 300 ms against d3.

**Where it does not, yet.**

Against plain picoquic, measured fairly:
1. **fq_codel+ECN at 16 and 32 peers.**
   - Ours' worst link waits longer than `raw_pp`'s, even with 65,536 buckets and no stall.
   - Ours has lone stalls (18 of 130 repeats; `raw_pp` 0 of 50).
   - Goodput is lower on the Neoverse-N2 (356–368 against 373–398 Mbit/s).
2. **Goodput on every shaped single link:** −0.5% to −5%. Today's stack has it too, so it is not caused by paced progress.
3. **The 1 Gbit/s LAN:** about +0.2 ms one-way, idle and loaded. Today's stack has it too.

Against d3:

4. **Event p50 +0.15 to +0.27 ms** where the queue was near empty: 50 Mbit/s, and two of four fq_codel jobs.
5. **Bucket p99 +17 ms** at 200 Mbit/s × 150 ms on one runner.

**The next flip: packet trains off, with paced progress** (wave 11, run 49981541419, commit `ba9033e`). The data points to train mode for gaps 1, 2 and 5:
- **How it works:** a link in train mode waits up to 10 packet times and sends them together (`pacing.c:80–86`).
  - At 32 peers behind fq_codel, a link's share is about 15 Mbit/s, so that wait and burst are about 8 ms on the link's own events.
  - On a shaped link it leaves the gaps measured in (e).
- **Already measured:** R1 put train mode at −3.8% to −4.5% goodput at 50 Mbit/s.
- **Not yet measured:** R1 and R7 tested trains off with progress per read and on the unsplit bench. Paced progress and the split bench have not been tried with trains off.

**Wave 11 groups:**

| Groups | Cases |
|---|---|
| fq_codel+ECN at 16 and 32 peers, 65,536 buckets | `one_paced`, `one_paced_notrain`, `raw_pp` |
| FIFO at 8 and 32 peers | d3, `one_paced`, `one_paced_notrain`, plain picoquic |
| 50 Mbit/s, Wi-Fi, 200 Mbit/s × 150 ms, 500 Mbit/s × 300 ms, the 1 Gbit/s LAN | d3, `paced`, `paced_notrain`, plain picoquic |

Gap 3 is not in this flip. Gap 4 may be the ACK clock and is not isolated.

### What this changes in earlier sections

- **Earlier many-peer FIFO results ran on the unsplit bench, with a receiver thread per peer** (R3, R4 and R7). Step 4 shows the unsplit bench raises our 32-peer queue (moved on both runners) and leaves plain picoquic's unchanged. So these are likely partly the bench's (none re-measured on the split bench):
  - the in-flight cap's gain at 32 peers (answer item 1);
  - turning train mode or GSO off with 32 peers (items 7 and 10).
- **Behind fq_codel, waves 8–9 compared ours with plain picoquic in a single bucket.** Wave 10 adds the fair comparison (`raw_pp`).
- **"Added" event delays favour plain picoquic wherever its baseline is higher.** That is Wi-Fi, 500 Mbit/s × 300 ms and every many-peer row. Step 4's Wi-Fi and 500 Mbit/s × 300 ms "worse" results do not hold on absolute delays:
  - 500 Mbit/s × 300 ms: steady p50 156 against 156 ms, steady p99 225 against 228 ms, ours better.
- **Per-read progress is a code behaviour, not a setting.** So the inventory counts stay as they are: 165 rows, eleven distinct limiting settings. By the flip rule it limits with many peers: paced progress moved the summed bandwidth estimate and the bucket's p99 down in every many-peer job. Counted as a behaviour, it would be the twelfth limit, and a trade-off (see its cost above).

### Not measured in round 8, and why

- **picoquic's per-ACK rate samples and extra_acked:** not logged. The chain from bunched ACKs to the estimate is inferred, so it is "likely".
- **A real receiver:** an iPad runs one stack on its own CPU. The bench's `one` layout runs 8–32 stacks on one thread over two cores (34–45% busy), so its receivers are still slower than real ones.
- **Not isolated:**
  - the cause of the lone fq_codel stalls;
  - paced progress's event p50 cost at 50 Mbit/s;
  - the LAN's +0.2 ms.
- **Answered by wave 11 and the side run** ("The final pick"): train mode makes the shaped-link goodput gap, not the fq_codel tail; turning it off costs event delay and CPU.
- **The product receiver layout behind fq_codel+ECN:** one receiver stack holding every connection, at 16 and 32 peers, against `raw_pp`. This is the measurement that would settle the cause of the fq_codel worst-link tail and the lone stalls. The bench ran only `one` (32 separate receiver stacks on one thread), a thread per peer, and `raw_pp` (32 receiver processes).

## Full impact of proposed changes

Wave 6 (R6) measures every impact of four proposed changes before any decision.

- **One change at a time** against the current setup, D3 (rapid start off, cap off).
- **5 rotating rounds per row**, on both runners.
- **Link types:** every one in the audit's range:
  - LAN at 1 Gbit/s and unshaped;
  - Wi-Fi 100 Mbit/s × 10 ms, clean and at 1% loss;
  - internet links at 50 Mbit/s × 50 ms, 200 Mbit/s × 150 ms and 500 Mbit/s × 300 ms, each clean and at 1% loss;
  - 8 and 32 peers at 500 Mbit/s × 50 ms;
  - LAN and Wi-Fi at 3% random loss.
- **The changes:**
  - **B1:** PMTUD `required` against `basic` (`--pmtud 1`).
  - **B2:** `max_ack_delay` 1 ms against 10 ms (`--max-ack-delay-us 1000`).
  - **B3:** BBR's send-quantum cap 256 KiB against 64 KiB. This is a second build with the bbr.c constant patched on this branch only (`build-q256k`); its diff is checked non-empty in every job.
  - **B4:** ECN on (`--ecn on`) against off, on the single-link rows behind fq_codel with ECN marking (`<path>_fqe`). The switch worked in the smoke run and in R5.

**Reading the tables:**

- Each cell is "x64 D3→change / arm64 D3→change", medians of 5.
- ↑/↓ marks a move on that runner by the flip rule: the 5-run ranges do not overlap. A **bold** cell moved the same way on both runners.
- **ev p50 / ev p99** are added event delay in the steady window, against that link's own baseline.
  - For the hub rows they are the median link's p50 and the worst link's p99.
  - **ev p99 absolute** is the p99 without subtracting the baseline. It matters on the 3% rows, where a change can move the baseline itself.
- **first-burst p99** is the added p99 while the first record is in flight; on the hub rows, the worst link's.
- **lone lost ev p99** is the baseline p99 on the 3% loss rows, where it falls among lost events. These rows run a 30 s events-only baseline (`tl_` rows).
- **Mbit/s** is goodput; **CPU** is the stack thread's µs per KiB.
- **packets sent** counts the sender's packets; **ACK packets** counts the receiver's.
- **lost** and **spurious** are picoquic's counts at the sender. Its loss count can exceed the bucket's drops (12,263 against 525 at 500 Mbit/s × 300 ms); that gap was not examined.
- **drops** are the bucket's plus the UDP receive-buffer drops. Behind fq_codel, the bucket's count already includes CoDel's.
- **CE marks** are fq_codel's.
- **B4 skips the unshaped LAN** (no bottleneck to mark) and the 3% rows.
- **The 8- and 32-peer rows** are the FIFO bucket of R3–R5; B4's 32-peer case is in "Many peers: cause", Q3.

### B1. PMTUD `required` against `basic`

Delay:

| Link | ev p50 ms | ev p99 ms | ev p99 absolute ms | first-burst p99 ms | lone lost ev p99 ms |
|---|---|---|---|---|---|
| LAN 1 Gbit/s | 0.99→1.01 / 1.10→1.19 | 1.52→1.44 / 1.34→1.57 | 2.32→2.25 / 1.97→2.19 | 1.84→1.69 / 1.65→1.65 | – |
| LAN unshaped | 0.34→0.24 / 0.51→0.49 | 1.10→0.82 / 1.18→1.35 | 1.70→1.41 / 1.86→1.98 | 1.26→1.06 / 1.35→1.29 | – |
| Wi-Fi 100 Mbit/s × 10 ms | 2.39→2.71 / 2.76→3.07 | 16.0→15.7 / 15.4→16.5 | 24.2→24.0 / 23.6→24.7 | 16.1→15.8 / 16.5→16.4 | – |
| Wi-Fi, 1% loss | 0.45→0.49 / 0.53→0.55 | -5.16→-6.39 / -11.3→-10.6 | 19.4→18.4 / 15.8→14.8 | -4.52→-4.81 / -10.5→-11.6 | – |
| 50 Mbit/s × 50 ms | 0.85→0.87 / 0.90→0.92 | 11.5→11.6 / 11.7→11.5 | 39.7→39.9 / 39.8→39.7 | 51.7→52.2 / 53.0→53.5 | – |
| 50 × 50, 1% loss | 0.23→0.22 / 0.10→0.25 | -0.31→-3.68 / -9.98→0.19 | 84.3→85.0 / 82.8→85.1 | 0.87→-3.23 / -7.50→2.56 | – |
| 200 Mbit/s × 150 ms | 7.95→10.7 / 8.70→7.89 | 57.8→67.5 / 54.6→48.0 | 140→150 / 137→130 | 93.0→97.1 / 63.8→93.8 | – |
| 200 × 150, 1% loss | 3.35→3.92 / 3.92→3.45 | 12.6→23.4 / 9.38→0.45 | 257→245 / 246→245 | 26.7→61.7 / 42.3→14.4 | – |
| 500 Mbit/s × 300 ms | 3.85→3.76 / 3.83→3.91 | 66.7→66.3 / 66.7→67.0 | 224→224 / 224→224 | 337→330 / 350→286 | – |
| 500 × 300, 1% loss | 2.98→-11.5 / 0.94→2.40 | 4.10→38.1 / 124→52.1 | 484→511 / 605→520 | 157→379↑ / 146→88.4 | – |
| 8 peers, 500 × 50 | 1.64→1.71 / 1.63→1.78 | 18.7→14.4 / 15.0→20.1 | – / – | 67.8→67.0 / 69.5→68.6 | – |
| 32 peers, 500 × 50 | 80.1→82.1 / 71.9→68.2 | 113→115 / 93.6→90.4 | – / – | 113→115 / 91.8→89.0 | – |
| LAN, 3% loss | 0.06→0.14 / 0.12→0.16 | -8.82→-8.30 / -9.19→-8.63 | 2.45→2.99 / 2.47→2.67 | -7.73→-8.23 / -8.29→-8.53 | 11.3→11.3 / 11.9→11.2 |
| Wi-Fi, 3% loss | 0.19→0.22 / 0.21→0.18 | -9.91→-10.3 / -9.83→-10.1 | 23.0→22.8 / 23.3→22.5 | -9.31→-10.3 / -9.88→-10.1 | 32.8→33.3 / 33.2→32.5 |

Cost:

| Link | Mbit/s | CPU µs/KiB | packets sent | ACK packets | B/packet | lost | spurious | drops | CE marks |
|---|---|---|---|---|---|---|---|---|---|
| LAN 1 Gbit/s | 946→946 / 946→931 | 1.76→1.75 / 2.67→2.69 | 752,510→752,447 / 752,945→753,439 | 49,067→49,153 / 47,775→47,288 | 1,465→1,465 / 1,464→1,463 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| LAN unshaped | 5,398→5,431 / 4,061→4,116 | 1.44→1.44 / 1.81→1.82 | 3.00M→3.00M / 3.00M→3.00M | 24,262→27,221↑ / 21,125→20,782 | 1,472→1,472 / 1,472→1,472 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi 100 Mbit/s × 10 ms | 94.1→94.1 / 94.2→94.1 | 3.55→3.51 / 5.60→5.98 | 399,985→399,985 / 399,993→399,991 | 165,411→166,581 / 171,633→172,212 | 1,466→1,466 / 1,466→1,466 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi, 1% loss | 57.0→57.8 / 56.7→57.2 | 4.07→4.26 / 6.80→6.80 | 215,053→215,045 / 215,041→215,036 | 65,383→65,684 / 67,487→67,795 | 1,459→1,459 / 1,459→1,459 | 2,150→2,123 / 2,133→2,147 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 50 Mbit/s × 50 ms | 44.4→44.6 / 45.1→45.0 | 9.17→9.08 / 3.16→3.16 | 106,967→106,976 / 106,977→106,974 | 28,145→30,389 / 30,208→31,547 | 1,453→1,453 / 1,453→1,453 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 50 × 50, 1% loss | 24.4→23.6 / 24.6→22.9 | 5.31→5.24 / 10.8→11.1 | 108,475→108,586 / 108,488→108,577 | 29,418→34,690 / 28,111→27,175 | 1,449→1,449 / 1,449→1,448 | 1,076→1,135 / 1,061→1,078 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 200 Mbit/s × 150 ms | 185→185 / 186→186 | 2.19→2.21 / 4.05→4.05 | 750,489→750,300 / 750,687→750,460 | 33,653→32,891 / 34,930→36,199 | 1,470→1,470 / 1,470→1,470 | 673→516 / 811→631 | 1.00→1.00 / 1.00→1.00 | 672→516 / 810→631 | – / – |
| 200 × 150, 1% loss | 164→163 / 162→162 | 2.13→2.06 / 1.85→1.87 | 379,377→379,290 / 379,665→379,510 | 7,660→7,231 / 7,426→9,397 | 1,469→1,468 / 1,468→1,468 | 4,031→3,904 / 4,223→4,056 | 1.00→1.00 / 1.00→1.00 | 263→110 / 381→206 | – / – |
| 500 Mbit/s × 300 ms | 447→445 / 446→447 | 1.95→1.94 / 1.61→1.62 | 1.51M→1.51M / 1.51M→1.51M | 33,706→36,113 / 30,675→36,075 | 1,471→1,471 / 1,471→1,471 | 10,998→10,029 / 9,058→8,027 | 1.00→1.00 / 1.00→1.00 | 434→320 / 290→260 | – / – |
| 500 × 300, 1% loss | 390→379 / 384→378 | 3.13→3.17 / 3.41→3.37 | 770,665→773,735 / 770,699→770,924 | 10,811→11,660 / 10,783→11,047 | 1,454→1,454 / 1,454→1,455 | 11,739→14,393 / 10,133→10,916 | 1.00→1.00 / 1.00→1.00 | 206→265 / 90.0→198 | – / – |
| 8 peers, 500 × 50 | 390→397 / 405→407 | 7.89→7.85 / 6.84→6.53 | 194,818→194,658 / 194,482→194,437 | 44,942→45,115 / 45,249→45,765 | 1,420→1,421 / 1,422→1,422 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 32 peers, 500 × 50 | 355→352 / 353→365 | 9.79→9.95 / 14.8→15.2 | 220,513→221,132 / 220,486→219,333 | 106,227→107,791 / 90,994→90,172 | 1,271→1,267 / 1,270→1,277 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| LAN, 3% loss | 849→863 / 838→853 | 2.33→2.21 / 3.26→3.20 | **61,092→56,330↓ / 62,540→56,188↓** | 10,706→10,603↓ / 10,667→10,457 | **1,181→1,274↑ / 1,153→1,274↑** | 1,746→1,592 / 1,778→1,514 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi, 3% loss | 36.7→38.8 / 36.3→37.2 | 4.52→4.37 / 8.55→8.64 | 55,749→55,619 / 55,691→55,659 | 20,340→19,962 / 20,736→20,395 | 1,290→1,290 / 1,290→1,289 | 1,635→1,548 / 1,563→1,553 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |

### B2. `max_ack_delay` 1 ms against 10 ms

Delay:

| Link | ev p50 ms | ev p99 ms | ev p99 absolute ms | first-burst p99 ms | lone lost ev p99 ms |
|---|---|---|---|---|---|
| LAN 1 Gbit/s | 0.99→1.04 / 1.10→1.13 | 1.52→1.45 / 1.34→1.51 | 2.32→2.25 / 1.97→2.12 | 1.84→1.80 / 1.65→1.82 | – |
| LAN unshaped | 0.34→0.30 / 0.51→0.51 | 1.10→1.26 / 1.18→1.41 | 1.70→1.86 / 1.86→2.03 | 1.26→1.49 / 1.35→1.44 | – |
| Wi-Fi 100 Mbit/s × 10 ms | 2.39→3.17 / 2.76→3.53 | 16.0→18.1 / 15.4→17.7 | 24.2→26.3 / 23.6→25.8 | 16.1→18.2 / 16.5→18.2 | – |
| Wi-Fi, 1% loss | 0.45→0.55 / 0.53→0.52 | -5.16→-2.86 / -11.3→-4.77 | 19.4→18.7 / 15.8→15.1 | -4.52→-2.97 / -10.5→-0.72 | – |
| 50 Mbit/s × 50 ms | 0.85→0.87 / 0.90→0.89 | 11.5→11.5 / 11.7→11.0 | 39.7→39.7 / 39.8→39.1 | 51.7→52.2 / 53.0→51.7 | – |
| 50 × 50, 1% loss | 0.23→0.22 / 0.10→0.22 | -0.31→5.45 / -9.98→0.28 | 84.3→84.6 / 82.8→84.2 | 0.87→6.31 / -7.50→-0.14 | – |
| 200 Mbit/s × 150 ms | 7.95→7.24 / 8.70→8.35 | 57.8→67.3 / 54.6→50.9 | 140→150 / 137→133 | 93.0→96.8 / 63.8→99.1 | – |
| 200 × 150, 1% loss | 3.35→3.91 / 3.92→3.78 | 12.6→16.8 / 9.38→1.19 | 257→266 / 246→242 | 26.7→79.4 / 42.3→67.9 | – |
| 500 Mbit/s × 300 ms | 3.85→3.73 / 3.83→3.85 | 66.7→67.0 / 66.7→67.0 | 224→224 / 224→224 | 337→363 / 350→371 | – |
| 500 × 300, 1% loss | 2.98→10.4 / 0.94→5.25 | 4.10→32.6 / 124→27.6 | 484→522 / 605→499 | 157→172 / 146→216 | – |
| 8 peers, 500 × 50 | 1.64→1.88 / 1.63→1.88 | 18.7→12.8 / 15.0→14.7 | – / – | 67.8→70.1 / 69.5→68.0 | – |
| 32 peers, 500 × 50 | 80.1→81.6 / 71.9→79.4 | 113→119 / 93.6→92.7 | – / – | 113→118 / 91.8→91.5 | – |
| LAN, 3% loss | 0.06→0.10 / 0.12→0.14 | -8.82→-0.22 / -9.19→0.48↑ | 2.45→2.21 / 2.47→2.69 | **-7.73→0.76↑ / -8.29→1.06↑** | **11.3→2.35↓ / 11.9→2.22↓** |
| Wi-Fi, 3% loss | 0.19→0.24 / 0.21→0.21 | -9.91→-7.67 / -9.83→-6.49↑ | 23.0→22.6 / 23.3→23.4 | **-9.31→-7.11↑ / -9.88→-6.50↑** | **32.8→30.5↓ / 33.2→30.2↓** |

Cost:

| Link | Mbit/s | CPU µs/KiB | packets sent | ACK packets | B/packet | lost | spurious | drops | CE marks |
|---|---|---|---|---|---|---|---|---|---|
| LAN 1 Gbit/s | 946→946 / 946→932 | 1.76→1.74 / 2.67→2.65 | 752,510→752,582 / 752,945→753,418 | 49,067→49,125 / 47,775→46,818 | 1,465→1,465 / 1,464→1,463 | 0.00→3.00 / 0.00→3.00↑ | 0.00→3.00 / 0.00→3.00↑ | 0.00→0.00 / 0.00→0.00 | – / – |
| LAN unshaped | 5,398→5,352 / 4,061→4,079 | 1.44→1.44 / 1.81→1.79 | 3.00M→3.00M / 3.00M→3.00M↑ | 24,262→27,515 / 21,125→20,936 | 1,472→1,472 / 1,472→1,471↓ | 0.00→1.00 / 0.00→108↑ | 0.00→1.00 / 0.00→107↑ | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi 100 Mbit/s × 10 ms | 94.1→94.2 / 94.2→94.2 | 3.55→3.52 / 5.60→5.80 | 399,985→399,980 / 399,993→400,001 | 165,411→163,036 / 171,633→170,503 | 1,466→1,466 / 1,466→1,466 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi, 1% loss | 57.0→57.9 / 56.7→57.4 | 4.07→4.16 / 6.80→6.81 | 215,053→215,060 / 215,041→215,093 | 65,383→48,829 / 67,487→66,227 | 1,459→1,459 / 1,459→1,459 | 2,150→2,147 / 2,133→2,160 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 50 Mbit/s × 50 ms | 44.4→44.5 / 45.1→45.0 | 9.17→9.27 / 3.16→3.32 | 106,967→106,974 / 106,977→106,996 | 28,145→30,248 / 30,208→53,749 | 1,453→1,453 / 1,453→1,453 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 50 × 50, 1% loss | 24.4→24.4 / 24.6→24.8 | 5.31→5.09 / 10.8→10.6 | 108,475→108,467 / 108,488→108,442 | 29,418→26,969 / 28,111→27,267 | 1,449→1,449 / 1,449→1,450 | 1,076→1,060 / 1,061→1,070 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 200 Mbit/s × 150 ms | 185→185 / 186→186 | 2.19→2.19 / 4.05→4.02 | 750,489→750,575 / 750,687→750,611 | 33,653→33,584 / 34,930→35,552 | 1,470→1,470 / 1,470→1,470 | 673→721 / 811→781 | 1.00→1.00 / 1.00→1.00 | 672→720 / 810→780 | – / – |
| 200 × 150, 1% loss | 164→164 / 162→162 | 2.13→2.10 / 1.85→1.84 | 379,377→379,907 / 379,665→380,267 | 7,660→7,774 / 7,426→7,695 | 1,469→1,469 / 1,468→1,468 | 4,031→4,457 / 4,223→4,792 | 1.00→1.00 / 1.00→1.00 | 263→561 / 381→940 | – / – |
| 500 Mbit/s × 300 ms | 447→450 / 446→445 | 1.95→1.97 / 1.61→1.62 | 1.51M→1.51M / 1.51M→1.51M | 33,706→28,672 / 30,675→33,430 | 1,471→1,471 / 1,471→1,471 | 10,998→8,844 / 9,058→10,897 | 1.00→1.00 / 1.00→1.00 | 434→302 / 290→365 | – / – |
| 500 × 300, 1% loss | 390→386 / 384→394 | 3.13→3.13 / 3.41→3.23 | 770,665→773,238 / 770,699→770,352 | 10,811→11,143 / 10,783→10,867 | 1,454→1,454 / 1,454→1,454 | 11,739→14,477 / 10,133→12,370 | 1.00→1.00 / 1.00→1.00 | 206→230 / 90.0→158 | – / – |
| 8 peers, 500 × 50 | 390→389 / 405→404 | 7.89→7.83 / 6.84→6.44 | 194,818→194,815 / 194,482→194,561 | 44,942→44,652 / 45,249→45,521 | 1,420→1,420 / 1,422→1,421 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 32 peers, 500 × 50 | 355→354 / 353→360 | 9.79→9.84 / 14.8→14.8 | 220,513→220,974 / 220,486→220,256 | 106,227→107,570 / 90,994→89,426 | 1,271→1,268 / 1,270→1,271 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| LAN, 3% loss | 849→848 / 838→859 | 2.33→2.35 / 3.26→3.35 | 61,092→61,376 / 62,540→63,049 | **10,706→11,404↑ / 10,667→11,290↑** | 1,181→1,178 / 1,153→1,145 | 1,746→1,958 / 1,778→1,828 | **0.00→126↑ / 0.00→140↑** | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi, 3% loss | 36.7→36.7 / 36.3→36.6 | 4.52→4.47 / 8.55→8.66 | 55,749→55,743 / 55,691→55,755↑ | 20,340→20,352 / 20,736→20,643 | 1,290→1,288 / 1,290→1,288↓ | 1,635→1,587 / 1,563→1,574 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |

### B3. BBR's send-quantum cap 256 KiB against 64 KiB

Delay:

| Link | ev p50 ms | ev p99 ms | ev p99 absolute ms | first-burst p99 ms | lone lost ev p99 ms |
|---|---|---|---|---|---|
| LAN 1 Gbit/s | **0.99→2.25↑ / 1.10→2.38↑** | **1.52→2.57↑ / 1.34→2.62↑** | **2.32→3.36↑ / 1.97→3.25↑** | **1.84→4.00↑ / 1.65→2.78↑** | – |
| LAN unshaped | **0.34→0.69↑ / 0.51→1.46↑** | 1.10→2.77 / 1.18→2.96↑ | 1.70→3.37 / 1.86→3.57↑ | **1.26→2.85↑ / 1.35→2.95↑** | – |
| Wi-Fi 100 Mbit/s × 10 ms | 2.39→2.39 / 2.76→2.32 | 16.0→15.5 / 15.4→16.4 | 24.2→23.8 / 23.6→24.5 | 16.1→15.6 / 16.5→16.7 | – |
| Wi-Fi, 1% loss | 0.45→0.49 / 0.53→0.50 | -5.16→-7.19 / -11.3→-8.12 | 19.4→15.0 / 15.8→17.4 | -4.52→-5.08 / -10.5→-3.33 | – |
| 50 Mbit/s × 50 ms | 0.85→0.93 / 0.90→0.89 | 11.5→11.3 / 11.7→11.2 | 39.7→39.5 / 39.8→39.4 | 51.7→50.8 / 53.0→55.0 | – |
| 50 × 50, 1% loss | 0.23→0.21 / 0.10→0.19 | -0.31→-7.65 / -9.98→-5.70 | 84.3→83.7 / 82.8→85.9 | 0.87→-7.30 / -7.50→-0.93 | – |
| 200 Mbit/s × 150 ms | 7.95→10.3 / 8.70→8.92 | 57.8→58.9 / 54.6→50.7 | 140→141 / 137→133 | 93.0→96.1 / 63.8→65.2 | – |
| 200 × 150, 1% loss | 3.35→3.77 / 3.92→3.99 | 12.6→-3.72 / 9.38→7.92 | 257→242↓ / 246→250 | 26.7→18.9 / 42.3→29.0 | – |
| 500 Mbit/s × 300 ms | 3.85→3.82 / 3.83→3.75 | 66.7→66.5 / 66.7→66.8 | 224→224 / 224→224 | 337→363 / 350→346 | – |
| 500 × 300, 1% loss | 2.98→4.18 / 0.94→1.79 | 4.10→17.4 / 124→29.9 | 484→489 / 605→503 | 157→160 / 146→108 | – |
| 8 peers, 500 × 50 | 1.64→1.87 / 1.63→1.72 | 18.7→15.1 / 15.0→15.7 | – / – | 67.8→66.8 / 69.5→69.6 | – |
| 32 peers, 500 × 50 | 80.1→81.7 / 71.9→76.7 | 113→119 / 93.6→90.3 | – / – | 113→118 / 91.8→89.0 | – |
| LAN, 3% loss | **0.06→0.63↑ / 0.12→0.42↑** | -8.82→-5.96 / -9.19→-5.00↑ | 2.45→5.36 / 2.47→6.56↑ | -7.73→-4.68 / -8.29→-4.23↑ | 11.3→11.3 / 11.9→11.2 |
| Wi-Fi, 3% loss | 0.19→0.28 / 0.21→0.23 | -9.91→-9.73 / -9.83→-10.8 | 23.0→22.7 / 23.3→22.6 | -9.31→-9.69 / -9.88→-9.79 | 32.8→32.8 / 33.2→33.1 |

Cost:

| Link | Mbit/s | CPU µs/KiB | packets sent | ACK packets | B/packet | lost | spurious | drops | CE marks |
|---|---|---|---|---|---|---|---|---|---|
| LAN 1 Gbit/s | 946→931 / 946→931 | 1.76→1.76 / 2.67→2.57↓ | **752,510→753,399↑ / 752,945→754,685↑** | 49,067→48,534 / 47,775→46,924 | **1,465→1,463↓ / 1,464→1,461↓** | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| LAN unshaped | **5,398→5,504↑ / 4,061→4,370↑** | **1.44→1.36↓ / 1.81→1.66↓** | 3.00M→3.00M / 3.00M→3.00M↓ | **24,262→14,064↓ / 21,125→6,110↓** | 1,472→1,472 / 1,472→1,472 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi 100 Mbit/s × 10 ms | 94.1→94.0 / 94.2→94.2 | 3.55→3.55 / 5.60→5.77 | 399,985→399,989 / 399,993→400,010 | 165,411→163,170 / 171,633→171,022 | 1,466→1,466 / 1,466→1,465 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi, 1% loss | 57.0→58.0 / 56.7→58.1 | 4.07→4.19 / 6.80→6.78 | 215,053→214,995 / 215,041→215,043 | 65,383→64,399 / 67,487→51,501 | 1,459→1,459 / 1,459→1,459 | 2,150→2,138 / 2,133→2,129 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 50 Mbit/s × 50 ms | 44.4→44.6 / 45.1→44.9 | 9.17→9.16 / 3.16→3.16 | 106,967→106,969 / 106,977→106,975 | 28,145→29,021 / 30,208→31,391 | 1,453→1,453 / 1,453→1,453 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 50 × 50, 1% loss | 24.4→23.5 / 24.6→25.3 | 5.31→5.29 / 10.8→10.6 | 108,475→108,533 / 108,488→108,374 | 29,418→26,357 / 28,111→33,288 | 1,449→1,449 / 1,449→1,450 | 1,076→1,076 / 1,061→1,023 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 200 Mbit/s × 150 ms | 185→185 / 186→186 | 2.19→2.20 / 4.05→4.14 | 750,489→750,509 / 750,687→750,508 | 33,653→34,331 / 34,930→33,742 | 1,470→1,470 / 1,470→1,470 | 673→667 / 811→674 | 1.00→1.00 / 1.00→1.00 | 672→666 / 810→673 | – / – |
| 200 × 150, 1% loss | 164→164 / 162→163 | 2.13→2.02 / 1.85→1.84 | 379,377→379,407 / 379,665→379,506 | 7,660→7,621 / 7,426→7,772 | 1,469→1,469 / 1,468→1,468 | 4,031→4,022 / 4,223→4,035 | 1.00→1.00 / 1.00→1.00 | 263→312 / 381→272 | – / – |
| 500 Mbit/s × 300 ms | 447→447 / 446→449 | 1.95→1.95 / 1.61→1.62 | 1.51M→1.51M / 1.51M→1.51M | 33,706→33,338 / 30,675→30,473 | 1,471→1,471 / 1,471→1,471 | 10,998→10,948 / 9,058→10,966 | 1.00→1.00 / 1.00→1.00 | 434→460 / 290→427 | – / – |
| 500 × 300, 1% loss | 390→391 / 384→395 | 3.13→3.14 / 3.41→3.23 | 770,665→772,269 / 770,699→769,564 | 10,811→11,447 / 10,783→11,147 | 1,454→1,454 / 1,454→1,454 | 11,739→12,958 / 10,133→11,317 | 1.00→1.00 / 1.00→1.00 | 206→178 / 90.0→118 | – / – |
| 8 peers, 500 × 50 | 390→379 / 405→398 | 7.89→7.92 / 6.84→6.72 | 194,818→194,907 / 194,482→194,668 | 44,942→44,855 / 45,249→45,056 | 1,420→1,419 / 1,422→1,421 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| 32 peers, 500 × 50 | 355→351 / 353→364 | 9.79→9.94 / 14.8→14.8 | 220,513→221,089 / 220,486→221,617 | 106,227→105,206 / 90,994→91,256 | 1,271→1,267 / 1,270→1,264 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| LAN, 3% loss | 849→874↑ / 838→826 | 2.33→2.20 / 3.26→3.19 | 61,092→60,719 / 62,540→64,203 | 10,706→10,586 / 10,667→10,570 | 1,181→1,178 / 1,153→1,124 | 1,746→1,543 / 1,778→1,941 | 0.00→0.00 / 0.00→1.00 | 0.00→0.00 / 0.00→0.00 | – / – |
| Wi-Fi, 3% loss | 36.7→38.1 / 36.3→36.3 | 4.52→4.19 / 8.55→8.62 | 55,749→55,677 / 55,691→55,743 | 20,340→19,342 / 20,736→20,459 | 1,290→1,289 / 1,290→1,289 | 1,635→1,592 / 1,563→1,588 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | – / – |

### B4. ECN on against off, behind fq_codel with ECN marking

Delay:

| Link | ev p50 ms | ev p99 ms | ev p99 absolute ms | first-burst p99 ms | lone lost ev p99 ms |
|---|---|---|---|---|---|
| LAN 1 Gbit/s, fq_codel+ECN | 0.93→0.90 / 1.12→1.11 | 1.58→1.61 / 1.56→1.47 | 2.14→2.20 / 2.18→2.09 | 1.77→1.90 / 1.83→1.83 | – |
| Wi-Fi 100 Mbit/s × 10 ms, fq_codel+ECN | 2.06→1.95 / 2.23→2.10 | 8.62→8.57 / 9.67→8.68 | 16.7→16.8 / 17.7→16.9 | 9.26→9.08 / 9.08→8.98 | – |
| Wi-Fi, 1% loss, fq_codel+ECN | 0.58→0.52 / 0.54→0.56 | -2.44→-11.0 / -7.69→-5.05 | 19.5→19.8 / 16.7→17.1 | -3.04→-9.32 / -4.46→-4.21 | – |
| 50 Mbit/s × 50 ms, fq_codel+ECN | 0.81→0.81 / 0.86→0.81 | 10.9→11.0 / 11.8→10.8 | 39.2→39.4 / 39.9→39.0 | 44.0→51.3 / 47.0→50.2 | – |
| 50 × 50, 1% loss, fq_codel+ECN | 0.22→0.21 / 0.20→0.24 | -7.75→-6.75 / -0.72→-1.52 | 84.4→83.9 / 84.3→83.4 | -3.98→-3.67 / 0.05→1.26 | – |
| 200 Mbit/s × 150 ms, fq_codel+ECN | 4.18→4.08 / 4.13→4.07 | 38.1→37.2 / 37.3→37.0 | 120→119 / 120→119 | 94.8→70.0 / 69.1→65.4 | – |
| 200 × 150, 1% loss, fq_codel+ECN | 3.97→3.40↓ / 3.37→3.36 | 20.0→-1.43 / -1.86→-1.44 | 257→243 / 243→249 | 61.4→14.2 / 23.8→45.7 | – |
| 500 Mbit/s × 300 ms, fq_codel+ECN | 3.40→3.58 / 3.62→3.55 | **297→67.0↓ / 291→67.1↓** | **458→226↓ / 448→224↓** | **413→232↓ / 386→290↓** | – |
| 500 × 300, 1% loss, fq_codel+ECN | 3.61→3.36 / 3.59→2.64 | 59.7→185 / 49.1→16.2 | 520→499 / 512→491 | 148→211 / 173→180 | – |

Cost:

| Link | Mbit/s | CPU µs/KiB | packets sent | ACK packets | B/packet | lost | spurious | drops | CE marks |
|---|---|---|---|---|---|---|---|---|---|
| LAN 1 Gbit/s, fq_codel+ECN | 947→946 / 931→932 | 1.67→1.68 / 2.86→2.87 | 751,785→751,888 / 753,126→753,201 | 49,053→48,988 / 46,269→46,623 | 1,466→1,466 / 1,464→1,463 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 |
| Wi-Fi 100 Mbit/s × 10 ms, fq_codel+ECN | 93.0→92.8 / 93.0→93.0 | 5.99→6.15 / 6.11→6.33 | **399,992→400,069↑ / 400,008→400,068↑** | 166,289→165,636 / 179,774→180,075 | 1,466→1,466 / 1,466→1,466 | **35.0→0.00↓ / 42.0→0.00↓** | 0.00→0.00 / 0.00→0.00 | **34.0→0.00↓ / 42.0→0.00↓** | **0.00→25.0↑ / 0.00→41.0↑** |
| Wi-Fi, 1% loss, fq_codel+ECN | 56.8→56.5 / 57.6→57.4 | 7.39→7.43 / 6.83→7.03 | 215,089→215,048 / 215,022→215,035 | 53,385→64,941 / 48,472→66,497 | 1,459→1,459 / 1,459→1,459 | 2,169→2,129 / 2,147→2,130 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 | 0.00→0.00 / 0.00→0.00 |
| 50 Mbit/s × 50 ms, fq_codel+ECN | 43.0→43.2 / 43.9→43.1 | 5.86→5.49 / 3.60→3.28↓ | 107,032→106,988 / 107,042→107,006↓ | **83,152→28,751↓ / 87,219→32,446↓** | 1,453→1,453 / 1,453→1,453↑ | **13.0→0.00↓ / 18.0→0.00↓** | 0.00→0.00 / 0.00→0.00 | **11.0→0.00↓ / 15.0→0.00↓** | **0.00→13.0↑ / 0.00→12.0↑** |
| 50 × 50, 1% loss, fq_codel+ECN | 24.8→24.6 / 24.4→24.9 | 6.12→5.98 / 3.98→3.92 | 108,491→108,568 / 108,573→108,527 | 32,659→34,409 / 30,906→28,673 | 1,449→1,449 / 1,449→1,449 | 1,111→1,104 / 1,094→1,076 | 0.00→0.00 / 0.00→0.00 | **7.00→0.00↓ / 6.00→0.00↓** | **0.00→7.00↑ / 0.00→9.00↑** |
| 200 Mbit/s × 150 ms, fq_codel+ECN | 174→174 / 174→173 | 2.76→2.69 / 1.88→1.87 | **749,934→749,785↓ / 749,919→749,781↓** | 58,535→39,933↓ / 53,288→40,379 | 1,470→1,470 / 1,470→1,470 | **139→1.00↓ / 141→1.00↓** | 1.00→1.00 / 1.00→1.00 | **138→0.00↓ / 140→0.00↓** | **0.00→151↑ / 0.00→147↑** |
| 200 × 150, 1% loss, fq_codel+ECN | 166→164 / 164→165 | 4.46→4.58 / 1.88→1.89 | 379,223→379,169 / 379,183→379,187 | 7,840→8,206 / 7,977→8,064 | 1,469→1,469 / 1,469→1,469 | 3,842→3,761 / 3,766→3,756 | 1.00→1.00 / 1.00→1.00 | **66.0→0.00↓ / 59.0→0.00↓** | **0.00→60.0↑ / 0.00→67.0↑** |
| 500 Mbit/s × 300 ms, fq_codel+ECN | 430→429 / 431→431 | 3.25→3.32 / 3.03→2.98 | **1.51M→1.50M↓ / 1.51M→1.50M↓** | 28,217→23,381 / 33,637→21,007 | **1,469→1,471↑ / 1,469→1,471↑** | **2,995→1.00↓ / 2,937→1.00↓** | 1.00→1.00 / 1.00→1.00 | **226→0.00↓ / 221→0.00↓** | **0.00→258↑ / 0.00→253↑** |
| 500 × 300, 1% loss, fq_codel+ECN | 393→396 / 388→401 | 2.17→2.15 / 2.97→3.05 | 767,732→765,755 / 768,739→765,833 | 11,169→10,297 / 10,567→10,996 | 1,453→1,454 / 1,453→1,453 | **8,890→7,367↓ / 9,570→7,509↓** | 1.00→1.00 / 1.00→1.00 | **102→0.00↓ / 115→0.00↓** | **0.00→101↑ / 0.00→106↑** |

### Verdict per change

- **B1, PMTUD `required`:**
  - **Helps** only where the packet size resets.
    - At 3% random loss on the LAN, packets carry 1,181 → 1,274 / 1,153 → 1,274 B, and the sender sends 8% / 11% fewer of them (both moved). Goodput rose 1.6% / 1.8% (not moved).
    - After burst drops, goodput rose 9.2% / 4.6% (R3).
    - At 3% loss on Wi-Fi the size did not change, and nothing moved.
  - **Costs:** nothing moved on both runners on any of the 14 link types, in delay, goodput, CPU, packets, ACKs, losses or drops.
- **B2, `max_ack_delay` 1 ms:**
  - **Helps** a lone lost event (moved on both):
    - LAN: p99 11.3 → 2.35 / 11.9 → 2.22 ms;
    - Wi-Fi: 32.8 → 30.5 / 33.2 → 30.2 ms.
  - **Costs:**
    - spurious retransmissions at 3% loss on the LAN went from 0 to 126 / 140 per run (moved);
    - they also rose at 1 Gbit/s (0 → 3 on both runners) and unshaped (0 → 1 / 0 → 107), moving on arm64 only;
    - ACK packets rose 6% / 6% at 3% loss on the LAN (10,706 → 11,404 / 10,667 → 11,290, moved).
  - Nothing else moved on any link type, including 8 and 32 peers: goodput, CPU, packets and event delay.
  - The first-burst p99 "added" rises on the 3% rows only because its baseline fell. In absolute terms it held or fell: about 3.6 → 3.1–3.3 ms on the LAN and about 23.5 ms on Wi-Fi.
- **B3, send-quantum cap 256 KiB:**
  - **Helps** only on the unshaped LAN (all moved):
    - goodput +2.0% / +7.6% (5,398 → 5,504 / 4,061 → 4,370);
    - CPU −6% / −8%;
    - ACK packets −42% / −71%.
    - R1 had measured +11.5% / +5.9% on other runners.
  - **Costs:** event delay on every LAN row (all moved):
    - at 1 Gbit/s: p50 +1.3 / +1.3 ms (0.99 → 2.25 / 1.10 → 2.38), p99 +1.0 / +1.3 ms (absolute 2.32 → 3.36 / 1.97 → 3.25), first-burst p99 +2.2 / +1.1 ms;
    - unshaped: p50 +0.35 / +0.95 ms, first-burst p99 +1.6 / +1.6 ms;
    - at 3% loss: p50 +0.57 / +0.30 ms; on arm64 also the absolute p99 (2.47 → 6.56 ms) and the first-burst p99.
    - At 1 Gbit/s, packets got slightly smaller (1,465 → 1,463 / 1,464 → 1,461 B, moved) and goodput fell 946 → 931 on both runners (−1.6%, not moved).
  - Nothing moved on Wi-Fi, on the internet rows, or with 8 or 32 peers.
- **B4, ECN on** (behind an ECN-marking fq_codel):
  - **Helps** wherever the bottleneck drops (all moved):
    - at 500 Mbit/s × 300 ms, event p99 297 → 67 / 291 → 67 ms and first-burst p99 413 → 232 / 386 → 290 ms;
    - CoDel's drops fell to 0 on every row where it dropped;
    - the sender's losses fell to 0–1 on the clean rows (2,995 → 1 at 500 Mbit/s × 300 ms);
    - ACK packets fell 65% / 63% at 50 Mbit/s × 50 ms.
    - At 32 peers (R5 Q3) it replaced CoDel's drops one for one and moved nothing else.
  - **Costs:** nothing moved on both runners, on any row.
  - **Caveat (R7 Q3):** the 500 Mbit/s × 300 ms gain is likely mostly the bench's. There the bench's CoDel drops or marks a whole GSO train of up to 33 packets at once (226 drops → 2,995 lost packets; 258 marks → 3,429 CE packets). With single-packet drops (GSO off) the same link gives 66.8 / 66.6 ms without ECN.
  - **Not measured:**
    - a path that clears or drops ECT(0) packets;
    - a router that does not mark, where nothing would change, since nothing marks.

## Proposed default changes (for the user to decide; none applied to `pi/N1`)

Gains and costs are medians, x64 / arm64, from the runs named. Since R7 the table has changed:
- **Removed:**
  - the in-flight cap (removed from the stack in D3, a user decision);
  - `Q 0.004` (dropped after wave 6).
- **Not recommended:** the 256 KiB send quantum.
- **On hold, awaiting the user's decision:** PMTUD `required`, `max_ack_delay` 1 ms and ECN on.

Item 1 is proposed as it stands, and so is paced progress ("The final pick").

| # | Setting | Status | Current | Proposed | Measured gain | Measured cost | Source |
|---|---|---|---|---|---|---|---|

| 1 | Socket buffers on a node without CAP_NET_ADMIN (E7, H1) | Proposed | Requests of 32 MiB receive and 8 MiB send, silently clipped to the stock `rmem_max`/`wmem_max` (212,992; 416 KiB granted) | Run the node with CAP_NET_ADMIN, so `SO_*BUFFORCE` works, or set `net.core.rmem_max` ≥ 32 MiB and `wmem_max` ≥ 8 MiB. Log a warning when the kernel grants less than asked; that warning is a new idea, because the clip is silent today | Unshaped LAN at 4–7 Gbit/s: +11.8% / +18.6% (R2 w2_lanmax, 5,123 → 5,730 / 4,443 → 5,268) and +14.9% / +10.9% (R3 w3_lanmax). No receive drops and no MTU reset | 40 MiB of socket memory per stack; nothing measured at 1 Gbit/s or below | The measurement |
| 2 | Path MTU discovery policy, `picoquic_set_default_pmtud_policy` (A5) | On hold: awaiting the user | not called (`basic`) | `picoquic_pmtud_required` | After a reset: packets 1,252 / 1,330 → 1,471 B, goodput +9.2% / +4.6%, CPU −9% / −5% (R3 w3_lanmax). At 3% loss on a LAN: packets 1,181 / 1,153 → 1,274 B, 8% / 11% fewer (R6) | None that moved on both runners on 14 link types (R6), nor goodput or event delay in 7 groups (R1). The only move was more bucket drops in one job (long500 arm64, 251 → 420) | picoquic's own setting; the measurement |
| 3 | BBR send-quantum cap 0x10000 in bbr.c (C8), a one-line change in our picoquic fork | Not recommended: +2–8% on unshaped LANs only, +1.3 ms events on every LAN (R6) | 64 KiB | 256 KiB | One link, unshaped LAN at 4–7 Gbit/s: +11.5% / +5.9% goodput (R1 lanmax `q256k`, 7,211 → 8,037 / 4,066 → 4,304), arm64 CPU −8%. R6: +2.0% / +7.6% goodput, CPU −6% / −8% | Event delay on every LAN row (R6, moved on both): +1.3 / +1.3 ms p50 and +2.2 / +1.1 ms first-burst p99 at 1 Gbit/s. No move with 8 or 32 peers or on any shaped link (R6) | The measurement; it needs a fork patch |
| 4 | TP `max_ack_delay`, set through `picoquic_set_default_tp` (B11) | On hold: awaiting the user | 10 ms (`PICOQUIC_ACK_DELAY_MAX`) | 1 ms. It must stay ≥ `min_ack_delay` (1 ms) | A lone lost event on a 0.5 ms LAN: p99 11.2 / 11.9 → 2.25 / 2.23 ms. On Wi-Fi at 10 ms: 32.8 / 33.1 → 30.4 / 30.2 ms (R4) | LAN spurious retransmissions 0–1 → 128–132 per run (of about 1,800 losses). Goodput and CPU did not move. R6 repeated both on 14 link types and found no other move. Only 1 ms was measured | picoquic's own transport parameter; the measurement |
| 5 | ECN on our packets, and the received ECN bits handed to picoquic (F30) | On hold: awaiting the user | Not-ECT; received bits not passed | Send ECT(0) and pass the received bits through (the audit's `--ecn on`) | Behind an ECN-marking fq_codel: drops and losses to 0 on every bottlenecked row (R6). The event p99 gain at 500 Mbit/s × 300 ms (297 → 67 / 291 → 67 ms) is likely mostly the bench's whole-train drops (R7 Q3). At 32 peers, marks replace drops (R5) | None moved on any row (R5, R6). A path that clears or drops ECT(0) was not measured; RFC 9000 §13.4.2 asks endpoints to validate ECN and stop using it on such a path | picoquic's own ECN support (bbr.c, sockloop.c); RFC 9000 §13.4; the measurement |

**Kept as they are, because measured changes did not help:**

- train mode on (A1). R7: off cuts the 32-peer FIFO queue (ev p50 86.3 → 67.1 / 67.1 → 36.0 ms) at +74% / +33% stack CPU, and single links at ≤150 ms get worse. With paced progress (R11, R12), off raised event delay on every shaped link and FIFO and cost +19% to +225% CPU;
- GSO on (E13). R7: off removes the 32-peer FIFO queue, likely by making the sender CPU-bound;
- `max_train_packets` 32;
- `stream_window_bytes` 64 MiB and `connection_window_bytes` 128 MiB;
- the 1 MiB first window;
- BBR flags E/H/L/A/D on, and `T` off;
- ACK frequency on;
- padding off;
- timer slack as is;
- picoquic's Hystart start-up above 250 ms;
- 32 MiB socket buffers.

**Not proposed: initial cwnd 32** (B7). It moved t90 by 300 ms on one runner at 50 Mbit/s × 300 ms, and nothing else.

**A requirement for N7, not a default change:** `data.chunk_bytes_per_link` must be at least about 150 MB per link to cover 500 Mbit/s × 300 ms at 1% loss. Source: arithmetic (F25).

## Not measured, and why

- **Jumbo frames:** `PICOQUIC_MAX_PACKET_SIZE` 1536 is a compile-time buffer size. The slope is measured instead: 1,252-byte packets cost ~10% at 4–7 Gbit/s (A4), so a jumbo gain is likely.
- **10 Gbit/s:** the runners reached 4.1–7.2 Gbit/s unshaped on one link (8.0 with the 256 KiB quantum). The rows ran at the highest clean rate each runner gave, and the 10 Gbit/s arithmetic is in C8 and E7.
- **SACK range limit (B27):** compile-time and the same in raw picoquic; no patched build. Spurious retransmissions had a median of 1 per run at 500 Mbit/s × 300 ms × 1%, so likely not binding.
- **Small-state datagram resend (F19):** the bench sends no latest-only records.
- **Inbound many-to-one:** only the hub's outbound direction was run.
- **4 KiB and 64 KiB records:** analytic only (G3, G6). Events (64 B) and bulk records were measured.
- **Careful resume and the BDP frame (A21):** they need session tickets, which we don't store.
- **`Q 0.004` on one link below 524 Mbit/s:** not run; `Q 0.004` was dropped after wave 6.
- **The cap's stall behind fq_codel:** one link never finished in 5 of 20 runs. Only two receivers' logs are kept per run, so the stalled link and its state were not captured.
- **What remains of our extra queue once train mode matches plain picoquic** (R7 Q2): likely our receive path (3–4× the receivers' CPU) or our sender's per-send work (`plan_all`, the scheduler, staging); there is no switch for either. Four tests are proposed in R7 Q2: per-link BBR estimates and pacing, ACK bunching, more receiver cores, and events off.
- **Why GSO off removes the 32-peer queue** (R7 Q2): likely the sender's CPU limit (0.92 of a core on arm64); not isolated.
- **The event tail behind fq_codel** (worst link 60–400 ms at 32 peers): likely events dropped by CoDel inside the bulk's flow; not tested.
- **fq_codel at other rates and peer counts:** only 32 peers at 500 Mbit/s × 50 ms (R5) and the single-link rows (R6 B4) ran.
- **ECN on a path that clears or drops ECT(0):** not run. The switch does no RFC 9000 §13.4.2 validation.
- **picoquic's loss count against the bucket's drops:** answered in R7 Q3. They are real lost packets, which the bottleneck counts once per GSO send.
- **A bench that splits GSO trains before the bottleneck** (for example an ifb at the receiving veth): proposed, not built. Until then, the single-link rows at 500 Mbit/s × 300 ms behind fq_codel overstate the loss per CoDel drop about 13×.
- **Plain picoquic's 345 spurious losses per run on x64** at 500 Mbit/s × 300 ms on the FIFO (34 on arm64; ours 1): not examined.
- **Smoke-job singles** (R1's smoke job and 49767047696): not used for any verdict.
- **Round 8's open items:** see "Not measured in round 8, and why" in "Many peers: status". Among them: the product receiver layout (one stack holding every connection) behind fq_codel+ECN at 16 and 32 peers, against `raw_pp`, which would settle the cause of the fq_codel worst-link tail and the lone stalls.


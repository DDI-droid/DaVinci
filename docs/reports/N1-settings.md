# N1 settings audit

- **Branch:** `pi/N1-settings`, from `pi/N1` at `564c313`. Measurement only; it is never to be merged.
- **picoquic:** pinned at `bf761e1` (DDI-droid/picoquic `davinci/pad-initial`).
- **Commits:** all as DDI-droid.
  - Wave 1: `415db76`, `073eda1`, `c206589`, `6146b14`.
  - Wave 2: `9174551`.
  - Wave 3: `ade7c31`.
  - Wave 4: `58effa5`.
- **Runs:** all green, 5 repeats per row on x64 and arm64.

| Name used below | Run | Jobs |
|---|---|---|
| **R1** | 49745800853 | 29 |
| **R2** | 49746541584 | 20 |
| **R3** | 49747923583 | 10 |
| **R4** | 49760227241 | 10 |

The runs 49745189980, 49745427748 and 49745589245 were cancelled on purpose when rows were added.

A job is named by its group and runner; for example "R2 w2_lanmax" is the artifact `settings2-w2_lanmax-<arch>`.

**Reading the numbers:**

- A pair "a → b" is the median of 5 repeats: the setting as it is, then the candidate value.
- x64 comes first, arm64 second.
- **Moved** means the 5-repeat ranges [min, max] do not overlap. That is the flip rule.
- "Limiting" is said only where something moved.

## The answer

Eight settings limit the design somewhere in the range, by the flip rule. Two of them (train mode and our in-flight cap) are trade-offs, so turning them the other way costs something measurable too. Rapid start (`R`), already decided in D3, was confirmed. Every other setting in the inventory either never binds in the range or was measured and did not limit.

**Limiting, proven by a flip** (x64 / arm64 medians):

1. **Our in-flight cap being off (D3) when many peers share one bottleneck** (E2).
   - **32 peers, 500 Mbit/s × 50 ms:** events wait +55 to +80 ms at the median in all four runs. With the cap on, the median falls to +19 to +22 ms: R3 56.6 → 22.4 / 79.7 → 19.6, R4 75.9 → 22.3 / 75.0 → 19.3. The worst link's p99 goes from 85–126 to 22–24 ms. Goodput does not move.
   - **32 peers on a 1 Gbit/s LAN:** bucket drops go from 3,033 / 767 to 0, the worst p99 from 271 / 135 to 15 / 12 ms, and goodput rises 3.9% / 2.2%.
   - **The cap's own cost:**
     - one link at 50 Mbit/s × 150 ms: ev p99 +7.6 / +9.8 ms, and x64 ev p50 4.1 → 35.2 ms;
     - 8 peers: arm64 ev p50 1.8 → 12.2 ms;
     - an unshaped LAN with 32 peers: x64 goodput −17%.
2. **The stock kernel buffer limit, 212,992 B, when the node lacks CAP_NET_ADMIN** (E7, H1).
   - On an unshaped LAN at 4–7 Gbit/s, goodput fell 10.6% / 15.7% (R2) and 13.0% / 9.9% (R3), with 229–653 receive drops per run.
   - Nothing moved at 1 Gbit/s or at 500 Mbit/s.
3. **The 64 KiB cap on BBR's send quantum** on one link at 4–7 Gbit/s (C8).
   - 256 KiB gave +11.5% / +5.9% goodput.
   - Cost on arm64: +1.0 ms p50 and +1.8 ms p99 event delay.
4. **BBR's 1 ms send quantum with 32 peers** (C8). The sender's one thread is CPU-bound there.
   - 4 ms raised unshaped-LAN goodput 19% / 62% (R3) and 18% / 55% (R4).
   - Together with the cap: events +18 ms instead of +76 at 500 Mbit/s, CPU −15% / −21%, and arm64 unshaped-LAN goodput +39%.
   - Without the cap it costs +57 / +70 ms at 8 peers.
5. **The path MTU reset with picoquic's default PMTUD policy `basic`** (B4, A5, B3).
   - After burst drops, packets stay at 1,252–1,330 B for the rest of the connection.
   - `required` restores 1,471 B: goodput +9.2% / +4.6% and CPU −9% / −5%.
   - 3% random loss also resets the size (1,143–1,290 B); that case was not re-tested with `required`.
6. **picoquic's 10 ms `max_ack_delay` inside the loss timers** (B11).
   - A lone lost event on a 0.5 ms LAN waits 11.2 / 11.9 ms at p99; with 1 ms, 2.25 / 2.23 ms.
   - On 10 ms Wi-Fi the gain is only 2.4 / 2.9 ms.
   - Cost: 128–132 spurious retransmissions per run on the LAN; goodput and CPU unchanged.
7. **Train mode** (A1, a known cost). It costs 3.8–4.5% goodput at 50 Mbit/s, but turning it off made event delay and CPU worse everywhere at ≤150 ms. **Keep it.**
8. **Initial cwnd of 10 packets** (B7). Small: t90 1,510 → 1,210 ms on arm64 at 50 Mbit/s × 300 ms; x64's ranges touch, and 500 Mbit/s × 300 ms did not move.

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

- **Most of it is bottleneck queue built by picoquic's BBR, and our cap removes it.** Turning our cap on (`d3cap`, a stack setting) moved the event median from +55–80 to +19–22 ms and the bottleneck queue p99 from 82–93 to 23–30 ms, on both runners in R3 and R4, with goodput unchanged.
  - So the delay is in-flight data above the path's BDP, sitting in the bucket.
  - The in-flight per link is set by picoquic's BBR. With 32 flows and no loss or ECN (the 240 ms bucket never dropped), nothing else bounds their sum.
  - The 8-peer links show only a +1.7–16 ms median, so the effect grows with the number of flows.
- **The test's share is unattributed.** All 32 receivers run as 32 processes on 2 cores (25 µs/KiB each). The data cannot say whether their bunched ACKs inflate BBR's estimates, or whether they cause any of the +18–22 ms left with the cap on.
- **Not the per-link send unit:** `q4` alone moved the median only on arm64 (79.7 → 57.8 ms).

**2. PMTUD `required`: does it restore the packet size, and at what cost?**

- **Yes.** With both buffers clipped, packets went from 1,252 / 1,330 B (basic) to 1,471 / 1,471 B (required), and goodput 4,783 → 5,223 / 3,702 → 3,874 Mbit/s (R3 w3_lanmax, moved).
- **Cost: none measured.** On 7 groups without a reset, `pmtud_req` moved no goodput, event delay or CPU on either runner. The only move was one job's bucket drops (long500 arm64, 251 → 420).
- The drops themselves remain, so required recovers about half of the clip's loss.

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
| A1 | `picoquic_set_packet_train_mode` | on / off | The pacer releases a train only once the bucket holds min(bucket_max, 10 packet-times) | Always | picoquic.h:658; pacing.c:80–88; loop.cpp:177 | **L, a trade-off: keep it on.** With trains off, goodput at 50 Mbit/s rose 3.8–4.5% (moved). R1 figures: trains50 44.9 → 46.9 / 45.0 → 46.9; trains150 44.8 → 46.8 / 45.1 → 46.8; long50 44.3 → 46.2 / 44.4 → 46.1. **Turning trains off made events worse** (moved): trains150 ev p99 33.5 → 55.9 / 33.8 → 58.2; trains50 11.7 → 26.1 / 10.9 → 37.2; wifi100 ev p50 3.0 → 11.5 / 2.5 → 14.1; hub8 ev p50 2.5 → 48.9 / 1.7 → 47.4. CPU rose ×1.2–2.7 everywhere. At 200 Mbit/s × 150 ms it went the other way: trains cost events (arm64 ev p50 8.8 → 4.7 with trains off, moved; x64 not moved) and gained goodput (186 → 180 / 186 → 183 off, moved). |
| A2 | `picoquic_set_default_congestion_algorithm(_by_name/_ex)`, options | BBR, "" (D3: "R") / newreno | Start-up, re-probing, queue | Rapid start's quick re-probe after start-up | loop.cpp:167–175; bbr.c:493–610 | **L, known; already removed by D3's `R`.** Without R (row `rapid`, R1): trains200 ev p50 8.7 → 65.5 / 8.8 → 67.4 and goodput 186 → 182 / 186 → 181; long500 ev p50 3.7 → 149 / 3.8 → 137 (all moved). Not moved at 50 Mbit/s (trains50, trains150, long50, trains10). Earlier run: N1-queue 49718763938. X |
| A3 | `picoquic_set_max_data_control` | 128 MiB / 0 | Connection credit, sliding (re-granted at 3/4 used) | 128 MiB < 2–4 × BDP | loop.cpp:180; sender.c:3076–3082 | **N:** 134 MB / 18.75 MB = 7.2 × the largest BDP. **NM:** 512 MiB (`win256`, R1 long500, long500loss) moved no goodput: 443 → 444 / 447 → 446 and 385 → 395 / 397 → 393. |
| A4 | `picoquic_set_mtu_max` | 1500 / 0 (probe to 1440) | Largest packet 1472 B; no jumbo frames (B1) | A 9000-byte LAN | loop.cpp:181; sender.c:1270–1309 | **NM for 1500 itself:** path MTU discovery reaches 1,472 B on every clean row. **Packet-size slope**, from `mtu1280` (1,252 B) in R1: lanmax goodput 7,211 → 6,439 / 4,066 → 3,672 (−10.7%, not beyond the spread / −9.7%, moved); lan1g x64 945 → 936 (moved). Jumbo frames: U (B1), likely a gain at ≥4 Gbit/s. |
| A5 | `picoquic_set_default_pmtud_policy` | not called / basic | Whether 1472 B is re-reached after a reset (B4). Under basic, our callback streams leave `nb_bytes_queued` at 0, so a probe goes only when nothing waits | A transfer that loses its MTU | sender.c:1312–1352, 2711–2722; streams.c:412 | **L after a reset.** With clipped buffers (R3 w3_lanmax), basic leaves 1,252 / 1,330 B per packet. `required` restores 1,471 / 1,471 B and goodput 4,783 → 5,223 (+9.2%) / 3,702 → 3,874 (+4.6%), both moved. **Without a reset:** `pmtud_req` moved no goodput or event delay in R1 lan1g, lanmax, trains150, trains200, long500, long500loss or loss50. The only move was long500 arm64 bucket drops, 251 → 420. |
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
| B4 | `PICOQUIC_MTU_LOSS_THRESHOLD` and the timer reset | 10 | Path MTU back to 1252 after >10 full-size losses with no full-size ACK between, or after any PTO | Burst drops | loss_recovery.c:874–893; frames.c:3964–3969 | **L (seen directly):** in R2 w2_lanmax `sock208k_both`, repeat 0, payload per packet was 1,434 B until the receive drops, then 1,210 B to the end. Medians: R2 1,279 / 1,263 B; R3 1,252 / 1,330 B. Start-up overflow at 150 ms (`d3`, 271–806 drops) did not trigger it: 1,462 / 1,470 B. **Random loss of 3% does trigger it:** every row in R4 w4_lanloss and w4_wifiloss averaged 1,143–1,290 B per packet, against 1,449–1,459 B at 1% (R1, R2). Whether `required` restores that was not measured (likely; see A5). |
| B5 | `PICOQUIC_ENFORCED_INITIAL_MTU` | 1200 | Handshake padding | — | picoquic_internal.h:39 | **N** |
| B6 | `PICOQUIC_MIN_STREAM_DATA_FRAGMENT` | 512 | Smallest tail fragment | — | frames.c:2325 | **N:** at most 512 of 1,472 B, and only at a stream's end. |
| B7 | `PICOQUIC_CWIN_INITIAL` | 10 × 1536 | Start-up from 15 KB | Long paths | picoquic_internal.h:92 | **L on one runner, small.** `cwin32` (R1 long50, 50 Mbit/s × 300 ms): t90 1,500 → 1,210 ms (ranges touch) / 1,510 → 1,210 ms (moved). At 500 Mbit/s × 300 ms (long500): 2,460 → 2,060 / 2,100 → 1,720, not beyond the spread. Event delay and goodput did not move. |
| B8 | `PICOQUIC_CWIN_MINIMUM` | 2 × 1536 | Floor | — | picoquic_internal.h:93 | **N** |
| B9 | `PICOQUIC_INITIAL_RTT`, `INITIAL_RETRANSMIT_TIMER` | 250 ms | PTO before the first RTT sample | A lost Initial | picoquic_internal.h:55, 58 | **N** (handshake only) |
| B10 | `INITIAL_MAX_`, `LARGE_` and `MIN_RETRANSMIT_TIMER` | 1 s, 2 s, 50 ms | `MIN_` is never used | — | picoquic_internal.h:59–61 | **N** |
| B11 | PTO and RACK include the peer's `max_ack_delay` | TP 10 ms (`PICOQUIC_ACK_DELAY_MAX`) | A lone lost packet waits for a timer that includes +10 ms | A loss with nothing behind it (events between bursts) | timing.c:282–283; loss_recovery.c:575–590 | **L on a LAN; small on Wi-Fi.** In R4 (3% loss, 3,600 lone events, `--max-ack-delay-us 1000` against `tl_d3`): on a 1 Gbit/s × 0.5 ms LAN (w4_lanloss), a lost event's p99 delay fell from 11.2 / 11.9 to 2.25 / 2.23 ms (moved). On Wi-Fi at 100 Mbit/s × 10 ms (w4_wifiloss) it fell from 32.8 / 33.1 to 30.4 / 30.2 ms (moved); there the jitter term dominates (likely). Goodput and CPU did not move. Cost on the LAN: spurious retransmissions rose from 0–1 to 128–132 per run. |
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
| C8 | `Q<ratio>` `quantum_ratio` (0.001), and the 64 KiB cap on `send_quantum` | 1 ms of rate; cap 0x10000 | Burst per pacing release (≥2 MTU); bucket depth quantum/rate | Cap: >524 Mbit/s. Ratio: low per-link rates (many peers) | bbr.c:644, 1035–1051 | **L, two ways.** **(1) The 64 KiB cap at 4–7 Gbit/s on one link** (`q256k`, R1 lanmax): goodput 7,211 → 8,037 (+11.5%) / 4,066 → 4,304 (+5.9%), both moved. Cost on arm64: ev p50 0.46 → 1.44 and ev p99 1.10 → 2.94 ms (moved); x64 not moved. **(2) The 1 ms ratio with 32 peers** (`q4` = 4 ms, R3): unshaped LAN goodput 2,921 → 3,484 (+19%) / 2,038 → 3,304 (+62%) and CPU 2.73 → 2.31 / 4.00 → 2.47 µs/KiB; at 500 Mbit/s, arm64 363 → 401 (+10%, moved), x64 not moved. Cost at 8 peers, 500 Mbit/s: ev p50 16.1 → 73.3 / 1.8 → 72.1 (moved). **With the cap on as well** (`capq4`, R4), the 8-peer cost mostly goes: ev p50 13.5 → 15.5 / 1.9 → 16.3 ms (arm64 moved), against +57 / +70 without the cap. At 32 peers and 500 Mbit/s, ev p50 was 75.9 → 18.4 / 75.0 → 18.2 ms and CPU −15% / −21% (moved). On the unshaped LAN with 32 peers, goodput was 3,375 → 3,029 / 1,970 → 2,731 (x64 −10%, arm64 +39%, both moved) and worst p99 325 → 7.5 / 214 → 4.8 ms. |
| C9 | Start-up pacing and cwnd gains | 2.77 / 2.0 | Start-up overshoot | Buffer < ~1.77 × BDP | bbr.c:114–115 | **K:** start-up drops of 93–552 per run (N1-queue), and here 271–806 at 150 ms (R1 trains150, trains200). They do not trigger B4 (packets stay 1,462–1,470 B). |
| C10 | ProbeBW gains | 0.9 / 1.0 / 1.25 pacing, 2.25 cwnd | Probe-up queue | Each probe-up | bbr.c:122–129 | **N** on one link (the design target). Many flows: see E2. |
| C11 | `BBRRenoProbeRoundLimit` | 63 | Probe-up interval | Short RTT | bbr.c:130 | **N:** every ~21 ms at 1 Gbit/s × 0.5 ms; LAN ev p99 stayed 1.4–1.6 ms (R1 lan1g). |
| C12 | `BBRLongRttThreshold` | 250 ms | Above it, start-up is Hystart from 10 × 1536 × rtt/100 ms, exiting on RTT > min + min/4; ProbeRTT interval 100 × min_rtt; probe wait 8–12 × min_rtt | min_rtt > 250 ms | bbr.c:135, 1386, 1695, 2131–2228 | **NM: Hystart is the better choice here.** `longrtt` (BBR start-up at 300 ms, R1) was worse (moved): long50 t90 1,500 → 2,340 / 1,510 → 2,340 ms and goodput 44.3 → 43.5 / 44.4 → 43.7; long500 t90 2,460 → 3,410 / 2,100 → 3,400 and goodput 443 → 433 / 447 → 433; long500loss goodput 385 → 365 / 397 → 350. Its only gain was fewer bucket drops (long50 1,388 → 336 / 1,131 → 384). |
| C13 | `BBRMinRTTFilterLen`, ProbeRTT interval, duration, gain | 10 s, 5 s, 200 ms, 0.5 | ~2% of time at half in-flight | — | bbr.c:107–111 | **K/N:** a ProbeRTT share of 0 at 150 ms (N1-queue). |
| C14 | `BBRLossThresh` / `Beta` / `Headroom` / `StartupFullLossCnt` | 2% / 0.7 / 0.15 / 6 | Loss response | Loss > 2% per round | bbr.c:98–101 | **K:** at 1% our goodput is within 2–15% of raw picoquic's (R1 long500loss 385–397 against 404–412; loss50 24 against 27–28). `bbr_L` moved nothing (C4). |
| C15 | Floors, margins, ECN threshold, filter lengths, resume gains | 4 MSS, 1%, 5%, 0.2, … | — | — | bbr.c:96–137 | **N:** no ECN on our paths; resume unused (A21). |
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
| E2 | `inflight_cap`, `inflight_cap_factor` | true, 1.25 (D3: off) | In flight ≤ 1.25 × BDP | Many flows on one bottleneck; long RTT | transmit.cpp:12 | **L either way: a design decision.** **With many peers, cap off (D3) is limiting.** Cap on (`d3cap`, R3) at 32 peers, 500 Mbit/s × 50 ms: ev p50 56.6 → 22.4 / 79.7 → 19.6, worst p99 100 → 23.9 / 101 → 23.5, queue p99 87.5 → 29.6 / 92.8 → 29.4 ms; goodput not moved. At 32 peers on a 1 Gbit/s LAN: bucket drops 3,033 → 0 / 767 → 0, worst p99 271 → 14.9 / 135 → 12.2 ms, goodput 883 → 917 / 917 → 937 (all moved). At 8 peers: worst p99 39.9 → 13.7 / 20.4 → 12.9 (moved), but arm64 ev p50 1.8 → 12.2 (moved worse). **On one link at 150 ms, cap on costs** ev p99 33.5 → 41.1 / 33.8 → 43.6 (R1 trains150 `today`, moved). The ~36 ms allowance is also in N1-step1 49737317240. **R4 repeats it:** at 32 peers ev p50 75.9 → 22.3 / 75.0 → 19.3 ms and worst p99 126 → 24.2 / 85.2 → 22.1 ms. At 8 peers only the queue moved (p99 71.9 → 16.4 / 71.7 → 14.8 ms). On the unshaped LAN with 32 peers, the cap cost x64 goodput 3,375 → 2,816 (−17%, moved); arm64 1,970 → 1,650 did not move. |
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
| E13 | `gso`, `gro` | on, on | — | — | udp.cpp | **N** |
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
| H2 | GSO/GRO on the device | off on the bench veths, so the bucket sees real packets | — | — | run.py:79 | **N** (bench construction) |
| H3 | MTU 1500 vs jumbo | 1500 | (A4, B1) | | | Points to B1: **U** |
| H4 | UDP receive drops | counted in every run | Drops look like loss to BBR and trigger B4 | (E7) | settings.py | **L where E7 is clipped** (229–653 per run); **0 in every other run.** |
| H5 | Timer slack | 50 µs per thread | `epoll_pwait2` lateness | Bucket depth < slack | prctl(2) | **NM:** 1 ns (`slack1`, R1 lanmax, lan1g, hub8, hub32) moved no goodput or delay on arm64. x64 lanmax 7,211 → 7,578 moved, but `d3` sat below every other row on that runner: likely noise. x64 lan1g CPU rose 1.69 → 1.89. |
| H6 | UDP GSO segment limit | 64 KB per send | 44 × 1472 at most | — | kernel | Points to E12: **NM** |

### Counts

The inventory has 164 rows (E16, the audit-only fields, is not counted):

| Section | Rows |
|---|---|
| A, picoquic calls | 41 (A41 groups 36 entry points that size or time nothing) |
| B, constants and transport parameters | 44 |
| C, BBR | 16 |
| D, pacing | 5 |
| E, `QuicConfig` | 15 |
| F, stack constants | 29 |
| G, scheduler limits | 8 |
| H, OS | 6 |

17 rows point to another row and carry its verdict: A31, A36, B16, B25, B36, B40, D1, D2, E1, E3, E5, E9, F6, F8, F15, H3, H6. The other 147 rows have these final verdicts, counted by their first verdict:

| Verdict | Rows | Which |
|---|---|---|
| **L**, limiting by a flip | 13 | A1, A2, A5, B3, B4, B7, B11, C1, C8, E2, E7, H1, H4 |
| **NM**, measured, not limiting | 18 | A4, A6, A11, B13, B14, C2–C7, C12, E8, E12, F4, F13, F21, H5 |
| **N**, never binds in the range | 106 | the rest |
| **K**, a known cost from an earlier run | 7 | A8, A10, B41, C9, C13, C14, F22 |
| **U**, not measured, likely only | 3 | B1, B27, F19 |

The 13 L rows are nine distinct settings: the eight in the answer, plus rapid start, which D3 already removed. They are:

- our in-flight cap;
- the socket buffers under the stock kernel limit;
- BBR's send-quantum cap;
- BBR's send-quantum ratio;
- the PMTUD policy with the MTU reset;
- `max_ack_delay`;
- train mode;
- the initial cwnd;
- rapid start.

8 rows are also experiment flags (X): A2, A8, C1–C6.


## Part 3: the measurements

### Method

**The bench.** Each row runs between two network namespaces joined by veth.

- The link is shaped by netem (delay and jitter) with a token bucket below it (the rate).
- Loss, where used, is a random iptables drop.
- veth GSO/GRO is off, so the bucket sees real packets.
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


## Proposed default changes (for the user to decide; none applied to `pi/N1`)

One change per item. Gains and costs are medians, x64 / arm64, from the runs named.

| # | Setting | Current | Proposed | Measured gain | Measured cost | Source |
|---|---|---|---|---|---|---|
| 1 | Socket buffers on a node without CAP_NET_ADMIN (E7, H1) | Requests of 32 MiB receive and 8 MiB send, silently clipped to the stock `rmem_max`/`wmem_max` (212,992; 416 KiB granted) | Run the node with CAP_NET_ADMIN, so `SO_*BUFFORCE` works, or set `net.core.rmem_max` ≥ 32 MiB and `wmem_max` ≥ 8 MiB. Log a warning when the kernel grants less than asked; that warning is a new idea, because the clip is silent today | Unshaped LAN at 4–7 Gbit/s: +11.8% / +18.6% (R2 w2_lanmax, 5,123 → 5,730 / 4,443 → 5,268) and +14.9% / +10.9% (R3 w3_lanmax). No receive drops and no MTU reset | 40 MiB of socket memory per stack; nothing measured at 1 Gbit/s or below | The measurement |
| 2 | Path MTU discovery policy, `picoquic_set_default_pmtud_policy` (A5) | not called (`basic`) | `picoquic_pmtud_required` | After a reset: packets 1,252 / 1,330 → 1,471 B, goodput +9.2% / +4.6%, CPU −9% / −5% (R3 w3_lanmax) | None that moved goodput or event delay in 7 groups × 2 runners (R1). The only move was more bucket drops in one job (long500 arm64, 251 → 420) | picoquic's own setting; the measurement |
| 3 | `QuicConfig::inflight_cap` with many peers (E2) | off (D3) | On (factor 1.25) when the node has many links. This is a design decision: the same switch costs a single long link (see cost) | 32 peers, 500 Mbit/s × 50 ms: ev p50 75.9 → 22.3 / 75.0 → 19.3 and worst p99 126 → 24.2 / 85.2 → 22.1 ms (R4; R3 the same). 32 peers on a 1 Gbit/s LAN: bucket drops 3,033 / 767 → 0, worst p99 271 / 135 → 15 / 12 ms, goodput +3.9% / +2.2% (R3) | One link at 50 Mbit/s × 150 ms: ev p99 +7.6 / +9.8 ms and x64 ev p50 4.1 → 35.2 ms (R1 trains150 `today`). 8 peers: arm64 ev p50 1.8 → 12.2 ms (R3). 32 peers on an unshaped LAN: x64 goodput −17% (R4 w4_hub32max) | Our own setting; the measurement |
| 4 | BBR `quantum_ratio` (option `Q`), set with item 3 (C8) | 0.001 (1 ms of rate) | 0.004 (`RQ0.004:`), with the cap on | 32 peers: CPU −15% / −21% and ev p50 75.9 → 18.4 / 75.0 → 18.2 ms (R4 w4_hub32 `capq4`). Unshaped LAN, 32 peers: arm64 goodput +39% (1,970 → 2,731), x64 +7.5% against the cap alone (2,816 → 3,029), worst p99 325 / 214 → 7.5 / 4.8 ms | 8 peers: arm64 ev p50 1.9 → 16.3 ms (R4 w4_hub8). Without the cap it is much worse: +57 / +70 ms at 8 peers (R3 `q4`). Its effect on one link below 524 Mbit/s was not measured, so one more run is needed before it can be a default | picoquic's own option; the measurement |
| 5 | BBR send-quantum cap 0x10000 in bbr.c (C8), a one-line change in our picoquic fork | 64 KiB | 256 KiB | One link, unshaped LAN at 4–7 Gbit/s: +11.5% / +5.9% goodput (R1 lanmax `q256k`, 7,211 → 8,037 / 4,066 → 4,304), arm64 CPU −8% | arm64 events +1.0 ms p50 and +1.8 ms p99 on the LAN (0.46 → 1.44, 1.10 → 2.94); x64 events not moved. Not measured with many peers | The measurement; it needs a fork patch |
| 6 | TP `max_ack_delay`, set through `picoquic_set_default_tp` (B11) | 10 ms (`PICOQUIC_ACK_DELAY_MAX`) | 1 ms. It must stay ≥ `min_ack_delay` (1 ms) | A lone lost event on a 0.5 ms LAN: p99 11.2 / 11.9 → 2.25 / 2.23 ms. On Wi-Fi at 10 ms: 32.8 / 33.1 → 30.4 / 30.2 ms (R4) | LAN spurious retransmissions 0–1 → 128–132 per run (of about 1,800 losses). Goodput and CPU did not move. Only 1 ms was measured | picoquic's own transport parameter; the measurement |

**Kept as they are, because measured changes did not help:**

- train mode on (A1);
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
- **PMTUD `required` after a random-loss reset at 3%:** the reset was seen (B4), but `required` was not run there.
- **`Q 0.004` on one link below 524 Mbit/s:** only the hub rows ran it, so it is not yet a default candidate (item 4).
- **The hub's receivers:** all 32 run as processes on 2 cores. Their share of the 32-peer delay is unattributed (open item 1).
- **Smoke-job singles:** not used for any verdict.


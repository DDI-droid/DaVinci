# R11 network benchmark

This benchmark is invoked only by `.github/workflows/network-bench.yml` on `pi/R11`. It must never be built, run, or measured on the laptop. It uses GitHub-hosted Ubuntu loopback with `tc netem` and uploads pinned versions, raw logs, JSONL observations, and median summaries as a GitHub Actions artifact. Bounded packet captures used for one-way timing are deleted after successful analysis and retained only when parsing fails.

## Candidate matrix

- QUIC servers: MsQuic, ngtcp2, quiche, and Picoquic. A single pinned MsQuic `secnetperf` client drives the common QUICPerf `perf` ALPN against each server. ngtcp2 and quiche have benchmark-only adapters because their pinned releases do not ship a compatible QUICPerf server. This compares server stacks using the same client/workload, not isolated QUIC-core implementations. The QUICPerf Internet-Draft expired; it is a documented test protocol, not an RFC.
- Plain UDP echo is a lower-bound reference only. It has no encryption, reliable delivery, ordered stream, congestion control, or peer connectivity, so it is not a production candidate.
- All QUIC endpoints use CUBIC where the implementation exposes the setting. MsQuic runtime GSO/GRO and application event-loop differences remain part of the result; this is not a controlled offload-on/off study.

## Workloads and impairments

- Request/response: MsQuic SecNetPerf sends 512 bytes including its 8-byte response-length header, requests a 4,000-byte response (`-down:4kb` uses decimal kB), and runs 64 concurrent request streams over one persistent connection; each completed transaction uses a new bidirectional stream. Each run lasts three seconds. The output includes RPS and p50/p99 request-to-response RTT; those percentiles are not one-way latency.
- Throughput: three-second server-to-client QUICPerf transfer. Reported download throughput is application-level payload rate.
- QUIC one-way packet latency: tcpdump captures outgoing and incoming loopback UDP datagrams separately during each latency workload. The analyzer pairs identical datagrams by IP/UDP tuple and payload and reports direct p50/p99 transit time in each direction; it does not infer one-way latency by halving RTT. Captures are bounded to the first 4,000 packets per direction and record unmatched packets.
- Plain-UDP latency: 50 probes/s with 48-byte datagrams and `CLOCK_MONOTONIC_RAW` timestamps from two processes sharing the runner kernel clock. This reports direct client-to-server and server-to-client one-way p50/p99, RTT, and reply shortfall.
- Plain-UDP throughput: 1,200-byte echoed datagrams for three seconds. Offered, drained, and send-plus-drain wall rates are separate; zero replies are a valid measured result, not a harness error.
- Target RTTs: 0, 10, 50, and 150 ms. `tc netem` adds half the target RTT to each loopback egress direction. The clean 0-ms profile still installs a zero-delay root qdisc so packet counters are available; it does not intentionally add delay.
- Profiles: clean; 1-ms jitter + 0.1% random loss; 5-ms jitter + 1% random loss. No severe 64-kbit/s shaper is used in the cross-library handshake matrix: run #49115034678 showed that this shared loopback bottleneck prevented QUICPerf handshakes and made throughput output incomplete. A separate bounded-rate profile is reserved for the input-merge experiment.
- Each condition is repeated three times. Process CPU is measured as client-plus-server user/system CPU divided by the per-test `tc netem` egress packets processed (sent + dropped). This is reported as ns per qdisc packet across both directions, including retransmissions; GSO/GRO may affect the relation to physical wire packets, so interpret it as a runner-level CPU/packet metric, not implementation instruction count. CPU/packet is taken from the separate throughput workload so concurrent tcpdump capture does not enter its numerator.

## Input merging and interleaving measurements

The CI runner compares the actual `dv::input::Stream`/`encode` path with hover, axis, and motion samples kept distinct versus unsent records merged under its current policy. It generates a matched 240-Hz trace, flushes at 60 Hz, and keeps contact/key edge guards distinct. The far lossy profile is 150-ms RTT, 5-ms jitter, 1% loss, and a 128-kbit/s loopback rate cap. Results include generated, serialized, received, and superseded counts; exact encoded/application-stream bytes; and newest-sample age p50/p99 for each batch plus final newest-sample age.

A second CI workload sends a 256-MiB logical bulk record in bounded 64-KiB chunks on one QUIC stream while sending 64-byte timestamped events at 120 Hz on a separate stream of the same connection. It first measures a 10-second event-only baseline, then compares loaded p50/p99 and their baseline deltas at 150-ms RTT, 1-ms jitter, 0.1% loss, and 50-Mbit/s loopback shaping. It reports event count/gaps, bulk duration/goodput, and verifies the final CRC32C. Each profile has three paired repeats. Both workloads run only in GitHub CI; they are benchmark harnesses, not a production QUIC integration of DaVinci's current `Link`.

## Limitations

- Packet-capture transit latency is network datagram transit on loopback; it includes QUIC handshake/control packets as well as application data. The UDP timestamp workload independently calibrates the qdisc path. Neither is a real Wi-Fi/Internet measurement.
- The common client and CUBIC reduce workload differences, but TLS backends, server event loops, and batching/offload implementations remain part of each candidate result.
- Loopback cannot measure physical NIC offload, Wi-Fi airtime, routers, intercontinental routing, or half-world latency.
- The large-record/event and input-policy experiments exercise benchmark harness code over MsQuic; they do not validate the production `dv::sync::Link`, which remains the development TCP adapter.
- Compare three-run medians and inspect spreads/raw logs; a single low result does not establish a universal fastest implementation.
- The user decided direct QUIC/UDP only. A peer on a UDP-blocked network fails clearly; no relay, TCP/TLS wrapper, or tunnel is used.
- Input merge policy remains an open product decision. The benchmark reports both choices without silently selecting one.

No result in this README is valid until the corresponding GitHub Actions run succeeds and its artifact is inspected. The run links and measured numbers belong in `research/reports/R11.md`.

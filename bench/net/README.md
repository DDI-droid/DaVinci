# R11 network benchmark

This benchmark is deliberately invoked by `.github/workflows/network-bench.yml` on `pi/R11`; do not build, run, or measure it on the laptop. It uses the Linux runner's loopback interface with `tc netem` and uploads raw logs, the JSONL observations, and a median summary as a GitHub Actions artifact.

## What it compares

- Plain UDP echo is a lower-bound transport reference. It has no encryption, reliable delivery, ordered stream, congestion control, or connection setup; it is not a production candidate.
- MsQuic, LSQUIC, and Picoquic servers use their implementations of the QUIC Performance Test Protocol (`draft-banks-quic-performance`). The same MsQuic `secnetperf` client drives each server so the server library is the variable under test. MsQuic is also run as its own server/client pair. CUBIC is selected at both endpoints to control congestion control. The MsQuic Linux datapath probes `UDP_SEGMENT`/`UDP_GRO`; the LSQUIC server enables its `sendmmsg`/`recvmmsg` switches. These are different batching mechanisms, not a controlled offload-on/off comparison.
- ngtcp2 and quiche are surveyed in R11 but are not in this first common-protocol matrix: the pinned releases do not ship a compatible `perf` server executable. Adding them requires a reviewed adapter using the same workload, not substituting an unrelated HTTP/3 file-transfer test.

## Workloads and impairments

- Request/response: 512-byte request, 4-KiB response, one persistent QUIC stream, 3 seconds. `secnetperf` reports request/response latency percentiles and requests per second. These are **RTT-like transaction latencies**, not one-way measurements.
- Download throughput: 3-second server-to-client transfer using the QUICPerf workload.
- UDP latency: 50 probes/s with 48-byte datagrams and monotonic timestamps written by the two processes on the same runner. This reports actual client-to-server and server-to-client one-way p50/p99, plus RTT and reply shortfall. The two processes share the runner's kernel clock. The offered bidirectional traffic stays just under the 64-kbit/s stress profile, so calibration does not intentionally overload that link.
- UDP throughput: 1200-byte echoed datagrams for 3 seconds. This is a saturation test; under the rate-limited profile, reply shortfall includes packets still queued when the drain deadline expires, not just packet loss. The output distinguishes offered rate, drained bytes per send window, and average receive rate over the send-plus-drain wall interval.
- Target RTTs: 0, 10, 50, and 150 ms. `tc netem` adds half the target RTT to each egress direction. The 0-ms jitter/loss profiles still have nonzero observed tails; use the UDP timestamp results, not the label, as the realized path measurement.
- Profiles: clean; 1-ms jitter plus 0.1% random loss; and 5-ms jitter, 1% random loss, plus a 64-kbit/s qdisc rate limit. The rate-limited profile is a queue/retransmission stress case, not a claim about a typical access link or a measurement of the input merge policy. The qdisc is reset before every workload so queued packets from one run do not contaminate the next.
- Each condition is repeated three times. The runner reports client-plus-server process CPU time (user plus system, including process setup/teardown) divided by the host's `Udp: OutDatagrams` counter. That denominator includes both endpoints and retransmissions; this is a host-level process-CPU-per-UDP-datagram measure, not a per-library instruction count.

## Limitations

- `secnetperf` reports p50/p99 request/response latency. `half_p99_rtt_estimate_oneway_us` is only a rough symmetric-path estimate; it is not a measured one-way p99. The UDP probe provides measured one-way calibration but is not QUIC.
- Different TLS backends and sample-server event loops remain part of each candidate result. The shared client and CUBIC setting reduce two sources of variation but do not make server implementations identical; this is a server-stack comparison, not a QUIC-core-only benchmark.
- Loopback can exercise Linux software `UDP_SEGMENT`/`UDP_GRO` code paths when available, but it does not measure hardware NIC offload gains. It also does not exercise Wi-Fi, routers, kernel bypass, or Internet route selection, and cannot establish half-world latency.
- This matrix does not yet measure DaVinci's input-event merge policy. It tests transport behavior and exposes bandwidth/queue constraints; input policy remains a separate design question.
- The runner is noisy. Compare repeated medians and confidence spread, not a single lowest number. Raw logs and the exact library revisions are retained in the artifact.

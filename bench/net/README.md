# R11 network benchmark

The QUIC library comparison for DaVinci's network layer. It runs only through `.github/workflows/network-bench.yml` on branch `pi/R11` and must never be built, run or measured on a laptop. It uses GitHub-hosted Ubuntu loopback with `tc netem` and uploads pinned versions, raw logs, JSONL observations and median summaries as artifacts. The results, the run links and the recommendation are in `davinci-pi/research/reports/R11.md`.

## How it runs

- One job per target, on `ubuntu-24.04` (x64) and, for the four QUIC libraries, `ubuntu-24.04-arm` (arm64): `udp`, `msquic`, `picoquic`, `ngtcp2`, `quiche` and `input`. `ci.sh <target>` builds what the target needs and calls `run.py`.
- Mode `smoke` (the default on a push) runs two scenarios once with 16 MiB transfers. Mode `full` (a commit message containing `[full]`, or a manual dispatch with `mode=full`) runs every scenario three times with the 256 MiB transfer. A manual dispatch also takes `target` to run one job.
- Pinned: MsQuic v2.6.5, picoquic v2026.12.12 with picotls, ngtcp2 v1.26.0 on BoringSSL 0.20250807.0, quiche 0.30.1 on Rust 1.88.

## What is in this directory

- `run.py`: the runner, the netem profiles, the summaries.
- `perf_interleave.cpp`: MsQuic client that downloads one large stream while 64-byte events go out on their own streams, and reports the added event latency.
- `input_merge_bench.cpp`: MsQuic client and server that send the real `dv::input::Stream` and `encode` output, distinct against merged, and check that nothing was lost.
- `udp_netbench.cpp`: plain-UDP lower bound with direct one-way timestamps.
- `ngtcp2_perf_server.c`, `quiche_perf_server.rs`, `Cargo.toml`: small QUICPerf servers for ngtcp2 and quiche (single thread, one datagram per system call, optional `--policy events-first` and `--cc bbr`).
- `patch_stock_servers.py`: adds an environment-gated events-first stream priority to the stock MsQuic and picoquic servers.

## Workloads

- Request/response and download throughput: the MsQuic `secnetperf` client against each server, 0, 10, 50 and 150 ms round trip, profiles clean, 0.1% loss with 1 ms jitter, 1% loss with 5 ms jitter. Server CPU per KiB and per request is read from `/proc`.
- Events under a 256 MiB transfer at 150 ms: policies stock or fair against events-first, on a clean path, a 1% loss path and a 50 Mbit/s bottleneck, with CUBIC and with BBR.
- Input merge: three 240 Hz sources and an edge lane, 20 s traces, on a 150 ms lossy link with and without a 128 kbit/s cap and on a 50 ms link with the cap.

## Limitations

- Loopback with netem is not Wi-Fi, the Internet, a NIC with offloads, a GB10 or an iPad.
- netem applies loss per packet buffer, so senders that use UDP GSO see fewer, burstier loss events, and netem jitter reorders packets. Compare loss rows with that in mind.
- The ngtcp2 and quiche servers are plain adapters, so their CPU and throughput are lower bounds for those libraries.
- QUIC one-way latency is not measured directly except for the input-merge job; request/response round trips are reported.
- The user decided direct QUIC over UDP only. A network that blocks UDP fails and says so; no relay, TCP wrapper or tunnel is used.

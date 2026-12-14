# R11 same-library results (108 runs)

Cells: median (min-max) over the repeats. Delays are the echo round trip of a 64-byte event on the highest-priority stream, loaded minus baseline.

Loss method per run: none

### PAIRED: event round trip p50 / p99 while bulk runs, goodput, sender CPU per KiB [runs finished/runs] (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 10.5 / 15.2 ms, 2728 Mbit/s, 1.4 us/KiB [3/3] | 10.8 / 13.9 ms, 3698 Mbit/s, 1.5 us/KiB [3/3] | 11.1 / 15.4 ms, 3793 Mbit/s, 1.5 us/KiB [3/3] | 10.8 / 15.4 ms, 3371 Mbit/s, 1.5 us/KiB [3/3] | 10.2 / 11.1 ms, 2052 Mbit/s, 3.9 us/KiB [3/3] | 10.2 / 11.1 ms, 2163 Mbit/s, 3.7 us/KiB [3/3] |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 50.3 / 69.9 ms, 292 Mbit/s, 1.5 us/KiB [3/3] | 50.3 / 69.9 ms, 198 Mbit/s, 1.4 us/KiB [3/3] | 50.2 / 69.5 ms, 314 Mbit/s, 1.4 us/KiB [3/3] | 50.2 / 66.5 ms, 158 Mbit/s, 1.5 us/KiB [2/3] | 51.0 / 58.7 ms, 60 Mbit/s, 52.2 us/KiB [1/3] | 50.2 / 56.4 ms, 481 Mbit/s, 15.9 us/KiB [2/3] |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 150.1 / 208.7 ms, 21 Mbit/s, 5.9 us/KiB [0/3] | 150.1 / 210.7 ms, 18 Mbit/s, 5.1 us/KiB [0/3] | 150.1 / 208.7 ms, 24 Mbit/s, 4.2 us/KiB [0/3] | 150.2 / 205.3 ms, 27 Mbit/s, 3.8 us/KiB [0/3] | 151.9 / 172.0 ms, 7 Mbit/s, 398.4 us/KiB [1/3] | 150.2 / 195.7 ms, 581 Mbit/s, 11.9 us/KiB [3/3] |

### Added event delay p50 in ms (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 0.4 (0.3-0.5) | 0.6 (0.5-0.9) | 0.9 (0.6-7.0) | 0.7 (0.2-1.5) | 0.1 (0.1-0.3) | 0.1 (0.1-0.1) |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 0.1 (0.1-0.2) | 0.1 (0.0-0.2) | 0.1 (0.0-0.1) | 0.1 (0.0-0.1) | 0.9 (0.0-0.9) | 0.1 (0.0-0.8) |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) | 0.0 (0.0-0.0) | 0.0 (0.0-0.1) | 1.7 (0.2-1.8) | 0.1 (0.0-0.1) |

### Added event delay p99 in ms (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 4.9 (3.6-5.2) | 3.7 (3.7-5.3) | 5.2 (2.7-13.8) | 5.2 (1.6-17.9) | 0.9 (0.6-2.9) | 0.9 (0.8-2.2) |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 19.6 (18.7-22.6) | 19.7 (18.3-20.3) | 19.3 (15.2-20.3) | 16.3 (15.1-19.3) | 8.5 (5.7-8.9) | 6.2 (5.3-8.7) |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 58.5 (57.4-65.0) | 60.5 (55.1-61.0) | 58.5 (50.1-66.4) | 55.1 (55.0-61.6) | 21.8 (19.9-80.1) | 45.5 (38.3-50.4) |

### Added event delay pooled over repeats, p50 / p99 in ms (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 0.3 / 4.9 | 0.7 / 5.2 | 0.9 / 13.5 | 0.2 / 16.5 | 0.2 / 2.9 | 0.1 / 1.1 |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 0.1 / 19.7 | 0.1 / 19.5 | 0.1 / 17.8 | 0.1 / 15.2 | 0.8 / 8.6 | 0.6 / 8.4 |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 0.0 / 61.1 | 0.0 / 59.4 | 0.0 / 59.4 | 0.0 / 57.3 | 1.7 / 22.0 | 0.1 / 43.4 |

### Baseline event round trip p50 in ms (no bulk running) (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 10.1 (10.1-10.1) | 10.1 (10.1-10.1) | 10.1 (10.1-10.1) | 10.1 (10.1-10.1) | 10.1 (10.1-10.1) | 10.1 (10.1-10.1) |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 50.1 (50.1-50.1) | 50.1 (50.1-50.1) | 50.1 (50.1-50.1) | 50.1 (50.1-50.1) | 50.1 (50.1-50.1) | 50.1 (50.1-50.1) |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 150.1 (150.1-150.1) | 150.1 (150.1-150.1) | 150.1 (150.1-150.1) | 150.1 (150.1-150.1) | 150.1 (150.1-150.1) | 150.1 (150.1-150.1) |

### Event round trip while bulk runs, p50 / p99 in ms (absolute) (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 10.5 (10.4-10.6) / 15.2 (13.8-15.4) | 10.8 (10.6-11.0) / 13.9 (13.9-15.5) | 11.1 (10.7-17.1) / 15.4 (13.0-23.9) | 10.8 (10.3-11.6) / 15.4 (11.7-28.1) | 10.2 (10.2-10.4) / 11.1 (10.8-13.1) | 10.2 (10.2-10.2) / 11.1 (11.0-12.3) |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 50.3 (50.2-50.3) / 69.9 (68.9-72.9) | 50.3 (50.2-50.3) / 69.9 (68.5-70.5) | 50.2 (50.2-50.3) / 69.5 (65.4-70.4) | 50.2 (50.2-50.2) / 66.5 (65.3-69.5) | 51.0 (50.2-51.0) / 58.7 (55.9-59.0) | 50.2 (50.1-50.9) / 56.4 (55.5-58.8) |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 150.1 (150.1-150.1) / 208.7 (207.6-215.3) | 150.1 (150.1-150.1) / 210.7 (205.3-211.2) | 150.1 (150.1-150.2) / 208.7 (200.3-216.6) | 150.2 (150.1-150.2) / 205.3 (205.3-211.8) | 151.9 (150.3-152.0) / 172.0 (170.1-230.3) | 150.2 (150.2-150.3) / 195.7 (188.4-200.5) |

### Bulk goodput in Mbit/s (256 MiB transfer, capped by time on slow profiles) (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 2728 (2187-3151) [3/3 done] | 3698 (2838-3810) [3/3 done] | 3793 (3546-4225) [3/3 done] | 3371 (522-3838) [3/3 done] | 2052 (168-2156) [3/3 done] | 2163 (2066-2171) [3/3 done] |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 292 (72-847) [3/3 done] | 198 (91-624) [3/3 done] | 314 (152-423) [3/3 done] | 158 (52-232) [2/3 done] | 60 (50-541) [1/3 done] | 481 (55-946) [2/3 done] |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 21 (19-34) [0/3 done] | 18 (16-25) [0/3 done] | 24 (24-45) [0/3 done] | 27 (21-34) [0/3 done] | 7 (6-847) [1/3 done] | 581 (296-635) [3/3 done] |

### Receiver CPU in microseconds per KiB of bulk (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 1.86 (1.80-2.26) | 2.07 (2.00-2.17) | 2.02 (1.96-2.16) | 2.15 (1.68-2.16) | 3.52 (3.50-35.19) | 3.30 (3.26-3.48) |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 2.27 (2.05-3.16) | 2.16 (2.01-2.70) | 2.13 (2.12-2.36) | 2.24 (2.10-3.31) | 32.33 (9.78-35.25) | 13.84 (4.78-34.17) |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 7.67 (4.42-8.05) | 6.77 (6.75-7.75) | 5.42 (3.70-6.29) | 5.27 (4.12-6.25) | 120.06 (3.47-124.67) | 5.88 (5.56-16.23) |

### Sender CPU in microseconds per KiB of bulk (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 1.41 (1.25-1.56) | 1.51 (1.46-1.55) | 1.54 (1.49-1.72) | 1.50 (1.13-1.67) | 3.93 (3.73-26.35) | 3.74 (3.72-3.91) |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 1.46 (1.42-2.08) | 1.44 (1.35-1.82) | 1.43 (1.38-1.59) | 1.52 (1.41-2.19) | 52.24 (13.86-55.99) | 15.86 (7.92-53.12) |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 5.92 (2.99-6.25) | 5.05 (4.70-6.40) | 4.15 (2.59-4.97) | 3.76 (2.85-4.75) | 398.36 (8.53-435.34) | 11.86 (11.55-26.21) |

### UDP receive-buffer drops during the run (packets, whole host) (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) |

### Connection closes before the end of the run (arm64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.1 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 |
| reorderm_rtt50 [no-load RTT 50.1 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 |
| reorderm_rtt150 [no-load RTT 150.1 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 |

### PAIRED: event round trip p50 / p99 while bulk runs, goodput, sender CPU per KiB [runs finished/runs] (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 12.1 / 17.4 ms, 2790 Mbit/s, 2.6 us/KiB [3/3] | 12.2 / 34.8 ms, 2736 Mbit/s, 2.5 us/KiB [3/3] | 11.9 / 32.1 ms, 2694 Mbit/s, 2.5 us/KiB [3/3] | 11.8 / 16.1 ms, 2560 Mbit/s, 2.6 us/KiB [3/3] | 10.2 / 11.1 ms, 2379 Mbit/s, 3.3 us/KiB [3/3] | 10.2 / 12.0 ms, 2265 Mbit/s, 3.6 us/KiB [2/3] |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 50.4 / 69.3 ms, 156 Mbit/s, 3.8 us/KiB [3/3] | 50.4 / 67.4 ms, 83 Mbit/s, 4.9 us/KiB [2/3] | 50.4 / 66.0 ms, 168 Mbit/s, 3.7 us/KiB [2/3] | 50.4 / 72.3 ms, 391 Mbit/s, 3.1 us/KiB [3/3] | 50.2 / 57.2 ms, 652 Mbit/s, 11.6 us/KiB [3/3] | 51.0 / 59.1 ms, 49 Mbit/s, 62.3 us/KiB [1/3] |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 150.3 / 208.9 ms, 30 Mbit/s, 9.1 us/KiB [0/3] | 150.3 / 215.3 ms, 20 Mbit/s, 16.9 us/KiB [0/3] | 150.3 / 206.9 ms, 23 Mbit/s, 15.9 us/KiB [0/3] | 150.3 / 205.7 ms, 37 Mbit/s, 7.5 us/KiB [0/3] | 150.5 / 169.8 ms, 69 Mbit/s, 57.9 us/KiB [1/3] | 150.2 / 180.4 ms, 299 Mbit/s, 25.9 us/KiB [2/3] |

### Added event delay p50 in ms (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 1.9 (1.7-2.2) | 2.0 (0.7-2.0) | 1.6 (1.1-1.8) | 1.6 (0.6-5.5) | -0.1 (-0.1--0.1) | -0.1 (-0.1-0.2) |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 0.2 (0.1-0.4) | 0.1 (0.1-0.2) | 0.2 (0.0-0.3) | 0.2 (0.1-0.3) | 0.0 (-0.2-0.0) | 0.7 (-0.2-0.8) |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 0.1 (0.1-0.1) | 0.1 (0.0-0.3) | 0.0 (0.0-0.1) | 0.1 (0.0-0.2) | 0.2 (0.0-0.7) | -0.1 (-0.2-0.6) |

### Added event delay p99 in ms (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 7.1 (5.5-7.3) | 24.5 (11.6-28.3) | 21.8 (5.4-21.9) | 5.8 (3.9-42.8) | 0.5 (0.1-0.9) | 1.5 (0.7-2.8) |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 19.0 (17.2-25.4) | 17.1 (16.3-20.1) | 15.7 (15.2-20.4) | 22.0 (15.5-25.5) | 6.6 (5.2-7.5) | 8.5 (5.0-9.9) |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 58.6 (55.3-60.2) | 65.0 (64.1-68.4) | 56.5 (55.3-65.6) | 55.4 (54.4-55.5) | 19.3 (18.7-49.4) | 29.7 (24.2-34.4) |

### Added event delay pooled over repeats, p50 / p99 in ms (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 1.9 / 7.1 | 1.5 / 24.5 | 1.5 / 18.6 | 1.4 / 39.0 | -0.1 / 0.7 | 0.1 / 2.9 |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 0.1 / 19.1 | 0.2 / 18.1 | 0.0 / 15.7 | 0.2 / 19.0 | -0.1 / 6.8 | 0.7 / 9.0 |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 0.1 / 56.4 | 0.0 / 65.2 | 0.0 / 60.2 | 0.1 / 55.2 | 0.3 / 20.7 | 0.1 / 25.0 |

### Baseline event round trip p50 in ms (no bulk running) (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 10.2 (10.2-10.2) | 10.2 (10.2-10.2) | 10.2 (10.2-10.2) | 10.2 (10.2-10.2) | 10.3 (10.3-10.3) | 10.3 (10.3-10.3) |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 50.2 (50.2-50.2) | 50.2 (50.2-50.2) | 50.2 (50.2-50.3) | 50.2 (50.2-50.2) | 50.3 (50.2-50.3) | 50.3 (50.3-50.3) |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 150.2 (150.2-150.2) | 150.2 (150.2-150.3) | 150.2 (150.2-150.2) | 150.2 (150.2-150.2) | 150.3 (150.2-150.3) | 150.3 (150.3-150.3) |

### Event round trip while bulk runs, p50 / p99 in ms (absolute) (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 12.1 (12.0-12.4) / 17.4 (15.8-17.6) | 12.2 (10.9-12.3) / 34.8 (21.9-38.6) | 11.9 (11.3-12.0) / 32.1 (15.7-32.2) | 11.8 (10.8-15.7) / 16.1 (14.2-53.1) | 10.2 (10.2-10.2) / 11.1 (10.7-11.5) | 10.2 (10.2-10.5) / 12.0 (11.3-13.4) |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 50.4 (50.3-50.7) / 69.3 (67.5-75.7) | 50.4 (50.3-50.4) / 67.4 (66.6-70.5) | 50.4 (50.3-50.6) / 66.0 (65.5-70.7) | 50.4 (50.4-50.5) / 72.3 (65.8-75.8) | 50.2 (50.2-50.3) / 57.2 (55.8-58.0) | 51.0 (50.1-51.1) / 59.1 (55.5-60.4) |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 150.3 (150.3-150.4) / 208.9 (205.6-210.5) | 150.3 (150.3-150.5) / 215.3 (214.3-218.7) | 150.3 (150.3-150.4) / 206.9 (205.6-215.9) | 150.3 (150.3-150.4) / 205.7 (204.6-205.8) | 150.5 (150.2-151.0) / 169.8 (169.3-199.9) | 150.2 (150.1-150.9) / 180.4 (174.7-185.0) |

### Bulk goodput in Mbit/s (256 MiB transfer, capped by time on slow profiles) (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 2790 (2637-3004) [3/3 done] | 2736 (1962-2765) [3/3 done] | 2694 (2575-2935) [3/3 done] | 2560 (1841-2740) [3/3 done] | 2379 (2321-2397) [3/3 done] | 2265 (43-2416) [2/3 done] |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 156 (74-693) [3/3 done] | 83 (59-123) [2/3 done] | 168 (45-461) [2/3 done] | 391 (111-436) [3/3 done] | 652 (220-1161) [3/3 done] | 49 (42-504) [1/3 done] |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 30 (21-43) [0/3 done] | 20 (17-28) [0/3 done] | 23 (20-32) [0/3 done] | 37 (32-49) [0/3 done] | 69 (62-459) [1/3 done] | 299 (48-427) [2/3 done] |

### Receiver CPU in microseconds per KiB of bulk (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 3.24 (3.17-3.43) | 3.24 (3.10-3.52) | 3.09 (2.91-3.41) | 3.37 (3.29-3.78) | 3.01 (3.01-3.22) | 3.09 (2.93-114.80) |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 4.72 (3.97-7.03) | 6.08 (5.37-7.09) | 4.19 (3.48-12.23) | 4.39 (3.98-5.62) | 7.78 (3.95-15.61) | 29.37 (10.40-30.57) |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 10.12 (8.31-13.20) | 18.87 (9.94-22.03) | 16.71 (9.81-17.80) | 9.03 (7.98-9.80) | 30.22 (8.64-45.40) | 17.00 (9.18-43.02) |

### Sender CPU in microseconds per KiB of bulk (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 2.60 (2.43-2.79) | 2.50 (2.39-2.59) | 2.48 (2.41-2.65) | 2.58 (2.38-2.65) | 3.34 (3.31-3.38) | 3.57 (3.32-101.55) |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 3.83 (2.76-5.96) | 4.89 (4.28-5.68) | 3.69 (3.11-10.71) | 3.10 (2.93-4.18) | 11.58 (6.27-24.30) | 62.29 (15.17-77.53) |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 9.06 (7.22-11.92) | 16.94 (8.52-20.23) | 15.92 (9.43-16.19) | 7.45 (6.66-8.22) | 57.88 (15.44-75.03) | 25.94 (15.87-80.86) |

### UDP receive-buffer drops during the run (packets, whole host) (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) |

### Connection closes before the end of the run (x64)

| profile | msquic cubic capped pinned | msquic cubic pinned | msquic-tolerant cubic capped pinned | msquic-tolerant cubic pinned | picoquic cubic capped pinned | picoquic cubic pinned |
|---|---|---|---|---|---|---|
| reorderm_rtt10 [no-load RTT 10.2 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 |
| reorderm_rtt50 [no-load RTT 50.2 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 |
| reorderm_rtt150 [no-load RTT 150.2 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 |


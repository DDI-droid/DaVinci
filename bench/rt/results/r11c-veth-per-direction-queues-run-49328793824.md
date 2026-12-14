# R11 same-library results (374 runs)

Cells: median (min-max) over the repeats. Delays are the echo round trip of a 64-byte event on the highest-priority stream, loaded minus baseline.

Loss method per run: iptables-per-packet

### PAIRED: event round trip p50 / p99 while bulk runs, goodput, sender CPU per KiB [runs finished/runs] (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 11.1 / 19.5 ms, 4168 Mbit/s, 1.3 us/KiB [3/3] | - | 10.4 / 25.6 ms, 74 Mbit/s, 4.3 us/KiB [2/3] | - | 10.2 / 24.8 ms, 3112 Mbit/s, 1.6 us/KiB [3/3] | - | 10.5 / 25.6 ms, 78 Mbit/s, 2.5 us/KiB [3/3] | 10.5 / 25.4 ms, 98 Mbit/s, 38.5 us/KiB [3/3] | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 53.9 / 102.5 ms, 1062 Mbit/s, 1.2 us/KiB [3/3] | - | 50.7 / 124.2 ms, 16 Mbit/s, 14.2 us/KiB [0/3] | - | 50.6 / 160.8 ms, 1597 Mbit/s, 1.6 us/KiB [3/3] | - | 51.7 / 115.4 ms, 35 Mbit/s, 3.1 us/KiB [0/3] | 50.5 / 112.6 ms, 63 Mbit/s, 74.2 us/KiB [1/3] | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 12.9 / 27.5 ms, 4057 Mbit/s, 1.1 us/KiB [3/3] | 13.1 / 24.8 ms, 4002 Mbit/s, 1.1 us/KiB [3/3] | 12.1 / 29.8 ms, 61 Mbit/s, 5.1 us/KiB [0/3] | 12.1 / 30.1 ms, 59 Mbit/s, 5.0 us/KiB [0/3] | 12.4 / 26.8 ms, 2154 Mbit/s, 1.5 us/KiB [3/3] | 12.6 / 27.1 ms, 2961 Mbit/s, 1.6 us/KiB [3/3] | 12.8 / 31.3 ms, 70 Mbit/s, 2.6 us/KiB [1/3] | 12.8 / 31.3 ms, 70 Mbit/s, 2.6 us/KiB [0/3] | 11.9 / 29.3 ms, 83 Mbit/s, 47.3 us/KiB [3/3] | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 61.1 / 113.6 ms, 1053 Mbit/s, 1.1 us/KiB [3/3] | 60.4 / 138.1 ms, 1025 Mbit/s, 1.1 us/KiB [3/3] | 54.5 / 136.9 ms, 14 Mbit/s, 13.7 us/KiB [0/3] | 54.8 / 136.0 ms, 13 Mbit/s, 14.3 us/KiB [0/3] | 56.0 / 121.8 ms, 1608 Mbit/s, 1.7 us/KiB [3/3] | 55.9 / 140.3 ms, 1545 Mbit/s, 1.8 us/KiB [3/3] | 56.5 / 126.0 ms, 40 Mbit/s, 3.2 us/KiB [0/3] | 55.7 / 123.8 ms, 47 Mbit/s, 3.2 us/KiB [0/3] | 52.9 / 112.2 ms, 258 Mbit/s, 26.9 us/KiB [2/3] | 56.9 / 124.4 ms, 28 Mbit/s, 6.2 us/KiB [0/1] | 52.9 / 112.9 ms, 226 Mbit/s, 12.7 us/KiB [1/1] |
| rtt150_loss1 [no-load RTT 161.6 ms] | 192.3 / 401.3 ms, 358 Mbit/s, 1.3 us/KiB [3/3] | 199.5 / 337.9 ms, 351 Mbit/s, 1.3 us/KiB [3/3] | 172.2 / 387.4 ms, 4 Mbit/s, 31.4 us/KiB [0/3] | 175.7 / 395.6 ms, 4 Mbit/s, 32.9 us/KiB [0/3] | 166.5 / 430.1 ms, 708 Mbit/s, 1.5 us/KiB [3/3] | 165.1 / 327.5 ms, 720 Mbit/s, 1.5 us/KiB [3/3] | 168.0 / 358.6 ms, 63 Mbit/s, 3.6 us/KiB [1/3] | 165.9 / 336.3 ms, 50 Mbit/s, 3.6 us/KiB [0/3] | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 65.9 / 128.0 ms, 45 Mbit/s, 4.2 us/KiB [3/3] | 124.9 / 205.1 ms, 46 Mbit/s, 3.1 us/KiB [3/3] | 63.9 / 574.1 ms, 39 Mbit/s, 5.3 us/KiB [2/3] | 170.1 / 464.2 ms, 44 Mbit/s, 6.5 us/KiB [3/3] | 61.5 / 111.3 ms, 46 Mbit/s, 3.7 us/KiB [3/3] | 57.3 / 134.6 ms, 43 Mbit/s, 3.8 us/KiB [3/3] | 62.7 / 121.8 ms, 47 Mbit/s, 3.2 us/KiB [3/3] | 218.5 / 487.3 ms, 47 Mbit/s, 3.5 us/KiB [3/3] | 133.0 / 480.0 ms, 47 Mbit/s, 133.6 us/KiB [3/3] | 238.7 / 490.9 ms, 47 Mbit/s, 7.4 us/KiB [1/1] | 94.1 / 479.8 ms, 47 Mbit/s, 49.9 us/KiB [1/1] |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 268.0 / 529.0 ms, 44 Mbit/s, 4.4 us/KiB [3/3] | 339.0 / 587.7 ms, 45 Mbit/s, 3.2 us/KiB [3/3] | 178.7 / 382.0 ms, 37 Mbit/s, 6.3 us/KiB [2/3] | 165.6 / 398.6 ms, 30 Mbit/s, 7.9 us/KiB [0/3] | 253.8 / 569.2 ms, 45 Mbit/s, 4.0 us/KiB [3/3] | 264.0 / 611.4 ms, 46 Mbit/s, 3.9 us/KiB [3/3] | 259.1 / 534.2 ms, 46 Mbit/s, 3.7 us/KiB [3/3] | 284.3 / 601.0 ms, 47 Mbit/s, 3.7 us/KiB [3/3] | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 314.4 / 804.6 ms, 106 Mbit/s, 1.9 us/KiB [3/3] | 278.4 / 550.9 ms, 108 Mbit/s, 2.0 us/KiB [3/3] | 336.2 / 1110.8 ms, 0 Mbit/s, 285.8 us/KiB [0/3] | 340.6 / 1107.3 ms, 0 Mbit/s, 354.5 us/KiB [0/3] | 334.7 / 605.4 ms, 154 Mbit/s, 1.8 us/KiB [2/3] | 356.0 / 631.0 ms, 156 Mbit/s, 1.8 us/KiB [2/3] | 317.2 / 706.3 ms, 1 Mbit/s, 15.8 us/KiB [0/3] | 324.6 / 1236.2 ms, 1 Mbit/s, 14.4 us/KiB [0/3] | - | - | - |

### Bottleneck queue from tc backlog, median / max in ms, shaped profiles only (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | - | - | - | - | - | - | - | - | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | - | - | - | - | - | - | - | - | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | - | - | - | - | - | - | - | - | - | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | - | - | - | - | - | - | - | - | - | - | - |
| rtt150_loss1 [no-load RTT 161.6 ms] | - | - | - | - | - | - | - | - | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 17 / 66 ms, 0 tail drops | 69 / 88 ms, 0 tail drops | 17 / 576 ms, 0 tail drops | 105 / 2786 ms, 0 tail drops | 11 / 39 ms, 0 tail drops | 3 / 89 ms, 0 tail drops | 12 / 52 ms, 0 tail drops | 169 / 250 ms, 189 tail drops | 86 / 251 ms, 122 tail drops | 188 / 232 ms, 200 tail drops | 42 / 261 ms, 169 tail drops |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 115 / 230 ms, 0 tail drops | 183 / 266 ms, 0 tail drops | 19 / 2444 ms, 0 tail drops | 0 / 380 ms, 0 tail drops | 95 / 162 ms, 751 tail drops | 99 / 167 ms, 1309 tail drops | 105 / 308 ms, 387 tail drops | 132 / 312 ms, 838 tail drops | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | - | - | - | - | - | - | - | - | - | - | - |

### Added event delay p50 in ms (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 0.9 (0.7-1.0) | - | 0.2 (0.2-0.3) | - | 0.1 (0.1-0.2) | - | 0.5 (0.5-0.5) | 0.4 (0.4-0.6) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 3.6 (3.3-5.7) | - | 0.5 (0.4-0.5) | - | 0.5 (0.5-1.0) | - | 1.6 (0.8-2.7) | 0.5 (0.3-0.8) | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 0.8 (0.8-0.8) | 1.0 (0.6-1.2) | -0.0 (-0.0-0.0) | 0.0 (0.0-0.1) | 0.4 (0.3-0.6) | 0.7 (0.5-0.8) | 0.7 (0.5-0.8) | 0.8 (0.6-0.8) | 0.4 (0.3-0.5) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 7.4 (5.0-10.3) | 6.6 (6.5-10.8) | 0.8 (0.7-0.9) | 0.8 (0.1-1.1) | 2.2 (1.8-2.5) | 2.2 (1.4-2.6) | 2.5 (2.5-2.6) | 2.1 (1.8-5.4) | -0.1 (-0.4-1.4) | 3.2 | -0.1 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 26.8 (4.5-38.5) | 42.8 (-31.1-54.4) | 14.4 (7.1-16.1) | 1.7 (-0.4-20.2) | -3.2 (-41.0-34.3) | 5.3 (-0.6-23.9) | 4.8 (3.8-11.7) | 3.5 (-16.8-4.6) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 15.2 (14.0-16.9) | 74.3 (73.7-78.0) | 13.2 (9.0-15.4) | 119.4 (95.6-119.5) | 11.0 (9.4-12.0) | 6.9 (6.9-14.1) | 12.1 (10.3-14.0) | 168.0 (102.3-199.5) | 82.4 (82.2-126.6) | 188.1 | 43.5 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 115.2 (95.6-123.7) | 184.8 (174.8-192.9) | 25.6 (16.5-41.0) | 11.6 (8.9-13.2) | 98.4 (95.0-116.8) | 110.0 (107.7-110.1) | 104.9 (52.2-107.1) | 130.6 (123.8-141.2) | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 3.7 (-10.5-13.4) | -38.1 (-126.7--12.0) | 4.2 (1.7-13.1) | 11.0 (-16.8-55.6) | -77.3 (-89.6--8.5) | -63.5 (-64.8--61.3) | -91.7 (-106.2--66.7) | -60.4 (-129.3--54.8) | - | - | - |

### Added event delay p99 in ms (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | -3.3 (-5.9--2.7) | - | 0.3 (0.1-1.2) | - | -5.4 (-9.6--3.6) | - | -4.5 (-4.7--4.4) | -4.7 (-5.0--4.2) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | -32.0 (-37.7--1.9) | - | 16.7 (16.4-19.0) | - | 50.7 (10.5-62.0) | - | 5.3 (3.5-12.8) | 2.5 (0.6-11.1) | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | -2.5 (-4.3-2.7) | -5.1 (-5.5--2.7) | 0.8 (0.5-2.0) | 0.9 (0.7-1.3) | -11.3 (-12.3--8.5) | -7.8 (-14.3--6.4) | -4.1 (-10.3--2.7) | -3.4 (-4.8--1.9) | -5.2 (-14.8--0.4) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 0.8 (-10.3-4.6) | 25.3 (-14.7-28.5) | 23.2 (22.9-26.4) | 22.6 (12.9-23.2) | 0.2 (-43.0-2.7) | 3.0 (-9.5-18.4) | -0.6 (-21.7-7.3) | 3.4 (-51.0-4.5) | -2.7 (-11.1-12.9) | 6.2 | -1.1 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 71.5 (66.3-128.7) | 9.2 (-14.2-291.3) | 56.8 (40.5-90.9) | 58.8 (19.6-64.7) | 96.5 (-2.3-117.3) | 1.1 (-5.5-198.7) | 28.4 (6.4-76.6) | 8.8 (-19.8-9.7) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 34.5 (30.2-68.0) | 140.3 (134.5-147.6) | 517.9 (81.5-1118.1) | 372.5 (323.1-3358.8) | 53.1 (30.9-54.5) | 70.5 (37.4-77.4) | 24.2 (23.3-50.3) | 406.7 (322.2-430.0) | 383.0 (310.4-386.9) | 434.6 | 382.5 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 235.9 (203.2-248.5) | 267.8 (242.3-340.1) | 97.9 (42.7-2222.8) | 84.5 (41.8-392.6) | 371.8 (258.3-510.3) | 426.6 (152.0-822.7) | 268.2 (208.8-366.4) | 346.2 (304.1-435.2) | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 202.3 (131.9-292.2) | -45.6 (-294.0-281.8) | 468.5 (244.9-612.2) | 506.0 (244.8-547.7) | -95.7 (-224.1-71.4) | -144.6 (-359.9--20.3) | -89.2 (-99.0--30.3) | 440.1 (200.1-1422.0) | - | - | - |

### Added event delay pooled over repeats, p50 / p99 in ms (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 0.9 / -3.3 | - | 0.2 / 0.3 | - | 0.1 / -6.2 | - | 0.5 / -4.5 | 0.5 / -4.6 | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 4.3 / -16.9 | - | 0.5 / 16.9 | - | 0.7 / 50.6 | - | 1.7 / 6.7 | 0.4 / 5.0 | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 0.8 / -1.0 | 1.0 / -2.4 | -0.0 / 1.2 | 0.0 / 1.1 | 0.4 / -10.2 | 0.7 / -9.4 | 0.7 / -4.8 | 0.7 / -4.0 | 0.4 / -5.3 | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 7.2 / 1.3 | 7.7 / 23.0 | 0.8 / 23.5 | 0.7 / 19.8 | 2.0 / -5.7 | 2.0 / 14.3 | 2.5 / 1.7 | 2.8 / -22.0 | 0.8 / -2.1 | 3.2 / 6.2 | -0.1 / -1.1 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 31.7 / 95.6 | 39.3 / 170.3 | 12.5 / 63.8 | 16.1 / 60.7 | 6.7 / 89.3 | 4.7 / 142.0 | 7.6 / 35.2 | 3.4 / 5.1 | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 15.3 / 36.4 | 75.1 / 146.7 | 12.9 / 544.5 | 106.0 / 2709.6 | 10.9 / 54.5 | 7.7 / 48.6 | 12.0 / 29.7 | 153.3 / 398.7 | 89.1 / 373.9 | 188.1 / 434.6 | 43.5 / 382.5 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 113.7 / 227.7 | 183.5 / 284.9 | 30.5 / 1510.7 | 11.0 / 208.1 | 101.8 / 317.2 | 109.3 / 225.3 | 96.1 / 245.8 | 131.6 / 334.1 | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 2.8 / 216.7 | -58.4 / 45.0 | 7.3 / 403.6 | 6.3 / 462.6 | -13.5 / 51.1 | -34.6 / -322.0 | -88.2 / -85.6 | -81.6 / 795.3 | - | - | - |

### Baseline event round trip p50 in ms (no bulk running) (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 10.2 (10.2-10.2) | - | 10.3 (10.2-10.3) | - | 10.0 (10.0-10.0) | - | 10.0 (10.0-10.0) | 10.0 (10.0-10.0) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 50.2 (50.2-50.2) | - | 50.3 (50.3-50.3) | - | 50.0 (50.0-50.0) | - | 50.0 (50.0-50.0) | 50.0 (50.0-50.0) | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 12.1 (12.1-12.2) | 12.1 (12.1-12.2) | 12.2 (12.1-12.2) | 12.1 (12.0-12.1) | 11.8 (11.8-12.0) | 11.9 (11.9-12.1) | 12.2 (12.0-12.2) | 12.1 (12.0-12.1) | 11.5 (11.5-11.5) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 54.0 (53.6-54.1) | 53.8 (53.7-53.8) | 53.7 (53.7-53.7) | 54.0 (53.8-54.2) | 53.8 (53.6-54.0) | 53.7 (53.5-53.8) | 53.9 (53.8-54.0) | 53.6 (53.5-53.9) | 52.9 (52.8-53.2) | 53.7 | 53.0 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 162.1 (157.4-187.8) | 160.4 (156.6-225.1) | 157.6 (157.2-157.8) | 172.1 (156.7-176.2) | 168.4 (160.1-207.5) | 162.0 (159.7-163.7) | 161.3 (159.1-164.2) | 162.4 (159.9-183.9) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 50.7 (50.4-50.7) | 50.5 (50.4-50.6) | 50.7 (50.7-50.8) | 50.6 (50.4-50.8) | 50.5 (50.3-50.7) | 50.4 (50.4-50.8) | 50.7 (50.7-50.8) | 50.6 (50.5-50.6) | 50.6 (50.5-50.9) | 50.6 | 50.6 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 152.8 (152.3-153.5) | 154.2 (153.3-154.9) | 153.3 (153.2-154.0) | 154.0 (152.6-154.4) | 154.5 (154.4-155.4) | 154.0 (153.8-154.6) | 154.2 (154.0-154.2) | 153.7 (153.3-154.2) | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 312.4 (310.7-313.9) | 335.3 (316.5-341.3) | 332.0 (316.4-336.4) | 329.6 (262.6-358.2) | 409.9 (393.5-411.9) | 419.5 (401.6-456.5) | 392.5 (384.1-408.9) | 400.8 (379.4-404.8) | - | - | - |

### Event round trip while bulk runs, p50 / p99 in ms (absolute) (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 11.1 (11.0-11.2) / 19.5 (17.7-22.0) | - | 10.4 (10.4-10.5) / 25.6 (25.4-26.6) | - | 10.2 (10.1-10.2) / 24.8 (20.5-26.6) | - | 10.5 (10.5-10.6) / 25.6 (25.4-25.6) | 10.5 (10.4-10.6) / 25.4 (25.1-25.9) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 53.9 (53.5-55.9) / 102.5 (96.7-105.6) | - | 50.7 (50.7-50.7) / 124.2 (123.9-126.6) | - | 50.6 (50.6-51.1) / 160.8 (120.7-172.1) | - | 51.7 (50.8-52.8) / 115.4 (113.6-122.9) | 50.5 (50.3-50.8) / 112.6 (110.8-121.3) | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 12.9 (12.8-13.0) / 27.5 (23.8-30.9) | 13.1 (12.8-13.3) / 24.8 (22.6-26.6) | 12.1 (12.1-12.2) / 29.8 (29.7-31.6) | 12.1 (12.1-12.2) / 30.1 (29.5-30.2) | 12.4 (12.1-12.4) / 26.8 (24.7-27.6) | 12.6 (12.6-12.7) / 27.1 (21.1-29.3) | 12.8 (12.7-12.8) / 31.3 (29.8-31.5) | 12.8 (12.8-12.9) / 31.3 (30.7-32.3) | 11.9 (11.8-12.0) / 29.3 (29.3-29.8) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 61.1 (59.0-64.4) / 113.6 (103.6-135.8) | 60.4 (60.3-64.5) / 138.1 (99.5-141.3) | 54.5 (54.4-54.6) / 136.9 (134.9-139.4) | 54.8 (54.3-54.9) / 136.0 (127.7-136.7) | 56.0 (55.5-56.4) / 121.8 (120.2-123.2) | 55.9 (55.2-56.1) / 140.3 (121.5-147.1) | 56.5 (56.5-56.5) / 126.0 (121.9-127.7) | 55.7 (55.6-58.9) / 123.8 (122.1-127.7) | 52.9 (52.8-54.2) / 112.2 (112.1-116.4) | 56.9 / 124.4 | 52.9 / 112.9 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 192.3 (184.2-200.6) / 401.3 (396.5-456.9) | 199.5 (194.0-214.8) / 337.9 (321.5-622.7) | 172.2 (164.6-173.3) / 387.4 (386.4-420.0) | 175.7 (173.8-176.9) / 395.6 (386.0-410.2) | 166.5 (165.2-194.3) / 430.1 (328.7-453.1) | 165.1 (163.1-185.9) / 327.5 (326.4-533.4) | 168.0 (166.2-170.8) / 358.6 (335.0-402.1) | 165.9 (164.5-167.1) / 336.3 (334.7-337.4) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 65.9 (64.5-67.5) / 128.0 (124.7-131.4) | 124.9 (124.2-128.4) / 205.1 (196.6-211.0) | 63.9 (59.8-66.1) / 574.1 (163.1-1193.4) | 170.1 (146.1-170.2) / 464.2 (421.9-3458.4) | 61.5 (60.0-62.3) / 111.3 (109.7-115.7) | 57.3 (57.3-64.9) / 134.6 (127.1-143.0) | 62.7 (61.1-64.8) / 121.8 (115.2-131.2) | 218.5 (152.8-250.0) / 487.3 (378.7-509.9) | 133.0 (132.8-177.5) / 480.0 (368.0-486.9) | 238.7 / 490.9 | 94.1 / 479.8 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 268.0 (249.1-276.0) / 529.0 (504.5-538.2) | 339.0 (329.7-346.1) / 587.7 (552.2-635.1) | 178.7 (170.5-194.2) / 382.0 (355.7-2390.6) | 165.6 (163.3-165.8) / 398.6 (360.1-685.9) | 253.8 (249.3-271.3) / 569.2 (539.4-789.9) | 264.0 (261.4-264.7) / 611.4 (592.0-991.6) | 259.1 (206.5-261.0) / 534.2 (514.1-566.5) | 284.3 (278.0-294.5) / 601.0 (596.6-650.0) | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 314.4 (303.4-325.8) / 804.6 (724.0-864.0) | 278.4 (214.7-323.3) / 550.9 (498.3-867.2) | 336.2 (329.5-338.1) / 1110.8 (862.4-1120.9) | 340.6 (318.1-341.4) / 1107.3 (797.8-1152.4) | 334.7 (303.9-401.4) / 605.4 (529.4-776.7) | 356.0 (340.3-391.7) / 631.0 (545.5-804.5) | 317.2 (286.3-317.4) / 706.3 (692.1-717.7) | 324.6 (275.5-340.5) / 1236.2 (854.4-2227.5) | - | - | - |

### Bulk goodput in Mbit/s (256 MiB transfer, capped by time on slow profiles) (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 4168 (3956-4344) [3/3 done] | - | 74 (66-87) [2/3 done] | - | 3112 (2172-3167) [3/3 done] | - | 78 (75-79) [3/3 done] | 98 (83-110) [3/3 done] | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 1062 (1045-1068) [3/3 done] | - | 16 (13-18) [0/3 done] | - | 1597 (1329-1767) [3/3 done] | - | 35 (22-47) [0/3 done] | 63 (46-98) [1/3 done] | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 4057 (3997-4169) [3/3 done] | 4002 (3920-4097) [3/3 done] | 61 (57-66) [0/3 done] | 59 (57-62) [0/3 done] | 2154 (1343-2571) [3/3 done] | 2961 (2308-3340) [3/3 done] | 70 (65-78) [1/3 done] | 70 (63-70) [0/3 done] | 83 (80-104) [3/3 done] | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 1053 (995-1060) [3/3 done] | 1025 (1020-1057) [3/3 done] | 14 (13-15) [0/3 done] | 13 (12-15) [0/3 done] | 1608 (1568-1622) [3/3 done] | 1545 (1057-1556) [3/3 done] | 40 (39-43) [0/3 done] | 47 (13-47) [0/3 done] | 258 (27-1146) [2/3 done] | 28 [0/1 done] | 226 [1/1 done] |
| rtt150_loss1 [no-load RTT 161.6 ms] | 358 (341-387) [3/3 done] | 351 (319-380) [3/3 done] | 4 (4-5) [0/3 done] | 4 (4-4) [0/3 done] | 708 (654-719) [3/3 done] | 720 (715-721) [3/3 done] | 63 (9-74) [1/3 done] | 50 (48-55) [0/3 done] | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 45 (45-45) [3/3 done] | 46 (46-46) [3/3 done] | 39 (32-46) [2/3 done] | 44 (41-44) [3/3 done] | 46 (44-47) [3/3 done] | 43 (43-44) [3/3 done] | 47 (45-47) [3/3 done] | 47 (47-47) [3/3 done] | 47 (47-47) [3/3 done] | 47 [1/1 done] | 47 [1/1 done] |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 44 (43-44) [3/3 done] | 45 (44-45) [3/3 done] | 37 (30-38) [2/3 done] | 30 (29-30) [0/3 done] | 45 (45-45) [3/3 done] | 46 (45-46) [3/3 done] | 46 (46-47) [3/3 done] | 47 (47-47) [3/3 done] | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 106 (104-108) [3/3 done] | 108 (97-126) [3/3 done] | 0 (0-0) [0/3 done] | 0 (0-0) [0/3 done] | 154 (3-164) [2/3 done] | 156 (3-156) [2/3 done] | 1 (1-1) [0/3 done] | 1 (1-1) [0/3 done] | - | - | - |

### Receiver CPU in microseconds per KiB of bulk (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 1.30 (1.16-1.31) | - | 4.47 (3.78-5.03) | - | 1.51 (1.50-1.56) | - | 2.79 (2.74-2.80) | 12.54 (11.96-14.29) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 1.30 (1.19-1.37) | - | 14.39 (14.28-18.11) | - | 1.68 (1.65-1.74) | - | 3.29 (3.26-3.43) | 6.92 (5.00-9.85) | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 1.17 (1.09-1.17) | 1.16 (1.11-1.17) | 4.70 (4.41-6.10) | 5.03 (4.18-5.74) | 1.49 (1.45-1.49) | 1.46 (1.45-1.52) | 1.96 (1.90-2.01) | 1.97 (1.96-2.02) | 6.03 (4.76-6.86) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 1.21 (1.18-1.22) | 1.16 (1.15-1.19) | 11.69 (11.68-15.97) | 11.89 (11.10-17.72) | 1.59 (1.58-1.59) | 1.59 (1.59-1.60) | 1.99 (1.95-2.01) | 1.97 (1.93-2.83) | 1.42 (1.35-5.35) | 2.20 | 1.47 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 1.22 (1.19-1.26) | 1.29 (1.24-1.29) | 20.24 (19.73-26.10) | 19.02 (18.98-26.40) | 1.57 (1.54-1.57) | 1.64 (1.55-1.67) | 1.84 (1.79-3.12) | 1.91 (1.89-1.91) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 3.37 (3.30-3.55) | 2.61 (2.55-2.86) | 4.31 (3.67-6.69) | 6.49 (6.30-7.80) | 3.88 (3.84-4.02) | 3.98 (3.95-4.03) | 3.42 (3.40-3.44) | 3.67 (3.64-3.71) | 15.50 (14.96-15.72) | 3.79 | 15.29 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 3.47 (3.27-3.59) | 2.61 (2.59-2.71) | 5.88 (5.61-7.17) | 8.25 (7.80-8.60) | 4.08 (4.02-4.13) | 4.12 (4.07-4.12) | 3.92 (3.82-3.98) | 3.97 (3.94-3.99) | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 1.72 (1.63-1.77) | 1.66 (1.57-1.70) | 49.47 (44.19-55.25) | 52.14 (41.89-54.72) | 1.70 (1.68-4.40) | 1.74 (1.68-4.56) | 12.46 (9.86-12.81) | 10.24 (9.99-12.45) | - | - | - |

### Sender CPU in microseconds per KiB of bulk (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 1.32 (1.22-1.36) | - | 4.33 (4.02-5.15) | - | 1.58 (1.45-1.65) | - | 2.45 (2.42-2.48) | 38.50 (35.31-42.01) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 1.21 (1.20-1.21) | - | 14.20 (13.78-17.36) | - | 1.65 (1.51-1.65) | - | 3.15 (3.11-3.22) | 74.23 (51.08-120.33) | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 1.12 (1.10-1.13) | 1.12 (1.11-1.13) | 5.11 (4.64-5.99) | 5.05 (4.43-6.16) | 1.51 (1.45-1.53) | 1.64 (1.44-1.67) | 2.64 (2.64-2.67) | 2.63 (2.62-2.68) | 47.26 (36.32-50.75) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 1.14 (1.14-1.25) | 1.13 (1.12-1.25) | 13.66 (13.60-18.18) | 14.29 (13.12-21.58) | 1.68 (1.58-1.76) | 1.76 (1.60-1.82) | 3.17 (3.14-3.20) | 3.22 (3.19-3.36) | 26.89 (5.72-164.34) | 6.20 | 12.67 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 1.30 (1.21-1.37) | 1.27 (1.25-1.34) | 31.37 (28.32-45.70) | 32.88 (28.90-47.48) | 1.48 (1.44-1.51) | 1.49 (1.42-1.50) | 3.55 (3.03-4.31) | 3.58 (3.57-3.60) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 4.20 (4.15-4.54) | 3.13 (2.99-3.44) | 5.31 (4.69-7.07) | 6.50 (6.16-7.46) | 3.69 (3.67-3.75) | 3.84 (3.83-3.88) | 3.21 (3.16-3.26) | 3.48 (3.46-3.51) | 133.61 (131.06-135.13) | 7.43 | 49.90 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 4.40 (4.24-4.43) | 3.22 (3.16-3.31) | 6.27 (6.15-7.17) | 7.93 (7.50-8.67) | 3.97 (3.92-3.98) | 3.93 (3.92-3.95) | 3.74 (3.65-3.78) | 3.75 (3.71-3.76) | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 1.91 (1.82-2.19) | 1.98 (1.70-2.33) | 285.80 (274.32-303.47) | 354.54 (266.67-380.19) | 1.83 (1.65-7.28) | 1.81 (1.70-7.39) | 15.84 (13.63-16.89) | 14.43 (12.07-16.97) | - | - | - |

### UDP receive-buffer drops during the run (packets, whole host) (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 0 (0-0) | - | 0 (0-0) | - | 0 (0-0) | - | 0 (0-0) | 0 (0-0) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 0 (0-0) | - | 0 (0-0) | - | 11345 (6141-12863) | - | 0 (0-0) | 0 (0-0) | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 5133 (3142-6147) | 7058 (4876-7753) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 | 0 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 5838 (5359-13555) | 6688 (2801-11202) | 0 (0-0) | 0 (0-0) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 | 0 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | - | - | - |

### Connection closes before the end of the run (arm64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.0 ms] | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - |
| rtt50_loss1_j0 [no-load RTT 50.0 ms] | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - |
| rtt10_loss1 [no-load RTT 12.1 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 1 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 1 |
| rtt150_loss1 [no-load RTT 161.6 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - | - |
| shaped50_rtt50 [no-load RTT 50.6 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 1 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 1 |
| shaped50_rtt150 [no-load RTT 154.0 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - | - |
| heavy_rtt150 [no-load RTT 368.8 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - | - |

### PAIRED: event round trip p50 / p99 while bulk runs, goodput, sender CPU per KiB [runs finished/runs] (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 10.9 / 24.2 ms, 4347 Mbit/s, 1.2 us/KiB [3/3] | - | 10.3 / 26.4 ms, 73 Mbit/s, 3.0 us/KiB [2/3] | - | 10.6 / 25.6 ms, 1013 Mbit/s, 5.1 us/KiB [3/3] | - | 10.7 / 26.5 ms, 69 Mbit/s, 9.3 us/KiB [1/3] | 10.8 / 26.0 ms, 71 Mbit/s, 51.6 us/KiB [1/3] | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 56.8 / 120.4 ms, 1071 Mbit/s, 1.1 us/KiB [3/3] | - | 50.5 / 128.8 ms, 15 Mbit/s, 9.4 us/KiB [0/3] | - | 51.6 / 111.5 ms, 980 Mbit/s, 5.5 us/KiB [3/3] | - | 52.2 / 119.1 ms, 32 Mbit/s, 12.8 us/KiB [0/3] | 52.4 / 113.0 ms, 34 Mbit/s, 120.1 us/KiB [0/3] | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 12.7 / 25.1 ms, 3949 Mbit/s, 1.1 us/KiB [3/3] | 12.8 / 27.9 ms, 3948 Mbit/s, 1.2 us/KiB [3/3] | 12.0 / 28.9 ms, 72 Mbit/s, 3.1 us/KiB [2/3] | 12.0 / 28.2 ms, 76 Mbit/s, 3.0 us/KiB [2/3] | 12.7 / 26.4 ms, 1311 Mbit/s, 4.7 us/KiB [3/3] | 12.7 / 26.8 ms, 1302 Mbit/s, 4.7 us/KiB [3/3] | 12.9 / 31.9 ms, 56 Mbit/s, 9.1 us/KiB [0/3] | 12.9 / 32.5 ms, 62 Mbit/s, 9.1 us/KiB [1/3] | 12.0 / 29.6 ms, 77 Mbit/s, 48.6 us/KiB [2/3] | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 60.8 / 128.8 ms, 990 Mbit/s, 1.1 us/KiB [3/3] | 62.8 / 119.4 ms, 1027 Mbit/s, 1.1 us/KiB [3/3] | 54.3 / 132.6 ms, 15 Mbit/s, 10.5 us/KiB [0/3] | 54.6 / 139.9 ms, 12 Mbit/s, 11.9 us/KiB [0/3] | 55.8 / 154.6 ms, 863 Mbit/s, 4.8 us/KiB [3/3] | 55.9 / 131.5 ms, 999 Mbit/s, 4.9 us/KiB [3/3] | 57.2 / 130.9 ms, 32 Mbit/s, 10.9 us/KiB [0/3] | 56.5 / 125.0 ms, 45 Mbit/s, 11.0 us/KiB [0/3] | 55.1 / 124.0 ms, 45 Mbit/s, 107.8 us/KiB [0/3] | 56.8 / 123.5 ms, 27 Mbit/s, 23.6 us/KiB [0/1] | 57.1 / 126.8 ms, 13 Mbit/s, 89.5 us/KiB [0/1] |
| rtt150_loss1 [no-load RTT 170.6 ms] | 202.1 / 396.6 ms, 360 Mbit/s, 1.2 us/KiB [3/3] | 193.5 / 365.3 ms, 371 Mbit/s, 1.2 us/KiB [3/3] | 171.6 / 402.6 ms, 5 Mbit/s, 22.3 us/KiB [0/3] | 173.5 / 408.6 ms, 4 Mbit/s, 24.7 us/KiB [0/3] | 173.1 / 512.3 ms, 609 Mbit/s, 4.5 us/KiB [3/3] | 175.0 / 357.9 ms, 640 Mbit/s, 4.8 us/KiB [3/3] | 166.9 / 347.5 ms, 37 Mbit/s, 12.0 us/KiB [0/3] | 167.3 / 353.6 ms, 40 Mbit/s, 11.6 us/KiB [0/3] | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 66.0 / 126.9 ms, 45 Mbit/s, 3.2 us/KiB [3/3] | 123.4 / 186.2 ms, 46 Mbit/s, 2.6 us/KiB [3/3] | 66.3 / 361.3 ms, 43 Mbit/s, 3.8 us/KiB [3/3] | 101.8 / 259.1 ms, 40 Mbit/s, 4.7 us/KiB [3/3] | 60.9 / 113.0 ms, 45 Mbit/s, 16.0 us/KiB [3/3] | 57.2 / 121.4 ms, 43 Mbit/s, 16.7 us/KiB [3/3] | 64.6 / 129.9 ms, 47 Mbit/s, 12.6 us/KiB [3/3] | 172.0 / 429.2 ms, 47 Mbit/s, 14.3 us/KiB [3/3] | 155.8 / 480.3 ms, 47 Mbit/s, 135.0 us/KiB [3/3] | 219.8 / 490.4 ms, 47 Mbit/s, 30.1 us/KiB [1/1] | 180.7 / 431.6 ms, 47 Mbit/s, 61.2 us/KiB [1/1] |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 268.0 / 492.4 ms, 44 Mbit/s, 3.2 us/KiB [3/3] | 340.0 / 589.3 ms, 44 Mbit/s, 2.6 us/KiB [3/3] | 165.8 / 353.4 ms, 31 Mbit/s, 5.6 us/KiB [0/3] | 166.1 / 383.5 ms, 31 Mbit/s, 5.6 us/KiB [1/3] | 265.2 / 571.7 ms, 45 Mbit/s, 16.4 us/KiB [3/3] | 266.4 / 611.5 ms, 45 Mbit/s, 16.4 us/KiB [3/3] | 274.1 / 575.7 ms, 47 Mbit/s, 15.6 us/KiB [3/3] | 263.9 / 608.6 ms, 46 Mbit/s, 15.4 us/KiB [3/3] | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | 291.9 / 504.9 ms, 105 Mbit/s, 1.8 us/KiB [3/3] | 311.9 / 576.9 ms, 96 Mbit/s, 1.8 us/KiB [3/3] | 333.4 / 973.3 ms, 0 Mbit/s, 199.4 us/KiB [0/3] | 331.4 / 848.5 ms, 0 Mbit/s, 187.2 us/KiB [0/3] | 359.8 / 719.7 ms, 134 Mbit/s, 4.4 us/KiB [2/3] | 325.4 / 515.8 ms, 138 Mbit/s, 3.9 us/KiB [3/3] | 301.5 / 778.4 ms, 1 Mbit/s, 59.5 us/KiB [0/3] | 298.4 / 746.7 ms, 1 Mbit/s, 48.3 us/KiB [0/3] | - | - | - |

### Bottleneck queue from tc backlog, median / max in ms, shaped profiles only (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | - | - | - | - | - | - | - | - | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | - | - | - | - | - | - | - | - | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | - | - | - | - | - | - | - | - | - | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | - | - | - | - | - | - | - | - | - | - | - |
| rtt150_loss1 [no-load RTT 170.6 ms] | - | - | - | - | - | - | - | - | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 19 / 72 ms, 0 tail drops | 68 / 93 ms, 0 tail drops | 17 / 2300 ms, 0 tail drops | 53 / 240 ms, 0 tail drops | 10 / 75 ms, 0 tail drops | 3 / 91 ms, 0 tail drops | 14 / 66 ms, 0 tail drops | 121 / 231 ms, 48 tail drops | 102 / 249 ms, 198 tail drops | 170 / 234 ms, 111 tail drops | 130 / 246 ms, 169 tail drops |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 117 / 200 ms, 0 tail drops | 181 / 280 ms, 0 tail drops | 0 / 2331 ms, 0 tail drops | 0 / 2698 ms, 0 tail drops | 100 / 162 ms, 660 tail drops | 100 / 179 ms, 1271 tail drops | 114 / 202 ms, 271 tail drops | 109 / 178 ms, 193 tail drops | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | - | - | - | - | - | - | - | - | - | - | - |

### Added event delay p50 in ms (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 0.8 (0.5-0.8) | - | 0.2 (0.2-0.2) | - | 0.5 (0.4-0.5) | - | 0.6 (0.6-0.6) | 0.7 (0.5-0.7) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 6.6 (1.2-8.0) | - | 0.4 (0.3-0.4) | - | 1.5 (0.7-1.6) | - | 2.0 (1.5-2.3) | 2.3 (0.1-3.4) | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 0.7 (0.5-0.8) | 0.8 (0.6-0.9) | -0.0 (-0.1--0.0) | -0.0 (-0.1--0.0) | 0.7 (0.5-0.8) | 0.4 (0.4-0.8) | 0.8 (0.8-0.8) | 0.8 (0.6-0.8) | 0.4 (0.4-0.5) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 6.9 (6.8-8.7) | 9.0 (7.4-10.2) | 0.7 (0.0-0.7) | 1.0 (0.0-1.1) | 2.0 (1.6-3.9) | 2.3 (2.1-2.7) | 3.6 (3.1-4.0) | 2.7 (2.5-3.6) | 1.4 (0.7-3.9) | 2.9 | 3.6 |
| rtt150_loss1 [no-load RTT 170.6 ms] | 19.2 (-22.6-45.4) | 9.0 (-16.0-19.8) | 7.2 (-53.4-14.2) | 17.4 (12.0-17.6) | 4.9 (-10.9-11.2) | 14.5 (-4.4-22.2) | -3.5 (-49.1-7.1) | -5.6 (-15.5-8.6) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 15.6 (15.2-15.9) | 72.7 (71.3-74.9) | 15.7 (12.5-15.9) | 51.0 (48.8-69.2) | 9.8 (9.1-10.6) | 5.6 (5.3-41.3) | 13.4 (12.7-16.2) | 120.7 (116.2-173.4) | 105.5 (98.6-162.2) | 168.3 | 130.1 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 115.4 (112.0-117.5) | 186.4 (178.5-190.6) | 12.2 (9.9-33.8) | 12.7 (7.7-826.3) | 108.8 (99.2-110.2) | 111.3 (107.4-122.8) | 119.8 (100.1-120.0) | 108.5 (91.4-144.1) | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | -21.5 (-74.0--8.5) | -15.9 (-61.8-23.4) | -13.7 (-491.5-32.1) | -17.6 (-21.1--8.8) | -35.9 (-108.0--19.0) | -58.6 (-107.2-29.7) | -74.7 (-101.9--58.9) | -106.0 (-125.4--102.5) | - | - | - |

### Added event delay p99 in ms (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | -1.0 (-3.1-2.4) | - | 1.2 (0.4-2.6) | - | -4.8 (-14.6--4.6) | - | -3.5 (-3.8--1.4) | -4.7 (-13.8--4.2) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 1.9 (-14.1-17.1) | - | 21.4 (16.6-21.5) | - | 1.2 (-25.8-31.0) | - | -18.4 (-21.5-8.8) | 2.9 (1.4-9.7) | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | -2.9 (-6.5-0.3) | -1.4 (-2.2-2.3) | 0.4 (-0.3-0.6) | -0.2 (-0.4-1.4) | -9.9 (-11.5--6.9) | -8.1 (-9.6--7.6) | -1.9 (-5.5--1.2) | -5.1 (-8.4--1.7) | -3.8 (-5.1--3.1) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 15.7 (-8.3-25.7) | 5.4 (-7.7-30.8) | 20.5 (19.1-22.1) | 22.5 (6.4-27.1) | 32.8 (25.2-33.9) | 9.9 (-30.0-22.8) | 11.9 (8.0-24.2) | 4.1 (-30.5-16.3) | 3.0 (-27.1-6.7) | 6.0 | 11.1 |
| rtt150_loss1 [no-load RTT 170.6 ms] | -5.8 (-61.8-68.3) | 10.3 (-18.9-71.0) | 72.8 (-76.9-109.0) | 80.9 (80.6-81.6) | 163.5 (12.1-181.0) | 24.2 (12.5-48.2) | 14.7 (10.6-26.8) | -153.6 (-253.6-29.5) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 34.3 (30.1-67.6) | 112.8 (83.9-129.8) | 285.1 (14.1-2357.0) | 156.7 (155.5-205.8) | 52.8 (1.0-63.2) | 27.1 (23.4-86.7) | 68.3 (43.3-69.7) | 368.4 (332.1-370.3) | 423.3 (381.7-449.2) | 430.5 | 351.5 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 320.4 (184.8-356.9) | 312.6 (291.8-403.8) | 170.6 (35.1-2035.4) | 36.9 (-32.8-5156.7) | 255.7 (254.4-283.9) | 419.3 (307.4-500.2) | 405.6 (342.5-465.2) | 329.0 (241.6-447.5) | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | -55.8 (-101.8-191.4) | 91.5 (-124.4-148.7) | 349.0 (-714.1-399.0) | 95.4 (54.9-148.8) | -111.0 (-355.7-71.8) | -167.5 (-375.0-37.7) | 194.9 (-353.7-367.6) | -102.6 (-110.0-53.7) | - | - | - |

### Added event delay pooled over repeats, p50 / p99 in ms (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 0.7 / -2.6 | - | 0.2 / 1.3 | - | 0.4 / -4.8 | - | 0.6 / -3.9 | 0.6 / -4.3 | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 5.9 / 10.8 | - | 0.4 / 20.3 | - | 1.2 / 4.4 | - | 2.0 / -5.4 | 1.5 / 5.0 | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 0.7 / -1.4 | 0.8 / -0.6 | -0.0 / 0.2 | -0.0 / 0.3 | 0.7 / -9.8 | 0.5 / -9.4 | 0.8 / -4.1 | 0.8 / -5.3 | 0.4 / -4.4 | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 7.6 / 10.6 | 9.3 / 15.6 | 0.5 / 19.8 | 0.7 / 26.9 | 2.1 / 31.4 | 2.3 / 14.1 | 3.7 / 13.5 | 2.9 / 3.7 | 2.0 / 5.1 | 2.9 / 6.0 | 3.6 / 11.1 |
| rtt150_loss1 [no-load RTT 170.6 ms] | 34.0 / -46.2 | 0.3 / 21.2 | 8.3 / -6.7 | 16.1 / 79.8 | 6.3 / 160.7 | 14.9 / 28.5 | -0.4 / 14.9 | 4.2 / -215.8 | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 15.6 / 37.0 | 73.1 / 100.5 | 14.6 / 2014.0 | 56.3 / 182.3 | 9.8 / 22.6 | 9.5 / 47.8 | 14.0 / 69.4 | 121.8 / 360.6 | 141.4 / 425.9 | 168.3 / 430.5 | 130.1 / 351.5 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 114.9 / 222.6 | 184.9 / 301.5 | 12.9 / 1394.9 | 13.9 / 4721.6 | 105.8 / 259.4 | 115.3 / 330.2 | 112.6 / 336.8 | 121.6 / 326.1 | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | -36.6 / 83.7 | -19.9 / 43.8 | -20.1 / -733.8 | -16.0 / 67.2 | -33.1 / -148.8 | -43.9 / -278.8 | -77.3 / -221.3 | -106.0 / -108.2 | - | - | - |

### Baseline event round trip p50 in ms (no bulk running) (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 10.1 (10.1-10.1) | - | 10.1 (10.1-10.2) | - | 10.1 (10.1-10.1) | - | 10.1 (10.1-10.1) | 10.1 (10.1-10.1) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 50.1 (50.1-50.2) | - | 50.1 (50.1-50.2) | - | 50.1 (50.1-50.2) | - | 50.1 (50.1-50.1) | 50.1 (50.1-50.1) | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 12.0 (12.0-12.0) | 12.0 (12.0-12.1) | 12.0 (12.0-12.0) | 12.0 (12.0-12.0) | 12.1 (12.0-12.2) | 12.2 (12.1-12.3) | 12.1 (12.1-12.2) | 12.1 (12.1-12.2) | 11.6 (11.6-11.6) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 53.8 (53.8-53.9) | 53.9 (53.7-54.1) | 53.6 (53.6-54.3) | 53.8 (53.6-54.0) | 53.9 (53.8-54.3) | 53.7 (53.6-53.7) | 53.8 (53.6-54.1) | 53.6 (53.5-53.7) | 53.5 (53.3-53.7) | 53.9 | 53.5 |
| rtt150_loss1 [no-load RTT 170.6 ms] | 184.8 (156.7-212.8) | 175.9 (175.6-209.5) | 169.3 (156.8-225.0) | 156.8 (156.0-159.6) | 163.1 (161.9-189.0) | 175.0 (160.5-176.5) | 170.4 (159.4-219.8) | 170.8 (158.8-186.5) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 50.5 (50.4-50.5) | 50.5 (50.3-50.7) | 50.6 (50.5-50.7) | 50.7 (50.6-50.8) | 51.1 (51.0-51.5) | 51.3 (51.2-51.6) | 51.3 (51.0-51.3) | 51.3 (50.8-51.5) | 50.5 (50.4-50.6) | 51.6 | 50.5 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 152.7 (152.6-153.9) | 153.6 (152.7-154.9) | 153.0 (152.7-153.6) | 153.5 (153.4-154.0) | 155.1 (155.0-156.7) | 155.1 (154.8-155.7) | 154.7 (154.1-155.7) | 155.4 (155.2-156.2) | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | 313.4 (311.7-343.8) | 344.2 (288.5-347.6) | 350.9 (289.0-824.8) | 343.6 (340.3-349.0) | 417.1 (378.7-435.5) | 383.9 (338.0-419.7) | 367.1 (360.5-415.2) | 404.4 (375.6-443.5) | - | - | - |

### Event round trip while bulk runs, p50 / p99 in ms (absolute) (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 10.9 (10.7-11.0) / 24.2 (22.1-27.6) | - | 10.3 (10.3-10.4) / 26.4 (25.7-27.8) | - | 10.6 (10.5-10.6) / 25.6 (21.0-25.7) | - | 10.7 (10.7-10.7) / 26.5 (25.9-26.7) | 10.8 (10.6-10.8) / 26.0 (25.6-27.1) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 56.8 (51.3-58.2) / 120.4 (117.3-124.5) | - | 50.5 (50.5-50.5) / 128.8 (123.9-128.9) | - | 51.6 (50.9-51.7) / 111.5 (109.7-141.3) | - | 52.2 (51.6-52.4) / 119.1 (118.9-122.0) | 52.4 (50.3-53.5) / 113.0 (111.7-120.0) | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 12.7 (12.6-12.8) / 25.1 (22.3-28.3) | 12.8 (12.6-13.0) / 27.9 (25.0-31.0) | 12.0 (12.0-12.0) / 28.9 (28.2-29.0) | 12.0 (12.0-12.0) / 28.2 (28.1-29.3) | 12.7 (12.7-12.9) / 26.4 (23.9-29.3) | 12.7 (12.7-12.9) / 26.8 (26.3-28.7) | 12.9 (12.9-13.0) / 31.9 (31.2-32.4) | 12.9 (12.8-13.0) / 32.5 (31.0-32.7) | 12.0 (12.0-12.1) / 29.6 (29.2-30.0) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 60.8 (60.6-62.5) / 128.8 (105.8-139.2) | 62.8 (61.5-64.0) / 119.4 (105.7-143.8) | 54.3 (54.3-54.3) / 132.6 (132.6-136.0) | 54.6 (54.1-54.9) / 139.9 (136.6-149.6) | 55.8 (55.5-58.2) / 154.6 (149.3-155.9) | 55.9 (55.8-56.4) / 131.5 (131.3-140.3) | 57.2 (56.8-58.2) / 130.9 (127.5-142.2) | 56.5 (56.0-57.2) / 125.0 (120.6-132.9) | 55.1 (54.3-57.2) / 124.0 (119.0-128.6) | 56.8 / 123.5 | 57.1 / 126.8 |
| rtt150_loss1 [no-load RTT 170.6 ms] | 202.1 (190.2-204.0) / 396.6 (330.8-415.9) | 193.5 (184.5-195.6) / 365.3 (336.1-399.9) | 171.6 (171.0-176.5) / 402.6 (402.6-435.2) | 173.5 (171.6-174.2) / 408.6 (407.1-409.5) | 173.1 (168.0-178.1) / 512.3 (351.8-513.2) | 175.0 (170.6-198.7) / 357.9 (341.5-378.3) | 166.9 (166.5-170.6) / 347.5 (344.6-352.7) | 167.3 (165.2-170.9) / 353.6 (338.8-376.1) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 66.0 (65.7-66.4) / 126.9 (124.6-129.6) | 123.4 (121.7-125.4) / 186.2 (185.4-209.5) | 66.3 (63.1-66.6) / 361.3 (110.3-2441.6) | 101.8 (99.6-119.8) / 259.1 (237.6-306.8) | 60.9 (60.6-61.5) / 113.0 (112.3-151.7) | 57.2 (56.7-92.5) / 121.4 (118.3-190.3) | 64.6 (63.7-67.5) / 129.9 (128.4-133.4) | 172.0 (167.0-225.0) / 429.2 (422.9-468.5) | 155.8 (149.2-212.7) / 480.3 (467.0-505.8) | 219.8 / 490.4 | 180.7 / 431.6 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 268.0 (265.9-270.3) / 492.4 (488.2-522.0) | 340.0 (333.4-343.4) / 589.3 (570.8-629.5) | 165.8 (162.6-186.8) / 353.4 (339.6-2203.5) | 166.1 (161.2-980.4) / 383.5 (330.3-5476.1) | 265.2 (254.2-265.5) / 571.7 (538.0-573.4) | 266.4 (263.2-277.7) / 611.5 (589.4-804.4) | 274.1 (254.8-275.5) / 575.7 (512.2-764.7) | 263.9 (247.6-299.3) / 608.6 (528.4-737.2) | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | 291.9 (269.8-303.2) / 504.9 (481.0-745.4) | 311.9 (285.8-328.3) / 576.9 (503.7-659.1) | 333.4 (321.1-337.3) / 973.3 (844.4-984.4) | 331.4 (319.3-334.8) / 848.5 (716.5-914.2) | 359.8 (327.4-381.2) / 719.7 (584.8-798.8) | 325.4 (312.5-367.7) / 515.8 (474.0-672.0) | 301.5 (292.4-313.2) / 778.4 (760.6-991.1) | 298.4 (273.1-318.1) / 746.7 (711.4-749.4) | - | - | - |

### Bulk goodput in Mbit/s (256 MiB transfer, capped by time on slow profiles) (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 4347 (3908-4471) [3/3 done] | - | 73 (67-75) [2/3 done] | - | 1013 (992-1135) [3/3 done] | - | 69 (68-74) [1/3 done] | 71 (64-89) [1/3 done] | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 1071 (1013-1143) [3/3 done] | - | 15 (13-17) [0/3 done] | - | 980 (817-992) [3/3 done] | - | 32 (31-33) [0/3 done] | 34 (14-59) [0/3 done] | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 3949 (3718-4084) [3/3 done] | 3948 (3897-4284) [3/3 done] | 72 (69-73) [2/3 done] | 76 (63-76) [2/3 done] | 1311 (1284-1317) [3/3 done] | 1302 (1252-1313) [3/3 done] | 56 (51-62) [0/3 done] | 62 (61-74) [1/3 done] | 77 (70-85) [2/3 done] | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 990 (968-1028) [3/3 done] | 1027 (1013-1044) [3/3 done] | 15 (14-16) [0/3 done] | 12 (11-15) [0/3 done] | 863 (829-1026) [3/3 done] | 999 (850-1011) [3/3 done] | 32 (12-32) [0/3 done] | 45 (38-50) [0/3 done] | 45 (12-53) [0/3 done] | 27 [0/1 done] | 13 [0/1 done] |
| rtt150_loss1 [no-load RTT 170.6 ms] | 360 (346-363) [3/3 done] | 371 (358-378) [3/3 done] | 5 (4-5) [0/3 done] | 4 (4-4) [0/3 done] | 609 (559-616) [3/3 done] | 640 (600-658) [3/3 done] | 37 (24-42) [0/3 done] | 40 (35-43) [0/3 done] | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 45 (44-45) [3/3 done] | 46 (46-46) [3/3 done] | 43 (39-46) [3/3 done] | 40 (40-41) [3/3 done] | 45 (45-46) [3/3 done] | 43 (42-46) [3/3 done] | 47 (46-47) [3/3 done] | 47 (47-47) [3/3 done] | 47 (47-47) [3/3 done] | 47 [1/1 done] | 47 [1/1 done] |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 44 (44-44) [3/3 done] | 44 (44-44) [3/3 done] | 31 (27-35) [0/3 done] | 31 (25-36) [1/3 done] | 45 (45-45) [3/3 done] | 45 (45-46) [3/3 done] | 47 (47-47) [3/3 done] | 46 (46-47) [3/3 done] | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | 105 (105-118) [3/3 done] | 96 (95-101) [3/3 done] | 0 (0-0) [0/3 done] | 0 (0-0) [0/3 done] | 134 (13-151) [2/3 done] | 138 (133-163) [3/3 done] | 1 (1-1) [0/3 done] | 1 (1-1) [0/3 done] | - | - | - |

### Receiver CPU in microseconds per KiB of bulk (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 1.10 (1.10-1.31) | - | 3.23 (3.15-3.46) | - | 5.22 (5.14-5.25) | - | 9.55 (9.49-9.67) | 20.65 (18.63-20.90) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 1.11 (1.04-1.28) | - | 10.88 (9.80-12.23) | - | 5.45 (5.27-5.56) | - | 12.27 (11.91-12.47) | 17.97 (15.94-20.36) | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 1.05 (1.03-1.07) | 1.03 (0.89-1.10) | 3.24 (3.15-3.37) | 3.09 (3.09-3.50) | 4.77 (4.77-4.79) | 4.77 (4.71-4.79) | 6.31 (6.18-6.67) | 6.14 (5.88-6.17) | 9.65 (9.41-11.13) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 1.06 (1.01-1.07) | 0.99 (0.96-1.02) | 8.31 (8.25-9.14) | 9.64 (8.27-11.28) | 4.80 (4.79-4.90) | 4.86 (4.78-4.88) | 6.46 (6.30-8.93) | 5.75 (5.53-5.96) | 7.27 (6.26-13.32) | 7.19 | 13.37 |
| rtt150_loss1 [no-load RTT 170.6 ms] | 1.10 (1.06-1.14) | 1.14 (1.06-1.17) | 13.52 (12.57-14.65) | 14.00 (13.98-15.15) | 4.70 (4.67-4.73) | 4.72 (4.46-5.01) | 5.52 (5.20-6.44) | 5.38 (5.37-5.49) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 2.50 (2.48-2.64) | 1.91 (1.83-1.97) | 3.27 (3.05-3.29) | 5.51 (5.18-5.66) | 15.09 (15.01-15.29) | 15.81 (15.64-15.83) | 12.38 (12.24-12.49) | 13.79 (13.71-14.06) | 24.54 (24.12-24.69) | 15.59 | 26.13 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 2.48 (2.47-2.51) | 1.73 (1.58-1.86) | 5.93 (4.39-6.79) | 6.07 (3.94-7.39) | 15.52 (15.36-15.67) | 15.45 (15.29-15.51) | 14.75 (14.46-14.77) | 14.69 (14.63-15.51) | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | 1.53 (1.49-1.66) | 1.64 (1.63-1.72) | 39.53 (36.71-41.30) | 39.68 (30.95-43.73) | 4.31 (4.29-5.59) | 4.23 (4.10-4.38) | 29.76 (16.07-31.82) | 23.73 (22.05-25.57) | - | - | - |

### Sender CPU in microseconds per KiB of bulk (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 1.19 (1.19-1.22) | - | 2.96 (2.94-3.14) | - | 5.13 (5.06-5.21) | - | 9.28 (9.19-9.31) | 51.63 (43.09-53.69) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 1.09 (1.07-1.11) | - | 9.44 (8.94-11.13) | - | 5.45 (5.30-5.49) | - | 12.83 (12.47-13.01) | 120.11 (102.23-213.50) | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 1.09 (1.07-1.16) | 1.15 (1.02-1.20) | 3.10 (3.00-3.24) | 3.02 (2.93-3.48) | 4.69 (4.69-4.71) | 4.68 (4.59-4.69) | 9.12 (8.99-9.61) | 9.08 (9.03-9.24) | 48.63 (47.17-54.63) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 1.11 (1.07-1.14) | 1.06 (1.06-1.07) | 10.50 (9.83-10.67) | 11.90 (10.09-13.29) | 4.77 (4.76-5.21) | 4.88 (4.74-5.09) | 10.87 (10.73-11.99) | 10.98 (10.53-11.13) | 107.76 (80.66-220.13) | 23.61 | 89.47 |
| rtt150_loss1 [no-load RTT 170.6 ms] | 1.21 (1.18-1.22) | 1.20 (1.19-1.20) | 22.33 (20.93-26.55) | 24.70 (23.92-24.97) | 4.55 (4.45-4.65) | 4.76 (4.12-4.90) | 12.04 (11.94-12.63) | 11.56 (11.37-12.32) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 3.25 (3.22-3.32) | 2.62 (2.60-2.63) | 3.84 (3.53-3.90) | 4.73 (4.67-4.98) | 16.02 (16.01-16.14) | 16.67 (16.56-16.68) | 12.59 (12.41-12.76) | 14.32 (14.32-15.01) | 135.00 (134.49-137.84) | 30.10 | 61.20 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 3.22 (3.18-3.38) | 2.57 (2.40-2.58) | 5.62 (4.65-6.17) | 5.55 (4.32-6.81) | 16.44 (16.30-16.46) | 16.40 (16.39-16.48) | 15.59 (15.20-15.73) | 15.36 (15.34-16.53) | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | 1.78 (1.69-1.82) | 1.81 (1.80-1.85) | 199.38 (165.55-204.86) | 187.22 (132.98-211.72) | 4.43 (4.08-15.86) | 3.91 (3.65-4.76) | 59.54 (32.53-62.54) | 48.26 (40.47-51.84) | - | - | - |

### UDP receive-buffer drops during the run (packets, whole host) (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 0 (0-0) | - | 0 (0-0) | - | 0 (0-0) | - | 0 (0-0) | 0 (0-0) | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 0 (0-0) | - | 0 (0-0) | - | 0 (0-1610) | - | 0 (0-0) | 0 (0-0) | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-1232) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 | 0 |
| rtt150_loss1 [no-load RTT 170.6 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 5044 (2761-9808) | 2343 (202-11976) | 0 (0-0) | 0 (0-0) | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 | 0 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-0) | 0 (0-978) | 0 (0-0) | 0 (0-0) | - | - | - |

### Connection closes before the end of the run (x64)

| profile | msquic bbr capped pinned | msquic bbr pinned | msquic cubic capped pinned | msquic cubic pinned | picoquic bbr capped pinned | picoquic bbr pinned | picoquic cubic capped pinned | picoquic cubic pinned | picoquic-stock cubic pinned | picoquic-strace-select cubic pinned | picoquic-strace-stock cubic pinned |
|---|---|---|---|---|---|---|---|---|---|---|---|
| rtt10_loss1_j0 [no-load RTT 10.1 ms] | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - |
| rtt50_loss1_j0 [no-load RTT 50.1 ms] | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - |
| rtt10_loss1 [no-load RTT 12.0 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - |
| rtt50_loss1 [no-load RTT 53.7 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 1 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 1 |
| rtt150_loss1 [no-load RTT 170.6 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - | - |
| shaped50_rtt50 [no-load RTT 50.7 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 1 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 1 |
| shaped50_rtt150 [no-load RTT 154.4 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - | - |
| heavy_rtt150 [no-load RTT 355.7 ms] | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | 0 closed, 0 INTERNAL_ERROR, 0 no result / 3 | - | - | - |


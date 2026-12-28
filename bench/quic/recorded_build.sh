#!/usr/bin/env bash
# Builds quic_bench of the commit cpu_baselines.json names into recorded/build, for D4's comparison on one machine.
set -euo pipefail
head=$(python3 -c 'import json; print(json.load(open("bench/quic/cpu_baselines.json"))["head"])')
git fetch -q --depth 1 origin "$head"
git worktree add -q --detach recorded "$head"
git -C recorded submodule update -q --init --recursive --depth 1
# The code process was still called the board process at 5b958cc6.
cmake -S recorded -B recorded/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDV_BUILD_BENCH=ON -DDV_BUILD_TESTS=OFF -DDV_BUILD_NODE=OFF -DDV_BUILD_CODE_PROCESS=OFF -DDV_BUILD_BOARD_PROCESS=OFF -DDV_BUILD_QUIC=ON
cmake --build recorded/build --target quic_bench -- -k 0

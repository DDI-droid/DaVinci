#!/usr/bin/env bash
# Times group.cpp and world_set.cpp against the store of each folder given, by turns on one machine, and writes report.md.
set -euo pipefail
ROUNDS=${ROUNDS:-7}
versions=("$@")
mkdir -p out
for v in "${versions[@]}"; do
    # The walk is private and runs inside a step, so a clock goes into its own body.
    perl -0pi -e 's/\A/#include <chrono>\n/; s/void Library::update_subtree\(Id id\) \{/extern double g_walk_us;\ndouble g_walk_us = 0;\nstruct WalkClock {\n    std::chrono::steady_clock::time_point t = std::chrono::steady_clock::now();\n    ~WalkClock() { g_walk_us += std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count(); }\n};\n\nvoid Library::update_subtree(Id id) {\n    WalkClock clock;/' $v/core/src/lib/board.cpp
    grep -q "WalkClock clock;" $v/core/src/lib/board.cpp
    cp probe/bench/store_1/group.cpp $v/bench/ids/store_ids.cpp
    cp probe/bench/store_1/world_set.cpp $v/bench/ids/store_peak.cpp
    cmake -S $v -B $v/build -DCMAKE_BUILD_TYPE=Release -DDV_BUILD_BENCH=ON -DDV_BUILD_TESTS=OFF -DDV_BUILD_NODE=OFF
    cmake --build $v/build --target bench_store_ids bench_store_peak -j 4
done
for ((round = 0; round < ROUNDS; round++)); do
    for ((i = 0; i < ${#versions[@]}; i++)); do
        v=${versions[$(((i + round) % ${#versions[@]}))]}
        ./$v/build/bench/bench_store_ids > out/walk-$v-$round.txt
        ./$v/build/bench/bench_store_peak > out/set-$v-$round.txt
    done
done
python3 probe/bench/store_1/moves.py out "${versions[@]}" | tee report.md

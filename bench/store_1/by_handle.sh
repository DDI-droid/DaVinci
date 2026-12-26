#!/usr/bin/env bash
# Times bench/ids/store_ids.cpp by turns on one machine: main's with its rows by handle, the new store, and the branch with all five parts.
set -euo pipefail
mkdir -p out
python3 probe/bench/store_1/for_all_parts.py after/bench/ids/store_ids.cpp all/bench/ids/store_ids.cpp
for v in before after all; do
    cmake -S $v -B $v/build -DCMAKE_BUILD_TYPE=Release -DDV_BUILD_BENCH=ON -DDV_BUILD_TESTS=OFF -DDV_BUILD_NODE=OFF
    cmake --build $v/build --target bench_store_ids -j 4
done
for round in 0 1 2 3 4 5 6; do
    turns=(before after all)
    ((round % 2 == 0)) || turns=(all after before)
    for n in 100000 1000000; do
        for v in "${turns[@]}"; do ./$v/build/bench/bench_store_ids --n $n --sustain 0 > out/ids-$n-$v-$round.txt; done
    done
done
python3 probe/bench/store_1/by_handle.py out | tee report.md

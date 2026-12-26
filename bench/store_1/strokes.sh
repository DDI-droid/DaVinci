#!/usr/bin/env bash
# Times strokes.cpp against the store of each folder given, by turns on one machine, and writes report.md.
set -euo pipefail
ROUNDS=${ROUNDS:-7}
versions=("$@")
mkdir -p out
for ((round = 0; round < ROUNDS; round++)); do
    for ((i = 0; i < ${#versions[@]}; i++)); do
        v=${versions[$(((i + round) % ${#versions[@]}))]}
        ./$v/build/bench/bench_store_ids > out/stroke-$v-$round.txt
    done
done
python3 probe/bench/store_1/moves.py out "${versions[@]}" | tee report.md

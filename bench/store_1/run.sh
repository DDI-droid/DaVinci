#!/usr/bin/env bash
# Times the stores in ./before and ./after with one harness, by turns on one machine, and writes report.md.
set -euo pipefail
ROUNDS=${ROUNDS:-7}
case $(uname -m) in
    arm64 | aarch64) CXX=clang++ FLAGS="-O3 -mcpu=native -DNDEBUG -pthread" ;;
    *) CXX=g++ FLAGS="-O3 -march=native -DNDEBUG -pthread" ;;
esac
mkdir -p out
for v in before after; do
    objects=()
    for f in blake3 blake3_dispatch blake3_portable; do
        cc -O3 -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 -DBLAKE3_USE_NEON=0 -I$v/third_party/BLAKE3/c \
            -c $v/third_party/BLAKE3/c/$f.c -o out/$v-$f.o
        objects+=("out/$v-$f.o")
    done
    includes=(-Iprobe/bench/ecs -I$v/core/include -I$v/third_party/xxhash -I$v/third_party/BLAKE3/c -DXXH_INLINE_ALL)
    $CXX -std=c++20 $FLAGS "${includes[@]}" probe/bench/ecs/bench_store.cpp $v/core/src/{arena,store,world,payloads}.cpp "${objects[@]}" -o out/store-$v
    $CXX -std=c++20 $FLAGS -falign-functions=64 -falign-loops=64 "${includes[@]}" probe/bench/ecs/bench_store.cpp $v/core/src/{arena,store,world,payloads}.cpp "${objects[@]}" -o out/aligned-$v
    $CXX -std=c++20 $FLAGS "${includes[@]}" $v/bench/ecs/store_growth.cpp $v/core/src/{arena,store,world,payloads}.cpp "${objects[@]}" -o out/growth-$v
done
for ((round = 0; round < ROUNDS; round++)); do
    turns=(before after)
    ((round % 2 == 0)) || turns=(after before)
    for n in 8000 10000 12000 100000 1000000; do
        for v in "${turns[@]}"; do ./out/store-$v --mode main --n $n --frames 200 | tee out/main-$n-$v-$round.txt >/dev/null; done
    done
    # The same code with its loops placed alike, to tell what the store does from where the compiler put a loop.
    for v in "${turns[@]}"; do ./out/aligned-$v --mode main --n 10000 --frames 200 > out/aligned-10000-$v-$round.txt; done
    for v in "${turns[@]}"; do ./out/store-$v --mode tree --n 1000000 --frames 40 --depth 5 > out/tree-1000000-$v-$round.txt; done
    if ((round < 3)); then for v in "${turns[@]}"; do ./out/growth-$v > out/growth-$v-$round.txt; done; fi
done
python3 probe/bench/store_1/report.py out | tee report.md

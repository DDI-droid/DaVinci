#!/usr/bin/env bash
# Times the stores in ./before and ./after with one harness, by turns on one machine, and writes report.md. The argument says which rows.
set -euo pipefail
WHAT=$1 ROUNDS=${ROUNDS:-7}
case $(uname -m) in
    arm64 | aarch64) CXX=clang++ FLAGS="-O3 -mcpu=native -DNDEBUG -pthread" ;;
    *) CXX=g++ FLAGS="-O3 -march=native -DNDEBUG -pthread" ;;
esac
mkdir -p out
probe=probe/bench/store_2
for v in before after; do
    objects=()
    for f in blake3 blake3_dispatch blake3_portable; do
        cc -O3 -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 -DBLAKE3_USE_NEON=0 -I$v/third_party/BLAKE3/c \
            -c $v/third_party/BLAKE3/c/$f.c -o out/$v-$f.o
        objects+=("out/$v-$f.o")
    done
    for f in arena store world payloads; do
        $CXX -std=c++20 $FLAGS -I$v/core/include -I$v/third_party/xxhash -I$v/third_party/BLAKE3/c -DXXH_INLINE_ALL -c $v/core/src/$f.cpp -o out/$v-$f.o
        objects+=("out/$v-$f.o")
    done
    build() { $CXX -std=c++20 $FLAGS -I$probe/ecs -I$v/core/include -I$v/third_party/xxhash -I$v/third_party/BLAKE3/c -DXXH_INLINE_ALL "$1" "${objects[@]}" -o "$2-$v"; }
    build $probe/ecs/bench_store.cpp out/store
    build $probe/kinds.cpp out/kinds
    build $v/bench/ids/store_ids.cpp out/ids
    build $probe/lone_ids.cpp out/bytes
done
turns() { if (($1 % 2)); then echo after before; else echo before after; fi; }
for ((round = 0; round < ROUNDS; round++)); do
    if [ "$WHAT" = store ]; then
        for n in 8000 10000 12000 100000 1000000; do
            for v in $(turns $round); do ./out/store-$v --mode main --n $n --frames 200 > out/main-$n-$v-$round.txt; done
        done
        for v in $(turns $round); do ./out/store-$v --mode tree --n 1000000 --frames 40 --depth 5 > out/tree-1000000-$v-$round.txt; done
    fi
    if [ "$WHAT" = kinds ]; then
        for board in plain ink; do
            for n in 10000 100000 1000000; do
                for v in $(turns $round); do ./out/kinds-$v $n $board $((n > 500000 ? 12 : 60)) > out/$board-$n-$v-$round.txt; done
            done
        done
    fi
    if [ "$WHAT" = large ]; then
        for v in $(turns $round); do ./out/store-$v --mode main --n 1000000 --frames 100 > out/main-1000000-$v-$round.txt; done
        for board in plain ink; do
            for v in $(turns $round); do ./out/kinds-$v 1000000 $board 12 > out/$board-1000000-$v-$round.txt; done
        done
    fi
    if [ "$WHAT" = ids ]; then
        for n in 10000 100000 1000000; do
            for v in $(turns $round); do ./out/ids-$v --n $n --sustain 0 > out/ids-$n-$v-$round.txt; done
        done
    fi
done
python3 $probe/report.py out | tee report.md
if [ "$WHAT" = ids ] && [ "$(uname)" = Linux ]; then for v in before after; do echo "== $v"; ./out/bytes-$v; done | tee bytes.txt; fi

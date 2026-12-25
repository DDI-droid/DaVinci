#!/usr/bin/env bash
# Reads by id became slower between 4b7ea69 and a6fa7fc on Linux: is it the store, or the call the benchmark makes?
# Both stores with both calls in the whole benchmark, in turns on one machine; then where the time of one read goes.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
BEFORE=4b7ea69efc8c1f3983d10969f1b1956176e7ecf7
case $(uname -m) in
    arm64 | aarch64) NATIVE="-mcpu=native" ;;
    *) NATIVE="-march=native" ;;
esac
CXX=${CXX:-g++}
FLAGS="-std=c++20 -O3 $NATIVE -DNDEBUG -pthread -g -DXXH_INLINE_ALL -I$ROOT/third_party/xxhash -I$ROOT/third_party/BLAKE3/c"
mkdir -p build/bin build/obj build/reads
objects=()
for f in blake3 blake3_dispatch blake3_portable; do
    $CXX -x c -O3 -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 -DBLAKE3_USE_NEON=0 -c "$ROOT/third_party/BLAKE3/c/$f.c" -o "build/obj/$f.o"
    objects+=("build/obj/$f.o")
done

rm -rf build/reads/tree && git -C "$ROOT" worktree prune && git -C "$ROOT" worktree add -q --detach "$PWD/build/reads/tree" "$BEFORE"
with() { # store's tree, adapter's directory, source, program
    local tree=$1
    $CXX $FLAGS -I"$2" -I"$ROOT/bench/ecs" -I"$tree/core/include" "$3" "$tree"/core/src/{arena,store,world,payloads}.cpp "${objects[@]}" -o "build/bin/$4"
}
old_call() { sed -e 's/world->get<Transform>(id(ids\[i\]))->x/at<Transform>(id(ids[i]), cT)->x/' -e 's/for (Id c : world->kids(id(g))) sum += world->get<Transform>(c)->x/for (Id c : s->kids(id(g))) sum += at<Transform>(c, cT)->x/' "$1"; }
new_call() { sed -e 's/at<Transform>(id(ids\[i\]), cT)->x/world->get<Transform>(id(ids[i]))->x/' -e 's/for (Id c : s->kids(id(g))) sum += at<Transform>(c, cT)->x/for (Id c : world->kids(id(g))) sum += world->get<Transform>(c)->x/' "$1"; }
for store in before now; do
    tree=$ROOT
    [ $store = now ] || tree=$PWD/build/reads/tree
    for call in old new; do
        dir=build/reads/$store-$call
        mkdir -p "$dir"
        ${call}_call "$tree/bench/ecs/store_adapter.hpp" > "$dir/store_adapter.hpp"
        cp "$tree"/bench/ecs_rust/cpp/{store.cpp,checked.hpp} "$dir/"
        with "$tree" "$dir" "$dir/store.cpp" "store_$store-$call"
        echo "$store, $call call: $(grep -c 'world->get<Transform>(' "$dir/store_adapter.hpp") through World::get"
    done
done
with "$ROOT" "$ROOT/bench/ecs" "$ROOT/bench/ids/reads.cpp" reads

echo "machine: $(grep -m1 'model name' /proc/cpuinfo 2>/dev/null || sysctl -n machdep.cpu.brand_string)"
for round in 1 2 3; do
    for program in before-old before-new now-old now-new; do
        echo "round $round, store_$program"
        "build/bin/store_$program" --mode main --n 1000000 --frames 100 --depth 1 | grep -E "f_children|g_random|h_view|i_delta|e_create|k_events" || true
    done
done
for n in 10000 100000 1000000; do build/bin/reads $n; done

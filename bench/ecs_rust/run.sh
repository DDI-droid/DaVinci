#!/usr/bin/env bash
# Builds every contender with g++ and cargo alone, runs them by turns, and writes the tables. Usage:
#   ./run.sh                        1,000,000 for the main board and the trees; 1,000,000 and 10,000,000 for scale
#   ./run.sh 10000                  one small board for everything
#   ./run.sh 1000000 10000000       the first size is the main board and the trees; all sizes are scale boards
# ROUNDS (3), FRAMES (500) and SCALE_FRAMES (100) change the length; CONTENDERS picks some, e.g. "store bevy/batch".
# A contender ending in +huge gets huge pages from glibc (2.35 or newer); store+small does without the ones it asks for;
# store+clang is our store built by clang++, as rustc's code comes from LLVM too; store+old is it called as RUST-ECS-BENCH called it;
# store@<commit> is the store of that commit under this benchmark; store+shared is our store in an arena shared between processes, as a
# board on a node has it, and store+shared+collapse the same with its pages gathered into huge ones after the load.
# MODES picks from "main scale tree".
# Everything it downloads, builds and writes stays in ./build. The result is build/report.md, the raw output build/raw.txt.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
SIZES=("$@")
[ $# -gt 0 ] || SIZES=(1000000 10000000)
ROUNDS=${ROUNDS:-3}
FRAMES=${FRAMES:-500}
MODES=${MODES:-"main scale tree"}
SCALE_FRAMES=${SCALE_FRAMES:-100}
CONTENDERS=${CONTENDERS:-"store store+old prototype bevy/default bevy/batch bevy/commands hecs shipyard/default shipyard/list entt/default entt/group flecs/parent_imm_traits flecs/childof_imm arrays"}
CXX=${CXX:-g++}

mkdir -p build/bin build/obj build/deps build/tmp
BUILD=$PWD/build
export CARGO_HOME=$BUILD/cargo CARGO_TARGET_DIR=$BUILD/target TMPDIR=$BUILD/tmp
export RUSTFLAGS="-C target-cpu=native"

case $(uname -m) in
    arm64 | aarch64) NATIVE="-mcpu=native" ;;
    *) NATIVE="-march=native" ;;
esac
# As bench/CMakeLists.txt, with the names a profile shows.
FLAGS="-O3 $NATIVE -DNDEBUG -pthread -g"

fetch() { # name, repository, commit
    local dir=$BUILD/deps/$1
    [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)" = "$3" ] && [ -e "$dir/.git" ] && return
    git init -q "$dir"
    git -C "$dir" fetch -q --depth 1 "$2" "$3"
    git -C "$dir" checkout -q FETCH_HEAD
}

build() {
    fetch entt https://github.com/skypjack/entt.git b4e58bdd364ad72246c123a0c28538eab3252672
    fetch flecs https://github.com/SanderMertens/flecs.git 6566d4b7bdc597d0b74d5e0a4104d4ae6ac49402
    # The commits third_party/ pins; payloads.cpp needs BLAKE3, though nothing timed calls it, so its portable code does.
    fetch xxhash https://github.com/Cyan4973/xxHash.git e626a72bc2321cd320e953a0ccf1584cad60f363
    fetch blake3 https://github.com/BLAKE3-team/BLAKE3.git 3d2992d47ca48a023da9f20dd458d1dadc3ab895
    local blake3=$BUILD/deps/blake3/c objects=()
    local portable="-DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 -DBLAKE3_USE_NEON=0"
    for f in blake3 blake3_dispatch blake3_portable; do
        $CXX -x c -O3 $portable -I"$blake3" -c "$blake3/$f.c" -o "build/obj/$f.o"
        objects+=("build/obj/$f.o")
    done
    local includes=(-I"$ROOT/bench/ecs" -I"$ROOT/core/include" -I"$BUILD/deps/xxhash" -I"$blake3" -DXXH_INLINE_ALL)
    for f in arena store world payloads; do
        $CXX -std=c++20 $FLAGS "${includes[@]}" -c "$ROOT/core/src/$f.cpp" -o "build/obj/$f.o"
        objects+=("build/obj/$f.o")
    done
    $CXX -std=c++20 $FLAGS "${includes[@]}" cpp/store.cpp "${objects[@]}" -o build/bin/store
    $CXX -std=c++20 $FLAGS "${includes[@]}" -DOLD_CALLS cpp/store.cpp "${objects[@]}" -o build/bin/store_old
    if [[ " $CONTENDERS " == *" store+clang "* ]]; then
        clang++ -std=c++20 $FLAGS "${includes[@]}" cpp/store.cpp "$ROOT"/core/src/{arena,store,world,payloads}.cpp build/obj/blake3*.o -o build/bin/store_clang
    fi
    if [[ " $CONTENDERS " == *" store+shared"* ]]; then
        $CXX -std=c++20 $FLAGS "${includes[@]}" -DSHARED_ARENA cpp/store.cpp "${objects[@]}" -o build/bin/store_shared
        $CXX -std=c++20 $FLAGS "${includes[@]}" -DSHARED_ARENA -DCOLLAPSE cpp/store.cpp "${objects[@]}" -o build/bin/store_collapsed
    fi
    local contender at
    for contender in $CONTENDERS; do
        [[ $contender == store@* ]] || continue
        at=$BUILD/at/${contender#store@}
        [ -d "$at" ] || git worktree add -f --detach "$at" "${contender#store@}"
        $CXX -std=c++20 $FLAGS -I"$ROOT/bench/ecs" -I"$at/core/include" "${includes[@]:2}" cpp/store.cpp "$at"/core/src/{arena,store,world,payloads}.cpp \
            build/obj/blake3*.o -o "build/bin/$contender"
    done
    $CXX -std=c++20 $FLAGS "${includes[@]}" cpp/prototype.cpp -o build/bin/prototype
    $CXX -std=c++20 $FLAGS "${includes[@]}" cpp/arrays.cpp -o build/bin/arrays
    # EnTT's own ids hold 2^20 entities, so the 10M board gets its 64-bit ones.
    $CXX -std=c++20 $FLAGS "${includes[@]}" -I"$BUILD/deps/entt/single_include" cpp/entt.cpp -o build/bin/entt
    $CXX -std=c++20 $FLAGS "${includes[@]}" -I"$BUILD/deps/entt/single_include" -DENTT64 cpp/entt.cpp -o build/bin/entt64
    $CXX -x c -std=gnu99 $FLAGS -c "$BUILD/deps/flecs/distr/flecs.c" -o build/obj/flecs.o
    $CXX -std=c++20 $FLAGS "${includes[@]}" -I"$BUILD/deps/flecs/distr" cpp/flecs.cpp build/obj/flecs.o -o build/bin/flecs
    cargo build --release --locked
}

machine() {
    echo "machine: $(uname -srm)"
    if [ -r /proc/cpuinfo ]; then
        grep -m1 "model name" /proc/cpuinfo || true
        grep MemTotal /proc/meminfo
        echo "transparent huge pages: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo unknown)"
        echo "the same for shared memory: $(cat /sys/kernel/mm/transparent_hugepage/shmem_enabled 2>/dev/null || echo unknown)"
    else
        sysctl -n machdep.cpu.brand_string hw.memsize
    fi
    echo "commit: $(git rev-parse HEAD)"
    $CXX --version | head -1
    rustc --version
    grep -A1 -E '^name = "(bevy_ecs|hecs|shipyard)"$' Cargo.lock | grep -E 'name|version' | paste - -
    echo "EnTT 3.16.0, flecs 4.2.0"
}

program() { # contender, size -> program and variant
    local name=${1%%/*} variant=default
    [ "$name" = "$1" ] || variant=${1#*/}
    case $1 in
        *+huge) echo "env GLIBC_TUNABLES=glibc.malloc.hugetlb=1 $(program "${1%+huge}" "$2")" ;;
        *+small) echo "env DV_NO_HUGEPAGES=1 $(program "${1%+small}" "$2")" ;;
        bevy/* | hecs | shipyard/*) echo "$BUILD/target/release/rust_$name --variant $variant" ;;
        store+clang) echo "$BUILD/bin/store_clang --variant default" ;;
        store+old) echo "$BUILD/bin/store_old --variant default" ;;
        store+shared) echo "$BUILD/bin/store_shared --variant default" ;;
        store+shared+collapse) echo "$BUILD/bin/store_collapsed --variant default" ;;
        entt/*) echo "$BUILD/bin/entt$([ "$2" -le 1000000 ] || echo 64) --variant $variant" ;;
        *) echo "$BUILD/bin/$name --variant $variant" ;;
    esac
}

run() { # contender, mode, size, frames, depth
    echo "RUN $1 $2 $3 $5"
    $(program "$1" "$3") --mode "$2" --n "$3" --frames "$4" --depth "$5"
}

# Each round starts one contender further on, so nobody always runs first.
by_turns() { # round, then what run() takes after the contender
    local list=($CONTENDERS) round=$1 i
    shift
    for ((i = 0; i < ${#list[@]}; i++)); do
        run "${list[(i + round) % ${#list[@]}]}" "$@"
    done
}

build
{
    machine
    for ((round = 0; round < ROUNDS; round++)); do
        [[ $MODES != *main* ]] || by_turns "$round" main "${SIZES[0]}" "$FRAMES" 1
        [[ $MODES != *scale* ]] || for n in "${SIZES[@]}"; do by_turns "$round" scale "$n" "$SCALE_FRAMES" 1; done
        [[ $MODES != *tree* ]] || for depth in 1 5 10; do by_turns "$round" tree "${SIZES[0]}" "$SCALE_FRAMES" "$depth"; done
    done
} | tee build/raw.txt
{
    echo '```'
    sed '/^RUN /,$d' build/raw.txt
    echo '```'
    echo
    build/target/release/rust_report build/raw.txt
} > build/report.md
cat build/report.md

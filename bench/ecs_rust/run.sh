#!/usr/bin/env bash
# Builds every contender with g++ and cargo alone, runs them by turns, and writes the tables. Usage:
#   ./run.sh                        1,000,000 for the main board and the trees; 1,000,000 and 10,000,000 for scale
#   ./run.sh 10000                  one small board for everything
#   ./run.sh 1000000 10000000       the first size is the main board and the trees; all sizes are scale boards
# ROUNDS (3), FRAMES (500) and SCALE_FRAMES (100) change the length; CONTENDERS picks some, e.g. "store bevy/batch".
# A contender ending in +huge gets huge pages from glibc (2.35 or newer); store+small does without the ones it asks for.
# Everything it downloads, builds and writes stays in ./build. The result is build/report.md, the raw output build/raw.txt.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
SIZES=("$@")
[ $# -gt 0 ] || SIZES=(1000000 10000000)
ROUNDS=${ROUNDS:-3}
FRAMES=${FRAMES:-500}
SCALE_FRAMES=${SCALE_FRAMES:-100}
CONTENDERS=${CONTENDERS:-"store store/handles prototype bevy/default bevy/batch bevy/commands hecs shipyard/default shipyard/list"}
CXX=${CXX:-g++}

mkdir -p build/bin build/obj build/deps build/tmp
BUILD=$PWD/build
export CARGO_HOME=$BUILD/cargo CARGO_TARGET_DIR=$BUILD/target TMPDIR=$BUILD/tmp
export RUSTFLAGS="-C target-cpu=native"

case $(uname -m) in
    arm64 | aarch64) NATIVE="-mcpu=native" ;;
    *) NATIVE="-march=native" ;;
esac
# bench/CMakeLists.txt: -O3 -march=native -DNDEBUG, C++20 without extensions.
FLAGS="-O3 $NATIVE -DNDEBUG -pthread"

fetch() { # name, repository, commit
    local dir=$BUILD/deps/$1
    [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)" = "$3" ] && [ -e "$dir/.git" ] && return
    git init -q "$dir"
    git -C "$dir" fetch -q --depth 1 "$2" "$3"
    git -C "$dir" checkout -q FETCH_HEAD
}

build() {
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
    $CXX -std=c++20 $FLAGS "${includes[@]}" cpp/split.cpp "${objects[@]}" -o build/bin/split
    $CXX -std=c++20 $FLAGS "${includes[@]}" cpp/prototype.cpp -o build/bin/prototype
    cargo build --release --locked
}

machine() {
    echo "machine: $(uname -srm)"
    if [ -r /proc/cpuinfo ]; then
        grep -m1 "model name" /proc/cpuinfo || true
        grep MemTotal /proc/meminfo
        echo "transparent huge pages: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || echo unknown)"
    else
        sysctl -n machdep.cpu.brand_string hw.memsize
    fi
    echo "commit: $(git rev-parse HEAD)"
    $CXX --version | head -1
    rustc --version
    grep -A1 -E '^name = "(bevy_ecs|hecs|shipyard)"$' Cargo.lock | grep -E 'name|version' | paste - -
}

program() { # contender -> program and variant
    case $1 in
        *+huge) echo "env GLIBC_TUNABLES=glibc.malloc.hugetlb=1 $(program "${1%+huge}")" ;;
        *+small) echo "env DV_NO_HUGEPAGES=1 $(program "${1%+small}")" ;;
        bevy/* | shipyard/*) echo "$BUILD/target/release/rust_${1%%/*} --variant ${1#*/}" ;;
        hecs) echo "$BUILD/target/release/rust_hecs --variant default" ;;
        */*) echo "$BUILD/bin/${1%%/*} --variant ${1#*/}" ;;
        *) echo "$BUILD/bin/$1 --variant default" ;;
    esac
}

run() { # contender, mode, size, frames, depth
    echo "RUN $1 $2 $3 $5"
    $(program "$1") --mode "$2" --n "$3" --frames "$4" --depth "$5"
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
        by_turns "$round" main "${SIZES[0]}" "$FRAMES" 1
        for n in "${SIZES[@]}"; do by_turns "$round" scale "$n" "$SCALE_FRAMES" 1; done
        for depth in 1 5 10; do by_turns "$round" tree "${SIZES[0]}" "$SCALE_FRAMES" "$depth"; done
        "$BUILD/bin/split" --n "${SIZES[0]}" --frames "$SCALE_FRAMES"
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

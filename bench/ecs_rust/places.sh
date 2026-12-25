#!/usr/bin/env bash
# bench/ids/places.cpp, with the flags and objects of run.sh, which goes first.
set -euo pipefail
cd "$(dirname "$0")"
case $(uname -m) in
    arm64 | aarch64) NATIVE="-mcpu=native" ;;
    *) NATIVE="-march=native" ;;
esac
${CXX:-g++} -std=c++20 -O3 $NATIVE -DNDEBUG -pthread -DXXH_INLINE_ALL -I../../core/include -Ibuild/deps/xxhash -Ibuild/deps/blake3/c \
    ../ids/places.cpp build/obj/{arena,store,world,payloads,blake3,blake3_dispatch,blake3_portable}.o -o build/bin/places
echo "## From an id to its row"
echo
build/bin/places

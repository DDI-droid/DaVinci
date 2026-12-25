#!/usr/bin/env bash
# bench/ids/places.cpp alone, with run.sh's flags.
set -euo pipefail
cd "$(dirname "$0")"
case $(uname -m) in
    arm64 | aarch64) NATIVE="-mcpu=native" ;;
    *) NATIVE="-march=native" ;;
esac
mkdir -p build/bin
${CXX:-g++} -std=c++20 -O3 $NATIVE -DNDEBUG -pthread -I../../core/include ../ids/places.cpp -o build/bin/places
echo "## From an id to its row"
echo
build/bin/places

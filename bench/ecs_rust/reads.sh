#!/usr/bin/env bash
# bench/ids/reads.cpp with run.sh's flags: where the time of one read by id goes.
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../.. && pwd)
case $(uname -m) in
    arm64 | aarch64) NATIVE="-mcpu=native" ;;
    *) NATIVE="-march=native" ;;
esac
CXX=${CXX:-g++}
mkdir -p build/bin build/obj
objects=()
for f in blake3 blake3_dispatch blake3_portable; do
    $CXX -x c -O3 -DBLAKE3_NO_SSE2 -DBLAKE3_NO_SSE41 -DBLAKE3_NO_AVX2 -DBLAKE3_NO_AVX512 -DBLAKE3_USE_NEON=0 -c "$ROOT/third_party/BLAKE3/c/$f.c" -o "build/obj/$f.o"
    objects+=("build/obj/$f.o")
done
$CXX -std=c++20 -O3 $NATIVE -DNDEBUG -pthread -g -DXXH_INLINE_ALL -I"$ROOT/bench/ecs" -I"$ROOT/core/include" -I"$ROOT/third_party/xxhash" \
    -I"$ROOT/third_party/BLAKE3/c" "$ROOT/bench/ids/reads.cpp" "$ROOT"/core/src/{arena,store,world,payloads}.cpp "${objects[@]}" -o build/bin/reads
grep -m1 'model name' /proc/cpuinfo 2>/dev/null || sysctl -n machdep.cpu.brand_string
for n in 10000 100000 1000000 1000000; do build/bin/reads $n; done

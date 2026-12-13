#!/usr/bin/env bash
set -euo pipefail

ROOT=$(git rev-parse --show-toplevel)
WORK=${RUNNER_TEMP:?RUNNER_TEMP must be set}/r11-netbench
mkdir -p "$WORK"

MSQUIC_TAG=v2.6.5
PICOQUIC_TAG=v2026.12.12.f6d1596
PICOQUIC_PICOTLS_TAG=e446233b4100ebcdec60901c05bfb7f4cd369c5d
LSQUIC_TAG=v4.13.0
BORINGSSL_TAG=0.20250807.0

printf 'msquic=%s\npicoquic=%s\npicotls=%s\nlsquic=%s\nboringssl=%s\n' \
    "$MSQUIC_TAG" "$PICOQUIC_TAG" "$PICOQUIC_PICOTLS_TAG" "$LSQUIC_TAG" "$BORINGSSL_TAG" \
    > "$WORK/versions.txt"

g++ -std=c++20 -O3 -DNDEBUG -Wall -Wextra -Wpedantic \
    "$ROOT/bench/net/udp_netbench.cpp" -o "$WORK/udp_netbench"

printf '%s\n' 'Building MsQuic SecNetPerf client and server'
git clone --depth 1 --branch "$MSQUIC_TAG" --recurse-submodules \
    https://github.com/microsoft/msquic.git "$WORK/msquic"
cmake -S "$WORK/msquic" -B "$WORK/msquic-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DQUIC_BUILD_PERF=ON \
    -DQUIC_BUILD_TEST=OFF \
    -DQUIC_ENABLE_LOGGING=OFF
cmake --build "$WORK/msquic-build" --target secnetperf -j 4
MSQUIC_BIN=$(find "$WORK/msquic-build" -type f -name secnetperf -executable -print -quit)
if [[ -z "$MSQUIC_BIN" ]]; then
    printf '%s\n' 'secnetperf binary was not found after the MsQuic build' >&2
    exit 1
fi
printf 'msquic_sha=%s\n' "$(git -C "$WORK/msquic" rev-parse HEAD)" >> "$WORK/versions.txt"
printf 'quictls_sha=%s\n' "$(git -C "$WORK/msquic/submodules/quictls" rev-parse HEAD)" >> "$WORK/versions.txt"

printf '%s\n' 'Building Picoquic performance server'
git clone --depth 1 --branch "$PICOQUIC_TAG" \
    https://github.com/private-octopus/picoquic.git "$WORK/picoquic"
cmake -S "$WORK/picoquic" -B "$WORK/picoquic-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DPICOQUIC_FETCH_PTLS=ON \
    -DPICOQUIC_FETCH_PTLS_TAG="$PICOQUIC_PICOTLS_TAG"
cmake --build "$WORK/picoquic-build" --target picoquicdemo -j 4
PICOQUIC_BIN=$(find "$WORK/picoquic-build" -type f -name picoquicdemo -executable -print -quit)
if [[ -z "$PICOQUIC_BIN" ]]; then
    printf '%s\n' 'picoquicdemo binary was not found after the Picoquic build' >&2
    exit 1
fi
printf 'picoquic_sha=%s\n' "$(git -C "$WORK/picoquic" rev-parse HEAD)" >> "$WORK/versions.txt"
printf 'picotls_sha=%s\n' "$(git -C "$WORK/picoquic-build/_deps/picotls-src" rev-parse HEAD)" >> "$WORK/versions.txt"

printf '%s\n' 'Building BoringSSL for LSQUIC'
git clone --depth 1 --branch "$BORINGSSL_TAG" \
    https://boringssl.googlesource.com/boringssl "$WORK/boringssl"
cmake -S "$WORK/boringssl" -B "$WORK/boringssl-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release
cmake --build "$WORK/boringssl-build" --target ssl crypto -j 4
BORINGSSL_SSL=$(find "$WORK/boringssl-build" -type f -name libssl.a -print -quit)
BORINGSSL_CRYPTO=$(find "$WORK/boringssl-build" -type f -name libcrypto.a -print -quit)
if [[ -z "$BORINGSSL_SSL" || -z "$BORINGSSL_CRYPTO" ]]; then
    printf '%s\n' 'BoringSSL static libraries were not found after the build' >&2
    exit 1
fi
printf 'boringssl_sha=%s\n' "$(git -C "$WORK/boringssl" rev-parse HEAD)" >> "$WORK/versions.txt"

printf '%s\n' 'Building LSQUIC performance server'
git clone --depth 1 --branch "$LSQUIC_TAG" --recurse-submodules \
    https://github.com/litespeedtech/lsquic.git "$WORK/lsquic"
cmake -S "$WORK/lsquic" -B "$WORK/lsquic-build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DLSQUIC_LIBSSL=BORINGSSL \
    -DLSQUIC_BIN=ON \
    -DLSQUIC_TESTS=OFF \
    -DSSLLIB_INCLUDE="$WORK/boringssl/include" \
    -DLIBSSL_LIB_ssl="$BORINGSSL_SSL" \
    -DLIBSSL_LIB_crypto="$BORINGSSL_CRYPTO"
cmake --build "$WORK/lsquic-build" --target perf_server -j 4
LSQUIC_BIN=$(find "$WORK/lsquic-build" -type f -name perf_server -executable -print -quit)
if [[ -z "$LSQUIC_BIN" ]]; then
    printf '%s\n' 'LSQUIC perf_server binary was not found after the build' >&2
    exit 1
fi
printf 'lsquic_sha=%s\n' "$(git -C "$WORK/lsquic" rev-parse HEAD)" >> "$WORK/versions.txt"
printf 'openssl=%s\n' "$(openssl version)" >> "$WORK/versions.txt"

umask 077
openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 2 \
    -keyout "$WORK/server.key" \
    -out "$WORK/server.crt" \
    -subj '/CN=localhost' \
    -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1'

python3 "$ROOT/bench/net/run.py" \
    --msquic "$MSQUIC_BIN" \
    --picoquic "$PICOQUIC_BIN" \
    --lsquic "$LSQUIC_BIN" \
    --udp "$WORK/udp_netbench" \
    --certificate "$WORK/server.crt" \
    --private-key "$WORK/server.key" \
    --output "$WORK/results"

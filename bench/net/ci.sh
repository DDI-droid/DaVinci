#!/usr/bin/env bash
set -euo pipefail

TARGET=${1:?usage: ci.sh msquic|picoquic|ngtcp2|quiche|udp|input}
ROOT=$(git rev-parse --show-toplevel)
WORK=${RUNNER_TEMP:?RUNNER_TEMP must be set}/r11-netbench
mkdir -p "$WORK"

MSQUIC_TAG=v2.6.5
PICOQUIC_TAG=v2026.12.12.f6d1596
PICOQUIC_PICOTLS_TAG=e446233b4100ebcdec60901c05bfb7f4cd369c5d
NGTCP2_TAG=v1.26.0
BORINGSSL_TAG=0.20250807.0
QUICHE_VERSION=0.30.1

printf 'target=%s\nmode=%s\nmsquic=%s\npicoquic=%s\npicotls=%s\nngtcp2=%s\nquiche=%s\nboringssl=%s\n' \
    "$TARGET" "${R11_MODE:-full}" "$MSQUIC_TAG" "$PICOQUIC_TAG" "$PICOQUIC_PICOTLS_TAG" "$NGTCP2_TAG" "$QUICHE_VERSION" "$BORINGSSL_TAG" \
    > "$WORK/versions.txt"

python3 -m py_compile "$ROOT/bench/net/run.py"

RUN_ARGS=(--only "$TARGET" --output "$WORK/results")
if [[ "${R11_MODE:-full}" == smoke ]]; then
    RUN_ARGS+=(--smoke)
fi

build_msquic() {
    printf '%s\n' 'Building MsQuic SecNetPerf and the interleave client'
    git clone --depth 1 --branch "$MSQUIC_TAG" --recurse-submodules \
        https://github.com/microsoft/msquic.git "$WORK/msquic"
    python3 "$ROOT/bench/net/patch_stock_servers.py" --msquic "$WORK/msquic"
    cmake -S "$WORK/msquic" -B "$WORK/msquic-build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DQUIC_BUILD_PERF=ON \
        -DQUIC_BUILD_TEST=OFF \
        -DQUIC_ENABLE_LOGGING=OFF
    cmake --build "$WORK/msquic-build" --target secnetperf -j 4
    MSQUIC_BIN=$(find "$WORK/msquic-build" -type f -name secnetperf -executable -print -quit)
    MSQUIC_LIB=$(find "$WORK/msquic-build" -type f -name 'libmsquic.so*' -print -quit)
    if [[ -z "$MSQUIC_BIN" || -z "$MSQUIC_LIB" ]]; then
        printf '%s\n' 'MsQuic secnetperf or libmsquic was not found after the build' >&2
        exit 1
    fi
    g++ -std=c++20 -O3 -DNDEBUG -Wall -Wextra -Wpedantic \
        -I"$WORK/msquic/src/inc" \
        "$ROOT/bench/net/perf_interleave.cpp" \
        "$MSQUIC_LIB" -Wl,-rpath,"$(dirname "$MSQUIC_LIB")" -pthread -ldl \
        -o "$WORK/perf_interleave"
    printf 'msquic_sha=%s\n' "$(git -C "$WORK/msquic" rev-parse HEAD)" >> "$WORK/versions.txt"
    printf 'quictls_sha=%s\n' "$(git -C "$WORK/msquic/submodules/quictls" rev-parse HEAD)" >> "$WORK/versions.txt"
    RUN_ARGS+=(--msquic "$MSQUIC_BIN" --perf-interleave "$WORK/perf_interleave")
}

build_input() {
    g++ -std=c++20 -O3 -g -DNDEBUG -Wall -Wextra -Wpedantic \
        -ffunction-sections -fdata-sections \
        -I"$ROOT/core/include" -I"$WORK/msquic/src/inc" \
        "$ROOT/bench/net/input_merge_bench.cpp" \
        "$ROOT/core/src/input.cpp" "$ROOT/core/src/crc32c.cpp" \
        "$MSQUIC_LIB" -Wl,--gc-sections \
        -Wl,-rpath,"$(dirname "$MSQUIC_LIB")" -pthread -ldl \
        -o "$WORK/input_merge_bench"
    RUN_ARGS+=(--input "$WORK/input_merge_bench")
}

build_picoquic() {
    printf '%s\n' 'Building Picoquic performance server'
    git clone --depth 1 --branch "$PICOQUIC_TAG" \
        https://github.com/private-octopus/picoquic.git "$WORK/picoquic"
    python3 "$ROOT/bench/net/patch_stock_servers.py" --picoquic "$WORK/picoquic"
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
    RUN_ARGS+=(--picoquic "$PICOQUIC_BIN")
}

build_ngtcp2() {
    printf '%s\n' 'Building BoringSSL for ngtcp2'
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

    printf '%s\n' 'Building ngtcp2 QUICPerf server adapter'
    git clone --depth 1 --branch "$NGTCP2_TAG" --recurse-submodules \
        https://github.com/ngtcp2/ngtcp2.git "$WORK/ngtcp2"
    cmake -S "$WORK/ngtcp2" -B "$WORK/ngtcp2-build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DENABLE_LIB_ONLY=ON -DBUILD_TESTING=OFF \
        -DENABLE_STATIC_LIB=ON -DENABLE_SHARED_LIB=OFF \
        -DENABLE_OPENSSL=OFF -DENABLE_BORINGSSL=ON \
        -DBORINGSSL_INCLUDE_DIR="$WORK/boringssl/include" \
        -DBORINGSSL_LIBRARIES="$BORINGSSL_SSL;$BORINGSSL_CRYPTO"
    cmake --build "$WORK/ngtcp2-build" \
        --target ngtcp2_static ngtcp2_crypto_boringssl_static -j 4
    cc -std=c11 -O3 -DNDEBUG -Wall -Wextra -Wpedantic -DNGTCP2_STATICLIB \
        -I"$WORK/ngtcp2-build/lib/includes" \
        -I"$WORK/ngtcp2/lib/includes" \
        -I"$WORK/ngtcp2-build/crypto/includes" \
        -I"$WORK/ngtcp2/crypto/includes" \
        -I"$WORK/boringssl/include" \
        "$ROOT/bench/net/ngtcp2_perf_server.c" \
        "$WORK/ngtcp2-build/crypto/boringssl/libngtcp2_crypto_boringssl.a" \
        "$WORK/ngtcp2-build/lib/libngtcp2.a" \
        "$BORINGSSL_SSL" "$BORINGSSL_CRYPTO" -pthread -ldl -lstdc++ \
        -o "$WORK/ngtcp2_perf_server"
    printf 'ngtcp2_sha=%s\n' "$(git -C "$WORK/ngtcp2" rev-parse HEAD)" >> "$WORK/versions.txt"
    RUN_ARGS+=(--ngtcp2 "$WORK/ngtcp2_perf_server")
}

build_quiche() {
    printf '%s\n' 'Building quiche QUICPerf server adapter'
    cargo build --release --manifest-path "$ROOT/bench/net/Cargo.toml" \
        --target-dir "$WORK/quiche-build" --bin quiche_perf_server
    QUICHE_BIN="$WORK/quiche-build/release/quiche_perf_server"
    if [[ ! -x "$QUICHE_BIN" ]]; then
        printf '%s\n' 'quiche_perf_server binary was not found after the cargo build' >&2
        exit 1
    fi
    cp "$ROOT/bench/net/Cargo.lock" "$WORK/quiche-Cargo.lock"
    rustc --version >> "$WORK/versions.txt"
    cargo --version >> "$WORK/versions.txt"
    RUN_ARGS+=(--quiche "$QUICHE_BIN")
}

printf 'openssl=%s\n' "$(openssl version)" >> "$WORK/versions.txt"
if [[ "$TARGET" == input ]]; then sudo apt-get install -y -qq --no-install-recommends gdb; fi

case "$TARGET" in
    udp)
        g++ -std=c++20 -O3 -DNDEBUG -Wall -Wextra -Wpedantic \
            "$ROOT/bench/net/udp_netbench.cpp" -o "$WORK/udp_netbench"
        RUN_ARGS+=(--udp "$WORK/udp_netbench")
        ;;
    input)
        build_msquic
        build_input
        ;;
    msquic)
        build_msquic
        ;;
    picoquic)
        build_msquic
        build_picoquic
        ;;
    ngtcp2)
        build_msquic
        build_ngtcp2
        ;;
    quiche)
        build_msquic
        build_quiche
        ;;
    *)
        printf 'unknown target %s\n' "$TARGET" >&2
        exit 2
        ;;
esac

umask 077
openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 2 \
    -keyout "$WORK/server.key" \
    -out "$WORK/server.crt" \
    -subj '/CN=localhost' \
    -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1'
RUN_ARGS+=(--certificate "$WORK/server.crt" --private-key "$WORK/server.key")

python3 "$ROOT/bench/net/run.py" "${RUN_ARGS[@]}"

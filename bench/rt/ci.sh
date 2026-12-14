#!/usr/bin/env bash
set -euo pipefail

LIB=${1:?usage: ci.sh msquic|picoquic}
ROOT=$(git rev-parse --show-toplevel)
WORK=${RUNNER_TEMP:?RUNNER_TEMP must be set}/r11b
ARCH=$(uname -m)
case "$ARCH" in
    x86_64) ARCH_NAME=x64 ;;
    aarch64) ARCH_NAME=arm64 ;;
    *) ARCH_NAME=$ARCH ;;
esac
mkdir -p "$WORK"

MSQUIC_TAG=v2.6.5
PICOQUIC_TAG=v2026.12.12.f6d1596
PICOQUIC_PICOTLS_TAG=e446233b4100ebcdec60901c05bfb7f4cd369c5d

printf 'lib=%s\narch=%s\nmode=%s\nmsquic=%s\npicoquic=%s\npicotls=%s\n' \
    "$LIB" "$ARCH_NAME" "${R11_MODE:-smoke}" "$MSQUIC_TAG" "$PICOQUIC_TAG" "$PICOQUIC_PICOTLS_TAG" > "$WORK/versions.txt"
uname -a >> "$WORK/versions.txt"
lscpu | grep -i 'model name' >> "$WORK/versions.txt" || true

build_msquic() {
    git clone --depth 1 --branch "$MSQUIC_TAG" --recurse-submodules \
        https://github.com/microsoft/msquic.git "$WORK/msquic"
    cmake -S "$WORK/msquic" -B "$WORK/msquic-build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DQUIC_BUILD_PERF=OFF -DQUIC_BUILD_TOOLS=OFF -DQUIC_BUILD_TEST=OFF \
        -DQUIC_ENABLE_LOGGING=OFF
    cmake --build "$WORK/msquic-build" -j 4
    MSQUIC_LIB=$(find "$WORK/msquic-build" -type f -name 'libmsquic.so*' -print -quit)
    if [[ -z "$MSQUIC_LIB" ]]; then
        printf '%s\n' 'libmsquic was not found after the build' >&2
        exit 1
    fi
    g++ -std=c++20 -O3 -DNDEBUG -Wall -Wextra \
        -I"$WORK/msquic/src/inc" \
        "$ROOT/bench/rt/rt_msquic.cpp" \
        "$MSQUIC_LIB" -Wl,-rpath,"$(dirname "$MSQUIC_LIB")" -pthread -ldl \
        -o "$WORK/rt_bin"
    printf 'msquic_sha=%s\n' "$(git -C "$WORK/msquic" rev-parse HEAD)" >> "$WORK/versions.txt"
}

build_picoquic() {
    git clone --depth 1 --branch "$PICOQUIC_TAG" \
        https://github.com/private-octopus/picoquic.git "$WORK/picoquic"
    cat >> "$WORK/picoquic/CMakeLists.txt" <<'EOF'

add_executable(rt_picoquic ${RT_PICOQUIC_SRC})
target_link_libraries(rt_picoquic PUBLIC ${PTLS_LIBRARIES} ${OPENSSL_LIBRARIES} picoquic-log picoquic-core)
EOF
    cmake -S "$WORK/picoquic" -B "$WORK/picoquic-build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DPICOQUIC_FETCH_PTLS=ON \
        -DPICOQUIC_FETCH_PTLS_TAG="$PICOQUIC_PICOTLS_TAG" \
        -DRT_PICOQUIC_SRC="$ROOT/bench/rt/rt_picoquic.c"
    cmake --build "$WORK/picoquic-build" --target rt_picoquic -j 4
    local bin
    bin=$(find "$WORK/picoquic-build" -type f -name rt_picoquic -executable -print -quit)
    if [[ -z "$bin" ]]; then
        printf '%s\n' 'rt_picoquic was not found after the build' >&2
        exit 1
    fi
    cp "$bin" "$WORK/rt_bin"
    printf 'picoquic_sha=%s\n' "$(git -C "$WORK/picoquic" rev-parse HEAD)" >> "$WORK/versions.txt"
    printf 'picotls_sha=%s\n' "$(git -C "$WORK/picoquic-build/_deps/picotls-src" rev-parse HEAD)" >> "$WORK/versions.txt"
}

case "$LIB" in
    msquic) build_msquic ;;
    picoquic) build_picoquic ;;
    *)
        printf 'unknown library %s\n' "$LIB" >&2
        exit 2
        ;;
esac

umask 077
openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 2 \
    -keyout "$WORK/server.key" -out "$WORK/server.crt" \
    -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1'

RUN_ARGS=(--lib "$LIB" --arch "$ARCH_NAME" --binary "$WORK/rt_bin" --certificate "$WORK/server.crt" --private-key "$WORK/server.key" --output "$WORK/results")
if [[ "${R11_MODE:-smoke}" == smoke ]]; then
    RUN_ARGS+=(--smoke)
elif [[ "$LIB" == picoquic ]]; then
    RUN_ARGS+=(--ccs cubic,cubic-r,bbr)
fi
if [[ "${R11_TUNED:-0}" == 1 ]]; then
    sudo sysctl -w net.core.rmem_max=33554432 net.core.wmem_max=33554432
    RUN_ARGS+=(--app-extra "--socket-buffer 8388608")
fi
python3 "$ROOT/bench/rt/rt_run.py" "${RUN_ARGS[@]}"

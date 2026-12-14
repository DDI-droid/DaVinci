#!/usr/bin/env bash
set -uo pipefail

MODE=${1:?usage: ci_apple.sh native|ios}
ROOT=$(git rev-parse --show-toplevel)
WORK=${RUNNER_TEMP:?RUNNER_TEMP must be set}/r11b-apple-$MODE
RESULTS=$WORK/results
mkdir -p "$RESULTS"
STATUS=$WORK/status.txt
: > "$STATUS"

MSQUIC_TAG=v2.6.5
PICOQUIC_TAG=v2026.12.12.f6d1596
PICOTLS_TAG=e446233b4100ebcdec60901c05bfb7f4cd369c5d
OPENSSL_TAG=openssl-3.3.2
export RT_TRACE=1
mkdir -p "$WORK/qlog"
SMOKE=0
if [[ "${R11_MODE:-smoke}" == smoke ]]; then SMOKE=1; fi

step() {
    local name=$1
    shift
    if "$@" > "$WORK/$name.log" 2>&1; then
        echo "$name: ok" | tee -a "$STATUS"
    else
        echo "$name: FAILED" | tee -a "$STATUS"
        tail -60 "$WORK/$name.log"
    fi
}

NINJA=()
if command -v ninja > /dev/null; then NINJA=(-G Ninja); fi

OPENSSL_BREW=$(brew --prefix openssl@3 2> /dev/null || true)
{
    sw_vers
    uname -a
    xcodebuild -version
    swiftc --version
    sysctl -n machdep.cpu.brand_string
    echo "openssl_brew=$OPENSSL_BREW"
} > "$WORK/versions.txt" 2>&1

append_msquic_target() {
    cat >> "$WORK/msquic/CMakeLists.txt" <<'EOF'

add_executable(rt_msquic ${RT_MSQUIC_SRC})
target_include_directories(rt_msquic PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/inc)
target_link_libraries(rt_msquic msquic)
target_compile_features(rt_msquic PRIVATE cxx_std_17)
set_target_properties(rt_msquic PROPERTIES MACOSX_BUNDLE OFF)
EOF
}

append_picoquic_target() {
    cat >> "$WORK/picoquic/CMakeLists.txt" <<'EOF'

add_executable(rt_picoquic ${RT_PICOQUIC_SRC})
target_link_libraries(rt_picoquic PUBLIC ${PTLS_LIBRARIES} ${OPENSSL_LIBRARIES} picoquic-log picoquic-core)
set_target_properties(rt_picoquic PROPERTIES MACOSX_BUNDLE OFF)
EOF
}

fetch_msquic() {
    if [[ ! -d "$WORK/msquic" ]]; then
        git clone --depth 1 --branch "$MSQUIC_TAG" --recurse-submodules https://github.com/microsoft/msquic.git "$WORK/msquic"
        append_msquic_target
    fi
}

fetch_picoquic() {
    if [[ ! -d "$WORK/picoquic" ]]; then
        git clone --depth 1 --branch "$PICOQUIC_TAG" https://github.com/private-octopus/picoquic.git "$WORK/picoquic"
        append_picoquic_target
    fi
}

build_msquic_mac() {
    fetch_msquic
    cmake -S "$WORK/msquic" -B "$WORK/msquic-mac" "${NINJA[@]}" -DCMAKE_BUILD_TYPE=Release \
        -DQUIC_BUILD_PERF=OFF -DQUIC_BUILD_TOOLS=OFF -DQUIC_BUILD_TEST=OFF -DQUIC_ENABLE_LOGGING=OFF \
        -DRT_MSQUIC_SRC="$ROOT/bench/rt/rt_msquic.cpp"
    cmake --build "$WORK/msquic-mac" --target rt_msquic -j 4
    cp "$(find "$WORK/msquic-mac" -type f -name rt_msquic -perm -u+x -print -quit)" "$WORK/rt_msquic_mac"
    printf 'msquic_sha=%s\n' "$(git -C "$WORK/msquic" rev-parse HEAD)" >> "$WORK/versions.txt"
}

build_picoquic_mac() {
    fetch_picoquic
    cmake -S "$WORK/picoquic" -B "$WORK/picoquic-mac" "${NINJA[@]}" -DCMAKE_BUILD_TYPE=Release \
        -DOPENSSL_ROOT_DIR="$OPENSSL_BREW" -DPICOQUIC_FETCH_PTLS=ON -DPICOQUIC_FETCH_PTLS_TAG="$PICOTLS_TAG" \
        -DRT_PICOQUIC_SRC="$ROOT/bench/rt/rt_picoquic.c"
    cmake --build "$WORK/picoquic-mac" --target rt_picoquic -j 4
    cp "$(find "$WORK/picoquic-mac" -type f -name rt_picoquic -perm -u+x -print -quit)" "$WORK/rt_picoquic_mac"
    printf 'picoquic_sha=%s\n' "$(git -C "$WORK/picoquic" rev-parse HEAD)" >> "$WORK/versions.txt"
}

build_nw_mac() {
    swiftc -O -swift-version 5 "$ROOT/bench/rt/apple/nw_client.swift" -o "$WORK/nw_client_mac"
}

make_cert() {
    umask 077
    "$OPENSSL_BREW/bin/openssl" req -x509 -newkey rsa:2048 -nodes -sha256 -days 2 \
        -keyout "$WORK/server.key" -out "$WORK/server.crt" \
        -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1'
}

shape_probe() {
    sudo -n true
    sudo dnctl pipe 1 config bw 50Mbit/s delay 25 queue 100
    sudo dnctl pipe 2 config delay 25 queue 100
    printf 'dummynet in quick on lo0 proto udp from any to any port 4455 pipe 1\ndummynet in quick on lo0 proto udp from any port 4455 to any pipe 2\n' > "$WORK/probe.pf"
    sudo pfctl -E
    sudo pfctl -f "$WORK/probe.pf"
    sudo pfctl -s rules
    sudo pfctl -d
    sudo dnctl -q flush
}

SHAPE=none

run_pair() {
    local label=$1 server=$2 client=$3 ccs=$4 extra=${5:-} prefix=${6:-}
    [[ -x "$server" && -x "$client" ]] || { echo "$label: skipped, binary missing" | tee -a "$STATUS"; return; }
    if [[ -s "$ROOT/bench/rt/apple_pairs.txt" ]] && ! grep -qx "$label" "$ROOT/bench/rt/apple_pairs.txt"; then return; fi
    unset RT_QLOG
    if [[ $SMOKE == 1 && $label == *nw-*-to-picoquic ]]; then export RT_QLOG=$WORK/qlog; fi
    local args=(--lib "$label" --arch "macos-arm64" --server-binary "$server" --client-binary "$client"
        --certificate "$WORK/server.crt" --private-key "$WORK/server.key" --output "$RESULTS/$label"
        --shape "$SHAPE" --profile-set apple --ccs "$ccs" --client-extra "$extra" --client-prefix "$prefix")
    if [[ $SMOKE == 1 ]]; then args+=(--smoke); fi
    python3 "$ROOT/bench/rt/rt_run.py" "${args[@]}" > "$WORK/run-$label.log" 2>&1 || echo "$label: runner exit $?" | tee -a "$STATUS"
    tail -12 "$WORK/run-$label.log"
}

native_matrix() {
    run_pair msquic-mac "$WORK/rt_msquic_mac" "$WORK/rt_msquic_mac" cubic,bbr
    run_pair picoquic-mac "$WORK/rt_picoquic_mac" "$WORK/rt_picoquic_mac" cubic,cubic-r,bbr
    run_pair nw-default-to-msquic "$WORK/rt_msquic_mac" "$WORK/nw_client_mac" cubic "" ""
    run_pair nw-relative-to-msquic "$WORK/rt_msquic_mac" "$WORK/nw_client_mac" cubic "--prio relative" ""
    run_pair nw-default-to-picoquic "$WORK/rt_picoquic_mac" "$WORK/nw_client_mac" cubic "" ""
    run_pair nw-relative-to-picoquic "$WORK/rt_picoquic_mac" "$WORK/nw_client_mac" cubic "--prio relative" ""
    run_pair nw-chunk1m-to-msquic "$WORK/rt_msquic_mac" "$WORK/nw_client_mac" cubic "--chunk 1048576 --outstanding 33554432" ""
    run_pair nw-chunk16k-to-msquic "$WORK/rt_msquic_mac" "$WORK/nw_client_mac" cubic "--chunk 16384 --outstanding 1048576" ""
}

IOS_TOOLCHAIN_ARGS=()

ios_common_args() {
    local platform=$1
    IOS_TOOLCHAIN_ARGS=(-DCMAKE_TOOLCHAIN_FILE="$WORK/msquic/cmake/toolchains/ios.cmake" -DPLATFORM="$platform"
        -DDEPLOYMENT_TARGET=13.0 -DENABLE_ARC=0 -DCMAKE_OSX_DEPLOYMENT_TARGET=13.0)
}

build_msquic_ios_sim() {
    fetch_msquic
    ios_common_args SIMULATORARM64
    cmake -S "$WORK/msquic" -B "$WORK/msquic-ios-sim" "${NINJA[@]}" -DCMAKE_BUILD_TYPE=Release "${IOS_TOOLCHAIN_ARGS[@]}" \
        -DQUIC_BUILD_SHARED=off -DQUIC_TLS_LIB=quictls \
        -DQUIC_BUILD_PERF=OFF -DQUIC_BUILD_TOOLS=OFF -DQUIC_BUILD_TEST=OFF -DQUIC_ENABLE_LOGGING=OFF \
        -DRT_MSQUIC_SRC="$ROOT/bench/rt/rt_msquic.cpp"
    cmake --build "$WORK/msquic-ios-sim" --target rt_msquic -j 4
    cp "$(find "$WORK/msquic-ios-sim" -type f -name rt_msquic -perm -u+x -print -quit)" "$WORK/rt_msquic_ios_sim"
    file "$WORK/rt_msquic_ios_sim"
    xcrun vtool -show-build "$WORK/rt_msquic_ios_sim" || true
}

build_msquic_ios_device() {
    fetch_msquic
    ios_common_args OS64
    cmake -S "$WORK/msquic" -B "$WORK/msquic-ios-dev" "${NINJA[@]}" -DCMAKE_BUILD_TYPE=Release "${IOS_TOOLCHAIN_ARGS[@]}" \
        -DQUIC_BUILD_SHARED=off -DQUIC_TLS_LIB=quictls \
        -DQUIC_BUILD_PERF=OFF -DQUIC_BUILD_TOOLS=OFF -DQUIC_BUILD_TEST=OFF -DQUIC_ENABLE_LOGGING=OFF \
        -DRT_MSQUIC_SRC="$ROOT/bench/rt/rt_msquic.cpp"
    cmake --build "$WORK/msquic-ios-dev" --target rt_msquic -j 4
    file "$(find "$WORK/msquic-ios-dev" -type f -name rt_msquic -perm -u+x -print -quit)"
}

build_openssl_ios_sim() {
    git clone --depth 1 --branch "$OPENSSL_TAG" https://github.com/openssl/openssl.git "$WORK/openssl-src"
    export CROSS_TOP="$(xcrun --sdk iphonesimulator --show-sdk-platform-path)/Developer"
    export CROSS_SDK=iPhoneSimulator.sdk
    (cd "$WORK/openssl-src" && ./Configure iossimulator-xcrun no-shared no-tests no-apps no-asm \
        -mios-simulator-version-min=13.0 --prefix="$WORK/openssl-ios-sim" && make -j4 build_libs && make install_dev)
    ls "$WORK/openssl-ios-sim/lib"
}

build_picoquic_ios_sim() {
    fetch_msquic
    fetch_picoquic
    ios_common_args SIMULATORARM64
    cmake -S "$WORK/picoquic" -B "$WORK/picoquic-ios-sim" "${NINJA[@]}" -DCMAKE_BUILD_TYPE=Release "${IOS_TOOLCHAIN_ARGS[@]}" \
        -DBUILD_DEMO=OFF -DBUILD_HTTP=OFF -DBUILD_PQBENCH=OFF -DBUILD_LOGREADER=OFF \
        -DCMAKE_FIND_ROOT_PATH="$WORK/openssl-ios-sim" -DOPENSSL_ROOT_DIR="$WORK/openssl-ios-sim" -DOPENSSL_USE_STATIC_LIBS=TRUE \
        -DPICOQUIC_FETCH_PTLS=ON -DPICOQUIC_FETCH_PTLS_TAG="$PICOTLS_TAG" \
        -DRT_PICOQUIC_SRC="$ROOT/bench/rt/rt_picoquic.c"
    cmake --build "$WORK/picoquic-ios-sim" --target rt_picoquic -j 4
    cp "$(find "$WORK/picoquic-ios-sim" -type f -name rt_picoquic -perm -u+x -print -quit)" "$WORK/rt_picoquic_ios_sim"
    file "$WORK/rt_picoquic_ios_sim"
    xcrun vtool -show-build "$WORK/rt_picoquic_ios_sim" || true
}

build_openssl_ios_device() {
    git clone --depth 1 --branch "$OPENSSL_TAG" https://github.com/openssl/openssl.git "$WORK/openssl-src-dev"
    export CROSS_TOP="$(xcrun --sdk iphoneos --show-sdk-platform-path)/Developer"
    export CROSS_SDK=iPhoneOS.sdk
    (cd "$WORK/openssl-src-dev" && ./Configure ios64-xcrun no-shared no-tests no-apps no-asm \
        -miphoneos-version-min=13.0 --prefix="$WORK/openssl-ios-dev" && make -j4 build_libs && make install_dev)
    ls "$WORK/openssl-ios-dev/lib"
}

build_picoquic_ios_device() {
    fetch_msquic
    fetch_picoquic
    ios_common_args OS64
    cmake -S "$WORK/picoquic" -B "$WORK/picoquic-ios-dev" "${NINJA[@]}" -DCMAKE_BUILD_TYPE=Release "${IOS_TOOLCHAIN_ARGS[@]}" \
        -DBUILD_DEMO=OFF -DBUILD_HTTP=OFF -DBUILD_PQBENCH=OFF -DBUILD_LOGREADER=OFF \
        -DCMAKE_FIND_ROOT_PATH="$WORK/openssl-ios-dev" -DOPENSSL_ROOT_DIR="$WORK/openssl-ios-dev" -DOPENSSL_USE_STATIC_LIBS=TRUE \
        -DPICOQUIC_FETCH_PTLS=ON -DPICOQUIC_FETCH_PTLS_TAG="$PICOTLS_TAG" \
        -DRT_PICOQUIC_SRC="$ROOT/bench/rt/rt_picoquic.c"
    cmake --build "$WORK/picoquic-ios-dev" --target rt_picoquic -j 4
    local bin
    bin=$(find "$WORK/picoquic-ios-dev" -type f -name rt_picoquic -perm -u+x -print -quit)
    file "$bin"
    xcrun vtool -show-build "$bin"
}

build_nw_ios_sim() {
    swiftc -O -swift-version 5 -sdk "$(xcrun --sdk iphonesimulator --show-sdk-path)" \
        -target arm64-apple-ios15.0-simulator "$ROOT/bench/rt/apple/nw_client.swift" -o "$WORK/nw_client_ios_sim"
    xcrun vtool -show-build "$WORK/nw_client_ios_sim" || true
}

boot_simulator() {
    xcrun simctl list devices available
    local line
    line=$(xcrun simctl list devices available | grep -E 'iPad' | head -1)
    [[ -n "$line" ]] || line=$(xcrun simctl list devices available | grep -E 'iPhone' | head -1)
    SIM_UDID=$(echo "$line" | sed -E 's/.*\(([0-9A-Fa-f-]{36})\).*/\1/')
    echo "simulator: $line"
    echo "$SIM_UDID" > "$WORK/sim_udid.txt"
    xcrun simctl boot "$SIM_UDID" || true
    xcrun simctl bootstatus "$SIM_UDID" -b
}

sim_smoke() {
    local udid
    udid=$(cat "$WORK/sim_udid.txt")
    xcrun simctl spawn "$udid" "$WORK/nw_client_ios_sim" --host 127.0.0.1 --port 1 --cap-seconds 1 --warmup 0.1 --baseline 0.1 || true
}

ios_matrix() {
    local udid prefix
    udid=$(cat "$WORK/sim_udid.txt" 2> /dev/null || true)
    [[ -n "$udid" ]] || { echo "no simulator, skipping runs" | tee -a "$STATUS"; return; }
    prefix="xcrun simctl spawn $udid"
    run_pair ios-msquic-to-msquic "$WORK/rt_msquic_mac" "$WORK/rt_msquic_ios_sim" cubic,bbr "" "$prefix"
    run_pair ios-picoquic-to-picoquic "$WORK/rt_picoquic_mac" "$WORK/rt_picoquic_ios_sim" cubic,cubic-r,bbr "" "$prefix"
    run_pair ios-nw-default-to-msquic "$WORK/rt_msquic_mac" "$WORK/nw_client_ios_sim" cubic "" "$prefix"
    run_pair ios-nw-relative-to-msquic "$WORK/rt_msquic_mac" "$WORK/nw_client_ios_sim" cubic "--prio relative" "$prefix"
    run_pair ios-nw-default-to-picoquic "$WORK/rt_picoquic_mac" "$WORK/nw_client_ios_sim" cubic "" "$prefix"
    run_pair ios-nw-relative-to-picoquic "$WORK/rt_picoquic_mac" "$WORK/nw_client_ios_sim" cubic "--prio relative" "$prefix"
}

step build_msquic_mac build_msquic_mac
step build_picoquic_mac build_picoquic_mac
step make_cert make_cert
if step shape_probe shape_probe && grep -q 'shape_probe: ok' "$STATUS"; then SHAPE=pf; fi
echo "shaping mode: $SHAPE" | tee -a "$STATUS"

case "$MODE" in
    native)
        step build_nw_mac build_nw_mac
        native_matrix
        ;;
    ios)
        step build_msquic_ios_sim build_msquic_ios_sim
        step build_msquic_ios_device build_msquic_ios_device
        step build_openssl_ios_sim build_openssl_ios_sim
        step build_picoquic_ios_sim build_picoquic_ios_sim
        step build_openssl_ios_device build_openssl_ios_device
        step build_picoquic_ios_device build_picoquic_ios_device
        step build_nw_ios_sim build_nw_ios_sim
        step boot_simulator boot_simulator
        step sim_smoke sim_smoke
        ios_matrix
        ;;
    *)
        echo "unknown mode $MODE" >&2
        exit 2
        ;;
esac

cp "$STATUS" "$RESULTS/status.txt"
cp "$WORK/versions.txt" "$RESULTS/versions.txt"
for f in "$WORK"/*.log; do cp "$f" "$RESULTS/" 2> /dev/null || true; done
mkdir -p "$RESULTS/qlog" && ls -S "$WORK"/qlog/* 2> /dev/null | head -4 | while read -r f; do cp "$f" "$RESULTS/qlog/"; done
echo "done"

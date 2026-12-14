#!/usr/bin/env bash
set -euo pipefail

LIB=${1:?usage: ci.sh msquic|picoquic|diag}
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
MATRIX_PROFILES=rtt10_loss0,rtt10_loss1,rtt50_loss0,rtt50_loss1,rtt150_loss0,rtt150_loss1,shaped50_rtt50,shaped50_rtt150,heavy_rtt150,rtt150_loss1_j0,reorder_rtt10,reorder_rtt150_loss1

printf 'lib=%s\narch=%s\nmode=%s\nmsquic=%s\npicoquic=%s\npicotls=%s\n' \
    "$LIB" "$ARCH_NAME" "${R11_MODE:-smoke}" "$MSQUIC_TAG" "$PICOQUIC_TAG" "$PICOQUIC_PICOTLS_TAG" > "$WORK/versions.txt"
uname -a >> "$WORK/versions.txt"
lscpu | grep -i 'model name' >> "$WORK/versions.txt" || true

build_msquic() {
    local perf=OFF
    if [[ "$LIB" == diag ]]; then perf=ON; fi
    git clone --depth 1 --branch "$MSQUIC_TAG" --recurse-submodules \
        https://github.com/microsoft/msquic.git "$WORK/msquic"
    cmake -S "$WORK/msquic" -B "$WORK/msquic-build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DQUIC_BUILD_PERF=$perf -DQUIC_BUILD_TOOLS=OFF -DQUIC_BUILD_TEST=OFF \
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
        -o "$WORK/rt_msquic"
    if [[ "$LIB" == diag ]]; then
        cp "$(find "$WORK/msquic-build" -type f -name secnetperf -executable -print -quit)" "$WORK/secnetperf"
    fi
    printf 'msquic_sha=%s\n' "$(git -C "$WORK/msquic" rev-parse HEAD)" >> "$WORK/versions.txt"
}

build_picoquic() {
    git clone --depth 1 --branch "$PICOQUIC_TAG" \
        https://github.com/private-octopus/picoquic.git "$WORK/picoquic"
    cat >> "$WORK/picoquic/CMakeLists.txt" <<'EOF'

add_executable(rt_picoquic ${RT_PICOQUIC_SRC})
target_link_libraries(rt_picoquic PUBLIC ${PTLS_LIBRARIES} ${OPENSSL_LIBRARIES} picoquic-log picoquic-core)
if(FIT_PICOQUIC_SRC)
add_executable(fit_picoquic ${FIT_PICOQUIC_SRC})
target_include_directories(fit_picoquic PRIVATE ${FIT_INC})
set_target_properties(fit_picoquic PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED YES)
target_link_libraries(fit_picoquic PUBLIC ${PTLS_LIBRARIES} ${OPENSSL_LIBRARIES} picoquic-log picoquic-core)
endif()
EOF
    local fit_args=()
    local targets=(rt_picoquic)
    if [[ "${R11_MODE:-smoke}" == fit ]]; then
        fetch_main_net
        fit_args=("-DFIT_PICOQUIC_SRC=$ROOT/bench/rt/fit_picoquic.cpp;$WORK/main-net/core/src/net/scheduler.cpp;$WORK/main-net/core/src/net/reassembly.cpp" "-DFIT_INC=$WORK/main-net/core/include")
        targets+=(fit_picoquic)
    fi
    cmake -S "$WORK/picoquic" -B "$WORK/picoquic-build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DPICOQUIC_FETCH_PTLS=ON \
        -DPICOQUIC_FETCH_PTLS_TAG="$PICOQUIC_PICOTLS_TAG" \
        -DRT_PICOQUIC_SRC="$ROOT/bench/rt/rt_picoquic.c" \
        "${fit_args[@]}"
    if [[ "$LIB" == diag ]]; then targets+=(picoquicdemo); fi
    cmake --build "$WORK/picoquic-build" --target "${targets[@]}" -j 4
    if [[ "${R11_MODE:-smoke}" == fit ]]; then
        cp "$(find "$WORK/picoquic-build" -type f -name fit_picoquic -executable -print -quit)" "$WORK/fit_picoquic"
    fi
    local bin
    bin=$(find "$WORK/picoquic-build" -type f -name rt_picoquic -executable -print -quit)
    if [[ -z "$bin" ]]; then
        printf '%s\n' 'rt_picoquic was not found after the build' >&2
        exit 1
    fi
    cp "$bin" "$WORK/rt_picoquic"
    if [[ "$LIB" == diag ]]; then
        cp "$(find "$WORK/picoquic-build" -type f -name picoquicdemo -executable -print -quit)" "$WORK/picoquicdemo"
    fi
    printf 'picoquic_sha=%s\n' "$(git -C "$WORK/picoquic" rev-parse HEAD)" >> "$WORK/versions.txt"
    printf 'picotls_sha=%s\n' "$(git -C "$WORK/picoquic-build/_deps/picotls-src" rev-parse HEAD)" >> "$WORK/versions.txt"
}

fetch_main_net() {
    git fetch --depth 1 origin main
    mkdir -p "$WORK/main-net"
    git archive FETCH_HEAD core/include/davinci/base.hpp core/include/davinci/net core/src/net | tar -x -C "$WORK/main-net"
    printf 'main_sha=%s\n' "$(git rev-parse FETCH_HEAD)" >> "$WORK/versions.txt"
}

build_fit_msquic() {
    fetch_main_net
    g++ -std=c++20 -O2 -DNDEBUG -Wall -Wextra \
        -I"$WORK/msquic/src/inc" -I"$WORK/main-net/core/include" \
        "$ROOT/bench/rt/fit_msquic.cpp" "$WORK/main-net/core/src/net/scheduler.cpp" "$WORK/main-net/core/src/net/reassembly.cpp" \
        "$MSQUIC_LIB" -Wl,-rpath,"$(dirname "$MSQUIC_LIB")" -pthread -ldl \
        -o "$WORK/fit_msquic"
}

build_picoquic_select() {
    cmake -S "$WORK/picoquic" -B "$WORK/picoquic-build-select" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS=-DPICOQUIC_USES_SELECT \
        -DPICOQUIC_FETCH_PTLS=ON -DPICOQUIC_FETCH_PTLS_TAG="$PICOQUIC_PICOTLS_TAG" \
        -DRT_PICOQUIC_SRC="$ROOT/bench/rt/rt_picoquic.c"
    cmake --build "$WORK/picoquic-build-select" --target rt_picoquic -j 4
    cp "$(find "$WORK/picoquic-build-select" -type f -name rt_picoquic -executable -print -quit)" "$WORK/rt_picoquic_select"
    printf 'select_define_in_build=%s\n' "$(ninja -C "$WORK/picoquic-build-select" -t commands | grep -c 'sockloop.*PICOQUIC_USES_SELECT\|PICOQUIC_USES_SELECT.*sockloop')" >> "$WORK/versions.txt"
}

build_msquic_tolerant() {
    cp -r "$WORK/msquic" "$WORK/msquic-tolerant"
    sed -i 's/\(#define QUIC_PACKET_REORDER_THRESHOLD[[:space:]]*\)3/\1 64/; s/\(#define QUIC_TIME_REORDER_THRESHOLD(rtt)[[:space:]]*\).*/\1((rtt) * 4)/' "$WORK/msquic-tolerant/src/core/quicdef.h"
    grep -n 'QUIC_PACKET_REORDER_THRESHOLD \|QUIC_TIME_REORDER_THRESHOLD(rtt)' "$WORK/msquic-tolerant/src/core/quicdef.h" > "$WORK/tolerant-patch.txt"
    cmake -S "$WORK/msquic-tolerant" -B "$WORK/msquic-tolerant-build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DQUIC_BUILD_PERF=OFF -DQUIC_BUILD_TOOLS=OFF -DQUIC_BUILD_TEST=OFF -DQUIC_ENABLE_LOGGING=OFF
    cmake --build "$WORK/msquic-tolerant-build" -j 4
    local lib
    lib=$(find "$WORK/msquic-tolerant-build" -type f -name 'libmsquic.so*' -print -quit)
    g++ -std=c++20 -O3 -DNDEBUG -I"$WORK/msquic/src/inc" "$ROOT/bench/rt/rt_msquic.cpp" "$lib" -Wl,-rpath,"$(dirname "$lib")" -pthread -ldl -o "$WORK/rt_msquic_tolerant"
}

case "$LIB" in
    msquic) build_msquic ;;
    picoquic)
        build_picoquic
        if [[ "${R11_MODE:-smoke}" == veth || "${R11_MODE:-smoke}" == vsmoke ]]; then build_picoquic_select; fi
        ;;
    diag)
        build_msquic
        build_picoquic
        build_msquic_tolerant || true
        ;;
    *)
        printf 'unknown library %s\n' "$LIB" >&2
        exit 2
        ;;
esac

umask 077
openssl req -x509 -newkey rsa:2048 -nodes -sha256 -days 2 \
    -keyout "$WORK/server.key" -out "$WORK/server.crt" \
    -subj '/CN=localhost' -addext 'subjectAltName=DNS:localhost,IP:127.0.0.1,IP:10.77.0.2'

sudo sysctl -w net.core.rmem_max=33554432 net.core.wmem_max=33554432

if [[ "$LIB" == diag ]]; then
    python3 "$ROOT/bench/rt/rt_diag.py" --arch "$ARCH_NAME" --rt-msquic "$WORK/rt_msquic" --rt-picoquic "$WORK/rt_picoquic" \
        --secnetperf "$WORK/secnetperf" --picoquicdemo "$WORK/picoquicdemo" --rt-msquic-tolerant "$WORK/rt_msquic_tolerant" \
        --certificate "$WORK/server.crt" --private-key "$WORK/server.key" --output "$WORK/results/diag" || true
    for lib in msquic picoquic; do
        for pin in "" "2,3"; do
            python3 "$ROOT/bench/rt/rt_run.py" --lib "$lib" --arch "$ARCH_NAME" --binary "$WORK/rt_$lib" \
                --certificate "$WORK/server.crt" --private-key "$WORK/server.key" --output "$WORK/results/pin-$lib${pin:+-pinned}" \
                --profiles rtt150_loss0,rtt150_loss1 --ccs cubic:off --reps 3 --pin "$pin" \
                --app-extra "--socket-buffer 8388608" || true
        done
    done
    exit 0
fi

if [[ "${R11_MODE:-smoke}" == fit ]]; then
    if [[ "$LIB" == msquic ]]; then build_fit_msquic; fi
    mkdir -p "$WORK/results"
    python3 "$ROOT/bench/rt/rt_fit.py" --binary "$WORK/fit_$LIB" --certificate "$WORK/server.crt" --private-key "$WORK/server.key" --output "$WORK/results" | tee "$WORK/results/fit-all.log" || true
    exit 0
fi

if [[ "${R11_MODE:-smoke}" == veth || "${R11_MODE:-smoke}" == vsmoke ]]; then
    umask 022
    command -v ethtool > /dev/null || sudo apt-get install -y ethtool > /dev/null
    VETH_COMMON=(--arch "$ARCH_NAME" --certificate "$WORK/server.crt" --private-key "$WORK/server.key" --topology veth --pin 2,3 --app-extra "--socket-buffer 8388608")
    if [[ "$R11_MODE" == vsmoke ]]; then
        VETH_COMMON+=(--reps 1 --bulk-bytes 33554432 --cap-s 12)
        VETH_PROFILES=shaped50_rtt50,rtt50_loss1
        VETH_CCS=cubic:off,cubic:bdp,bbr:bdp
        QUICK_PROFILES=rtt50_loss1
    else
        VETH_PROFILES=shaped50_rtt50,shaped50_rtt150,rtt10_loss1,rtt50_loss1,rtt150_loss1,heavy_rtt150
        VETH_CCS=cubic:off,cubic:bdp,bbr:off,bbr:bdp
        QUICK_PROFILES=rtt10_loss1,rtt50_loss1,shaped50_rtt50,rtt10_loss1_j0,rtt50_loss1_j0
    fi
    if [[ "$LIB" == msquic ]]; then
        python3 "$ROOT/bench/rt/rt_run.py" --lib msquic --binary "$WORK/rt_msquic" --output "$WORK/results" "${VETH_COMMON[@]}" --profiles "$VETH_PROFILES" --ccs "$VETH_CCS" || true
        python3 "$ROOT/bench/rt/rt_run.py" --lib msquic --binary "$WORK/rt_msquic" --output "$WORK/results" "${VETH_COMMON[@]}" --profiles rtt10_loss1_j0,rtt50_loss1_j0 --ccs cubic:off,bbr:off || true
    else
        python3 "$ROOT/bench/rt/rt_run.py" --lib picoquic --binary "$WORK/rt_picoquic_select" --output "$WORK/results" "${VETH_COMMON[@]}" --profiles "$VETH_PROFILES" --ccs "$VETH_CCS" || true
        python3 "$ROOT/bench/rt/rt_run.py" --lib picoquic --binary "$WORK/rt_picoquic_select" --output "$WORK/results" "${VETH_COMMON[@]}" --profiles rtt10_loss1_j0,rtt50_loss1_j0 --ccs cubic:off,bbr:off || true
        python3 "$ROOT/bench/rt/rt_run.py" --lib picoquic-stock --binary "$WORK/rt_picoquic" --output "$WORK/results" "${VETH_COMMON[@]}" --profiles "$QUICK_PROFILES" --ccs cubic:off || true
        for build in stock select; do
            bin="$WORK/rt_picoquic"; if [[ "$build" == select ]]; then bin="$WORK/rt_picoquic_select"; fi
            python3 "$ROOT/bench/rt/rt_run.py" --lib "picoquic-strace-$build" --binary "$bin" --output "$WORK/results" "${VETH_COMMON[@]}" --reps 1 --profiles rtt50_loss1,shaped50_rtt50 --ccs cubic:off \
                --client-prefix "strace -f -c -o $WORK/results/strace-$build.txt" || true
        done
    fi
    sudo chown -R "$(id -u):$(id -g)" "$WORK/results" || true
    exit 0
fi

if [[ "${R11_MODE:-smoke}" == mild ]]; then
    MILD_ARGS=(--arch "$ARCH_NAME" --certificate "$WORK/server.crt" --private-key "$WORK/server.key"
        --profiles reorderm_rtt10,reorderm_rtt50,reorderm_rtt150 --ccs cubic:off,cubic:bdp --pin 2,3 --app-extra "--socket-buffer 8388608")
    python3 "$ROOT/bench/rt/rt_run.py" --lib "$LIB" --binary "$WORK/rt_$LIB" --output "$WORK/results" "${MILD_ARGS[@]}"
    if [[ "$LIB" == msquic ]]; then
        build_msquic_tolerant
        python3 "$ROOT/bench/rt/rt_run.py" --lib msquic-tolerant --binary "$WORK/rt_msquic_tolerant" --output "$WORK/results" "${MILD_ARGS[@]}"
    fi
    exit 0
fi

RUN_ARGS=(--lib "$LIB" --arch "$ARCH_NAME" --binary "$WORK/rt_$LIB" --certificate "$WORK/server.crt" --private-key "$WORK/server.key" --output "$WORK/results"
    --app-extra "--socket-buffer 8388608")
if [[ "${R11_MODE:-smoke}" == smoke ]]; then
    RUN_ARGS+=(--smoke --ccs cubic:off,cubic:bdp --pin 2,3)
else
    if [[ "${R11_MODE:-smoke}" == gate ]]; then
        RUN_ARGS+=(--profiles rtt10_j0,rtt10_loss0,rtt50_j0,rtt50_loss0)
    else
        RUN_ARGS+=(--profiles "$MATRIX_PROFILES")
    fi
    RUN_ARGS+=(--pin 2,3)
    if [[ "$LIB" == picoquic ]]; then
        RUN_ARGS+=(--ccs cubic:off,cubic:bdp,cubic-r:off,cubic-r:bdp)
    else
        if [[ "${R11_MODE:-smoke}" == gate ]]; then
            RUN_ARGS+=(--ccs cubic:off,cubic:bdp,bbr:off,bbr:bdp)
        else
            RUN_ARGS+=(--ccs cubic:off,cubic:bdp,bbr:bdp)
        fi
    fi
fi
python3 "$ROOT/bench/rt/rt_run.py" "${RUN_ARGS[@]}"

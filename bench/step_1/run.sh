#!/usr/bin/env bash
# Builds the bench in both checkouts, then runs them by turns and prints the medians.
set -euo pipefail
rounds=${1:-15}
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 30 -subj /CN=bench -keyout key.pem -out cert.pem 2>/dev/null
for v in before after; do
  cp probe/bench/step_1/step.cpp $v/bench/step_1.cpp
  cat >> $v/bench/CMakeLists.txt <<'CMAKE'
add_executable(bench_step_1 step_1.cpp)
target_link_libraries(bench_step_1 PRIVATE dv_core dv_quic)
CMAKE
  cmake -S $v -B build-$v -G Ninja -DCMAKE_BUILD_TYPE=Release -DDV_BUILD_BENCH=ON -DDV_BUILD_TESTS=OFF -DDV_BUILD_NODE=OFF -DDV_BUILD_BOARD_PROCESS=OFF -DDV_BUILD_QUIC=ON > /dev/null
  cmake --build build-$v --target bench_step_1 > build-$v.log || { tail -50 build-$v.log; exit 1; }
done
for i in $(seq "$rounds"); do
  order="before after"
  [ $((i % 2)) = 0 ] && order="after before"
  for v in $order; do
    dir=$(mktemp -d)
    ./build-$v/bench/bench_step_1 cert.pem key.pem "$dir" >> $v.txt
    rm -rf "$dir"
  done
done
python3 probe/bench/step_1/report.py before.txt after.txt | tee report.md

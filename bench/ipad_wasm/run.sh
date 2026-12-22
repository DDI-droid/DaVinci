#!/bin/bash
# Runs every engine in turn, round after round, so a slow moment on the machine hits all of them:
# run.sh <build folder> <folder of modules> <rounds> [launcher...]
set -euo pipefail
build=$1 modules=$2 rounds=$3
shift 3
bench() { local binary=$1; shift; "${launcher[@]+"${launcher[@]}"}" "$build/$binary" "$modules" "$@"; }
launcher=("$@")
for _ in $(seq "$rounds"); do
  bench bench_native "native" free
  bench bench_wasmi "Wasmi, limit on" limited
  bench bench_wasmi "Wasmi, limit off" free
  bench bench_wasmi "Wasmi, limit by the clock" clock
  bench bench_wasmi_capi "Wasmi's C API, limit off" free
  bench bench_wasm3 "wasm3, no limit" free
done
bench bench_wasmi_capi "Wasmi's C API, limit on" limited one-step

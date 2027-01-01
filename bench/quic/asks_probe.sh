#!/usr/bin/env bash
set -uo pipefail
mode=$1
head=$2
filter='sync: what code on an iPad fetches while a full board comes is asked for once*'
failures=0
idle_failures=0
busy_failures=0
missing=0
rounds=50
load=idle
pids=()
output=$(mktemp)
cleanup() {
  if [ -n "${pids[*]:-}" ]; then kill "${pids[@]}" 2>/dev/null || true; wait "${pids[@]}" 2>/dev/null || true; fi
  rm -f "$output"
}
trap cleanup EXIT
if [ "$mode" = linux ]; then rounds=200; fi
for round in $(seq 1 "$rounds"); do
  if [ "$mode" = linux ] && [ "$round" -eq 101 ]; then
    load=busy
    cores=$(nproc)
    for _ in $(seq 1 "$cores"); do (while :; do :; done) & pids+=("$!"); done
    echo "ASK_LOAD head=$head cores=$cores loops=${#pids[@]}"
  fi
  echo "ROUND_START head=$head mode=$mode round=$round load=$load utc=$(date -u +%FT%TZ)"
  if [ "$mode" = sim ]; then
    SIMCTL_CHILD_DV_ASK_DIAG=1 xcrun simctl spawn "$SIM_UDID" "$PWD/build-sim/tests/quic/dv_quic_tests" "-tc=$filter" --duration=true >"$output" 2>&1
  elif [ "$mode" = linux ]; then
    DV_ASK_DIAG=1 "$PWD/build-linux/tests/quic/dv_quic_tests" "-tc=$filter" --duration=true >"$output" 2>&1
  else
    DV_ASK_DIAG=1 "$PWD/build-mac/tests/quic/dv_quic_tests" "-tc=$filter" --duration=true >"$output" 2>&1
  fi
  status=$?
  grep -E 'ASK_RESULT|ASK_STEP|TREE_ASK|ASK_REPLIES|TEST CASE:|CHECK\(|ERROR|FATAL|test cases:|assertions:| s: sync:' "$output" || true
  if [ "$status" -ne 0 ]; then
    failures=$((failures + 1))
    if [ "$load" = busy ]; then busy_failures=$((busy_failures + 1)); else idle_failures=$((idle_failures + 1)); fi
  fi
  if ! grep -q 'ASK_RESULT ' "$output"; then missing=$((missing + 1)); tail -20 "$output"; fi
  echo "ROUND_END head=$head mode=$mode round=$round load=$load status=$status"
done
summary="ASK_SUMMARY head=$head mode=$mode rounds=$rounds failures=$failures idle_failures=$idle_failures busy_failures=$busy_failures missing_results=$missing"
echo "$summary"
if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then echo "$summary" >> "$GITHUB_STEP_SUMMARY"; fi

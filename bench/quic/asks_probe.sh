#!/usr/bin/env bash
set -uo pipefail
mode=$1
head=$2
filter='sync: what code on an iPad fetches while a full board comes is asked for once*'
failures=0
missing=0
output=$(mktemp)
trap 'rm -f "$output"' EXIT
for round in $(seq 1 50); do
  echo "ROUND_START head=$head mode=$mode round=$round utc=$(date -u +%FT%TZ)"
  if [ "$mode" = sim ]; then
    SIMCTL_CHILD_DV_ASK_DIAG=1 xcrun simctl spawn "$SIM_UDID" "$PWD/build-sim/tests/quic/dv_quic_tests" "-tc=$filter" --duration=true >"$output" 2>&1
  else
    DV_ASK_DIAG=1 "$PWD/build-mac/tests/quic/dv_quic_tests" "-tc=$filter" --duration=true >"$output" 2>&1
  fi
  status=$?
  grep -E 'ASK_RESULT|ASK_STEP|TREE_ASK|ASK_REPLIES|TEST CASE:|CHECK\(|ERROR|FATAL|test cases:|assertions:| s: sync:' "$output" || true
  if [ "$status" -ne 0 ]; then failures=$((failures + 1)); fi
  if ! grep -q 'ASK_RESULT ' "$output"; then missing=$((missing + 1)); fi
  echo "ROUND_END head=$head mode=$mode round=$round status=$status"
done
echo "ASK_SUMMARY head=$head mode=$mode rounds=50 failures=$failures missing_results=$missing"

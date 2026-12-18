#!/usr/bin/env bash
# Ledger row 27: the node's side in the macOS build and the iPad's in the iOS simulator build, two processes on this runner, exchange events, records and datagrams.
set -uo pipefail
NODE=${1:?usage: interop.sh MACOS_TESTS SIMULATOR_TESTS SIMULATOR_UDID}
IPAD=${2:?usage: interop.sh MACOS_TESTS SIMULATOR_TESTS SIMULATOR_UDID}
UDID=${3:?usage: interop.sh MACOS_TESTS SIMULATOR_TESTS SIMULATOR_UDID}
MEET="$RUNNER_TEMP/interop"
rm -rf "$MEET"
mkdir -p "$MEET"
DV_QUIC_INTEROP_ROLE=node DV_QUIC_INTEROP_DIR="$MEET" "$NODE" "-tc=quic interop*" --duration=true > "$MEET/node.log" 2>&1 &
NODE_PID=$!
SIMCTL_CHILD_DV_QUIC_INTEROP_ROLE=ipad SIMCTL_CHILD_DV_QUIC_INTEROP_DIR="$MEET" xcrun simctl spawn "$UDID" "$IPAD" "-tc=quic interop*" --duration=true > "$MEET/ipad.log" 2>&1
IPAD_STATUS=$?
wait "$NODE_PID"
NODE_STATUS=$?
echo "== the node's side, macOS build (exit $NODE_STATUS)"
cat "$MEET/node.log"
echo "== the iPad's side, iOS simulator build (exit $IPAD_STATUS)"
cat "$MEET/ipad.log"
for side in node ipad; do
    grep -q "INTEROP \[$side\]" "$MEET/$side.log" || { echo "the $side side did not run the exchange"; exit 1; }
    grep -q "Status: SUCCESS" "$MEET/$side.log" || { echo "the $side side failed"; exit 1; }
done
[[ $NODE_STATUS == 0 && $IPAD_STATUS == 0 ]]

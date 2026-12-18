#!/usr/bin/env bash
# The network-change proof: the test lets the first notices settle and writes the ready file, then this script changes the machine's network.
set -uo pipefail
BINARY=${1:?usage: network_change.sh dv_quic_tests}
READY="$RUNNER_TEMP/network-change.ready"
rm -f "$READY"
DV_QUIC_NETWORK_CHANGE_READY="$READY" "$BINARY" "-tc=quic reach: the system's own notice*" --duration=true &
TEST=$!
for _ in $(seq 1 60); do
    [[ -f "$READY" ]] && break
    sleep 1
done
IFACE=$(route -n get default | awk '/interface:/ {print $2}')
echo "$(date +%T) the test is ready: $IFACE, the default route's interface, is marked expensive, as a phone hotspot is, then not"
sudo ifconfig "$IFACE" expensive
sleep 10
sudo ifconfig "$IFACE" -expensive
wait "$TEST"
STATUS=$?
echo "$(date +%T) the test ended with $STATUS"
exit "$STATUS"

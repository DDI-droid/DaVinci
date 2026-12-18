#!/usr/bin/env bash
# The network-change proof: the test lets the first notices settle and writes the ready file, then this script changes the machine's network.
set -uo pipefail
BINARY=${1:?usage: network_change.sh dv_quic_tests [SIMULATOR_UDID]}
UDID=${2:-}
READY="$RUNNER_TEMP/network-change.ready"
rm -f "$READY"
FILTER="-tc=quic reach: the system's own notice*"
if [[ -n "$UDID" ]]; then
    SIMCTL_CHILD_DV_QUIC_NETWORK_CHANGE_READY="$READY" xcrun simctl spawn "$UDID" "$BINARY" "$FILTER" --duration=true &
else
    DV_QUIC_NETWORK_CHANGE_READY="$READY" "$BINARY" "$FILTER" --duration=true &
fi
TEST=$!
for _ in $(seq 1 60); do
    [[ -f "$READY" ]] && break
    sleep 1
done
IFACE=$(route -n get default | awk '/interface:/ {print $2}')
running() { kill -0 "$TEST" 2> /dev/null; }
echo "$(date +%T) the test is ready: $IFACE, the default route's interface, is marked expensive, as a phone hotspot is, then not"
sudo ifconfig "$IFACE" expensive && sleep 10 && sudo ifconfig "$IFACE" -expensive
sleep 5
if running; then
    echo "$(date +%T) not noticed yet: a pair of fake ethernet interfaces comes up with addresses"
    sudo ifconfig feth0 create && sudo ifconfig feth1 create && sudo ifconfig feth0 peer feth1
    sudo ifconfig feth0 inet 192.0.2.1/24 up
    sudo ifconfig feth1 inet 192.0.2.2/24 up
    sleep 15
fi
if running; then
    echo "$(date +%T) not noticed yet: an address is added to $IFACE"
    sudo ifconfig "$IFACE" alias 198.51.100.77 255.255.255.255
    sleep 15
    sudo ifconfig "$IFACE" -alias 198.51.100.77
fi
wait "$TEST"
STATUS=$?
sudo ifconfig feth0 destroy 2> /dev/null
sudo ifconfig feth1 destroy 2> /dev/null
echo "$(date +%T) the test ended with $STATUS"
exit "$STATUS"

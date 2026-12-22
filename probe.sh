# probe.sh binary: overtake (reading all, then a few reads a pass) and hub in the simulator, with and without the raised priority in turns, then with events sent behind bulk.
SIM=$1
one() { # raised|default, old|new, filter, break
  env=()
  [ $1 = default ] && env+=(SIMCTL_CHILD_DV_PROOF_DEFAULT=1)
  [ $2 = old ] && env+=(SIMCTL_CHILD_DV_PROOF_OLD=1)
  [ -n "${4:-}" ] && env+=(SIMCTL_CHILD_DV_BREAK_EVENTS=1)
  echo "PROBE $1 $2 [${3:0:14}] ${4:-whole} load=$(sysctl -n vm.loadavg)"
  env "${env[@]+"${env[@]}"}" xcrun simctl spawn "$SIM_UDID" "$SIM" -tc="$3" 2>&1 | grep -E "PROOF|FIT (overtake|hub)|ERROR:|values: |test cases:" || echo "  no line"
}
OVERTAKE="quic fit: overtake"; HUB="quic reach: one stack sends bulk on eight links*"
for i in $(seq 1 20); do
  if [ $(( i % 2 )) = 1 ]; then ORDER="raised default"; else ORDER="default raised"; fi
  for set in $ORDER; do one $set old "$OVERTAKE"; done
  for set in $ORDER; do one $set new "$OVERTAKE"; done
  for set in $ORDER; do one $set new "$HUB"; done
done
for i in 1 2 3; do for set in raised default; do one $set new "$OVERTAKE" broken; one $set new "$HUB" broken; done; done
exit 0

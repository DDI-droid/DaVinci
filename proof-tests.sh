# proof-tests.sh binary linux|mac|sim seconds: the two tests as they are for that long, then each with its subject broken.
BIN=$1; ON=$2; END=$(( $(date +%s) + $3 ))
HOST="quic reach: a host name is resolved*"; REFUSED="sync: an answer to a refused change*"
one() { # break or none, filter
  echo "PROOF $ON $1 [$2]"
  if [ "$ON" = sim ]; then env "SIMCTL_CHILD_$1=1" xcrun simctl spawn "$SIM_UDID" "$BIN" -tc="$2" 2>&1; else env "$1=1" "$BIN" -tc="$2" 2>&1; fi | grep -E "REACH host_name|ERROR:|values: |test cases:"
}
while [ "$(date +%s)" -lt "$END" ]; do one NOTHING "$HOST"; one NOTHING "$REFUSED"; done
for i in 1 2 3; do one DV_BREAK_LOOKUP "$HOST"; one DV_BREAK_TIE "$REFUSED"; done
exit 0

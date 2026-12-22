# proof-tests.sh binary linux|mac|sim seconds: the repaired tests as they are for that long, then each with its subject broken.
BIN=$1; ON=$2; END=$(( $(date +%s) + $3 ))
HOST="quic reach: a host name is resolved*"; HOOK="quic reach: a key hook that is slow holds up neither*"; CREDIT="quic fit: a finished record*"
one() { # break or none, filter
  echo "PROOF $ON $1"
  if [ "$ON" = sim ]; then env "SIMCTL_CHILD_$1=1" xcrun simctl spawn "$SIM_UDID" "$BIN" -tc="$2" 2>&1; else env "$1=1" "$BIN" -tc="$2" 2>&1; fi | grep -E "REACH (host_name|slow_hook)|FIT idle_credit|ERROR:|values: |test cases:"
}
while [ "$(date +%s)" -lt "$END" ]; do one NOTHING "$HOST"; one NOTHING "$HOOK"; one NOTHING "$CREDIT"; done
for i in 1 2 3; do one DV_BREAK_LOOKUP "$HOST"; one DV_BREAK_HOOK "$HOOK"; one DV_BREAK_CREDIT "$CREDIT"; done
exit 0

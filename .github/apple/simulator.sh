#!/usr/bin/env bash
# Boots an iPad simulator, an iPhone where the runner has none, and puts its id in SIM_UDID for the steps after.
set -euo pipefail
xcrun simctl list devices available
LINE=$(xcrun simctl list devices available | grep -E 'iPad' | head -1 || true)
[[ -n "$LINE" ]] || LINE=$(xcrun simctl list devices available | grep -E 'iPhone' | head -1)
UDID=$(echo "$LINE" | sed -E 's/.*\(([0-9A-Fa-f-]{36})\).*/\1/')
echo "simulator: $LINE"
xcrun simctl boot "$UDID" || true
xcrun simctl bootstatus "$UDID" -b
echo "SIM_UDID=$UDID" >> "$GITHUB_ENV"

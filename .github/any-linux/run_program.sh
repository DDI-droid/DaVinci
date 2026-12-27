#!/usr/bin/env bash
# The archive's node, started as the README says for programs, runs one, and agents' code reads its exit code.
set -euo pipefail
programs=$(realpath "${1:?usage: run_program.sh UNPACKED_ARCHIVE}")
here=$(dirname "$(realpath "$0")")
cd "$(mktemp -d)"

systemd-run --user --scope -p Delegate=yes "$programs/davinci-node" --board board --all-interfaces > node.log 2>&1 &
node=$!
trap 'kill "$node" || true; wait "$node" || true; cat node.log' EXIT
for _ in $(seq 90); do
    if "$programs/davinci-clang" --board board --status 2>/dev/null | grep -q attached; then break; fi
    sleep 1
done

"$programs/davinci-clang" --board board "$here/program.cpp"
said=
for _ in $(seq 30); do
    said=$("$programs/davinci-clang" --board board "$here/program_state.cpp")
    if [ -n "$said" ]; then break; fi
    sleep 1
done
echo "$said"
[ "$said" = "the program ended with 7" ]

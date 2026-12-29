#!/usr/bin/env bash
# The archive's node, started as the README says for programs, runs one whose exit code agents' code reads, and one with a window.
set -euo pipefail
programs=$(realpath "${1:?usage: run_program.sh UNPACKED_ARCHIVE WAYLAND_CLIENT}")
client=$(realpath "${2:?usage: run_program.sh UNPACKED_ARCHIVE WAYLAND_CLIENT}")
here=$(dirname "$(realpath "$0")")
cd "$(mktemp -d)"

PATH="$(dirname "$client"):$PATH" systemd-run --user --scope -p Delegate=yes "$programs/davinci-node" --board board --all-interfaces > node.log 2>&1 &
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

"$programs/davinci-clang" --board board "$here/window.cpp"
for _ in $(seq 30); do
    if grep -qx "mapped 640x360" node.log; then exit; fi
    sleep 1
done
echo "the program found no display of 640x360"
exit 1

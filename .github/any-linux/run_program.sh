#!/usr/bin/env bash
# The archive's node, started as the README says for programs, runs one whose exit code agents' code reads, two with a window, and one under the Vulkan hook.
set -euo pipefail
programs=$(realpath "${1:?usage: run_program.sh UNPACKED_ARCHIVE BUILT_TESTS}")
tests=$(realpath "${2:?usage: run_program.sh UNPACKED_ARCHIVE BUILT_TESTS}")
here=$(dirname "$(realpath "$0")")
cd "$(mktemp -d)"

PATH="$tests/compositor:$tests/process:$PATH" systemd-run --user --scope -p Delegate=yes "$programs/davinci-node" --board board --all-interfaces --no-port-mapping > node.log 2>&1 &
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

# Runs a command each second until it says the line.
says() {
    for _ in $(seq 30); do
        if "${@:2}" | grep -x "$1"; then return; fi
        sleep 1
    done
    echo "nothing said: $1"
    return 1
}
"$programs/davinci-clang" --board board "$here/window.cpp"
says "mapped 640x360" cat node.log
says "configured 640x360" cat node.log
says "the program ended with 0" "$programs/davinci-clang" --board board "$here/program_state.cpp"
says '.*Insert instance layer "VK_LAYER_DAVINCI_hook".*' cat node.log

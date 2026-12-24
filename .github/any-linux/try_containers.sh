#!/usr/bin/env bash
# Runs one archive in the images named, side by side: in each the node starts, and agent code compiles, runs and prints.
set -uo pipefail
archive=$(realpath "${1:?usage: try_containers.sh ARCHIVE IMAGE...}")
shift
here=$(dirname "$(realpath "$0")")
logs=$(mktemp -d)
# Unpacked here, because openSUSE's image has no tar.
unpacked=$(mktemp -d)
tar xzf "$archive" -C "$unpacked"
programs=$(basename "$unpacked"/*)

for image in "$@"; do
    log=$logs/${image//[\/:]/_}
    (
        docker run --rm -v "$unpacked/$programs:/root/$programs:ro" -v "$here:/any-linux:ro" "$image" sh /any-linux/in_container.sh > "$log" 2>&1
        echo $? > "$log.code"
    ) &
done
wait

failed=0
for image in "$@"; do
    log=$logs/${image//[\/:]/_}
    code=$(cat "$log.code")
    [ "$code" = 0 ] && result=passed || { result="FAILED ($code)"; failed=1; }
    echo "== $image: $result"
    cat "$log"
    echo "| $image | $(sed -n 's/^system: //p' "$log") | $result |" >> "${GITHUB_STEP_SUMMARY:-/dev/null}"
done
exit "$failed"

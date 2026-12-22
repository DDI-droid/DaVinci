#!/bin/bash
# Times the compile step: compile_step.sh <folder>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$1
mkdir -p "$out"
time_compile() {
  local label=$1 file=$2
  shift 2
  "$here/snippet.sh" "$out/$file" "$@"
  for _ in $(seq 9); do
    local start=$(date +%s%N)
    "$here/snippet.sh" "$out/$file" "$@"
    echo "RESULT|clang 18|$label|$((($(date +%s%N) - start) / 1000000))|ms"
  done
  echo "RESULT|clang 18|$label, size|$(stat -c %s "$out/$file")|bytes"
}
time_compile "snippet" snippet.wasm
time_compile "snippet with the standard library's headers" snippet_std.wasm -DWITH_STANDARD_LIBRARY

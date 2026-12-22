#!/bin/bash
# What the main node would run for a snippet: snippet.sh <output> [more flags]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$1
shift
clang++-18 --target=wasm32-wasi -std=c++20 -O2 -fno-exceptions -fno-rtti -ffp-contract=off -Xclang -fincremental-extensions \
  -I"$here/snippet" -I"$here/programs" -nostartfiles -Wl,--no-entry -Wl,--strip-all "$@" "$here/snippet/snippet.cpp" -o "$out"

#!/bin/bash
# Compiles every program to WebAssembly: modules.sh <folder>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$1
mkdir -p "$out"
flags=(--target=wasm32 -std=c++20 -O2 -nostdlib -fno-exceptions -fno-rtti -ffp-contract=off -Wall -Wno-unused-function
       -Wl,--no-entry -Wl,--allow-undefined -Wl,--strip-all)
for program in bulk grid fall loops small large; do
  clang++-18 "${flags[@]}" "$here/programs/$program.cpp" -o "$out/$program.wasm"
done
"$here/snippet.sh" "$out/snippet.wasm"
ls -l "$out"

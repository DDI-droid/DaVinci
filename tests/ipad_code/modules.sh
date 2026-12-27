#!/bin/bash
# Compiles agents' code for the iPad as the main node will: modules.sh <output folder>
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
include=$here/../../core/include
module=$include/davinci/ipad_code/module
compile() { clang++-18 "@$module/flags.txt" -Werror -I"$module" -I"$include" -I"$here/code" "$1" -o "$2"; }

mkdir -p "$1"
for source in "$here"/code/*.cpp; do
  name=$(basename "$source" .cpp)
  compile "$source" "$1/$name.wasm"
  echo "$name: $(wc -c < "$1/$name.wasm") bytes"
done

# What an iPad can't do doesn't compile, and the message says why.
for source in "$here"/refused/*.cpp; do
  expected=$(sed -n '1s|^// expect: ||p' "$source")
  if said=$(compile "$source" /dev/null 2>&1); then
    echo "$source compiled, but must be refused: $expected"
    exit 1
  fi
  if ! grep -qF "$expected" <<< "$said"; then
    echo "$source was refused without saying: $expected"
    echo "$said"
    exit 1
  fi
  echo "$(basename "$source") is refused: $expected"
done

#!/bin/bash
# What each engine adds to a stripped app: size.sh <build folder>
set -euo pipefail
base=
for engine in none wasmi wasmi_capi wasm3; do
  cp "$1/size_$engine" "$1/stripped_$engine"
  strip "$1/stripped_$engine"
  bytes=$(wc -c < "$1/stripped_$engine")
  base=${base:-$bytes}
  echo "RESULT|size|$engine|$bytes|bytes"
  echo "RESULT|size|$engine adds|$((bytes - base))|bytes"
done

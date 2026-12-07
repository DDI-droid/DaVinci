#!/bin/bash
cd "$(dirname "$0")"
PREFIX=/home/anshulthakur/davinci/spikes/extensibility-bench/local/prefix
export LD_LIBRARY_PATH="$PREFIX/usr/lib/x86_64-linux-gnu:$PREFIX/usr/lib/llvm-18/lib"
CLANGXX="$PREFIX/usr/bin/clang++-18"
echo "clang++-18 version:"
"$CLANGXX" --version
echo "--- one-shot compile+link+run latency, snippet.cpp, 8 runs ---"
for i in 1 2 3 4 5 6 7 8; do
  t0=$(date +%s.%N)
  "$CLANGXX" -O2 snippet.cpp -o snippet_bin
  t1=$(date +%s.%N)
  ./snippet_bin
  t2=$(date +%s.%N)
  python3 -c "print(f'compile: {($t1-$t0)*1000:.2f} ms, run: {($t2-$t1)*1000:.3f} ms')"
done

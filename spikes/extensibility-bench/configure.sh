#!/bin/bash
set -e
export PATH="$HOME/davinci/spikes/extensibility-bench/local/prefix/usr/bin:$PATH"
cd ~/davinci/spikes/extensibility-bench/llvm-project
mkdir -p build && cd build
cmake -G Ninja ../llvm \
  -DLLVM_ENABLE_PROJECTS=clang \
  -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_TARGETS_TO_BUILD=X86 \
  -DLLVM_PARALLEL_LINK_JOBS=2 \
  -DLLVM_ENABLE_ASSERTIONS=OFF \
  -DLLVM_ENABLE_TERMINFO=OFF \
  -DLLVM_ENABLE_ZSTD=OFF

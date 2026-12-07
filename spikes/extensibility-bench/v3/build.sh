set -e
V3=~/davinci/spikes/extensibility-bench/v3
P=~/davinci/spikes/extensibility-bench/v2/prefix
L=$P/usr/lib/llvm-18
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
CXX=$L/bin/clang++
DEFS="-D_GNU_SOURCE -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS"
cd $V3
$CXX -std=c++20 -O2 $DEFS -I$L/include -I$V3/src \
  -DRESOURCE_DIR="\"$L/lib/clang/18\"" -DSRC_DIR="\"$V3/src\"" \
  src/bench_v3.cpp -o bin/bench_v3 \
  -L$L/lib -lclang-cpp -lLLVM -rdynamic -Wl,-rpath,$L/lib
echo built

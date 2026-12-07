set -e
V2=~/davinci/spikes/extensibility-bench/v2
P=$V2/prefix
L=$P/usr/lib/llvm-18
WIN=/mnt/c/Users/AnshulThakur/AppData/Local/Temp/claude/c2a12a380efb20d9/cd3a0071-45bb-48e4-b89e-d3309276f7d9/scratchpad/benchv2
mkdir -p $V2/src $V2/bin
cp $WIN/src/* $V2/src/
cd $V2
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
export PATH=$P/usr/bin:$PATH
CXX=$L/bin/clang++
CC=$L/bin/clang
LLVMLIB=$(ls $L/lib | grep -E '^libLLVM(-18)?\.so$' | head -1 | sed 's/^lib//;s/\.so$//')
echo "linking against -l$LLVMLIB"
DEFS="-D_GNU_SOURCE -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS"

step=${1:-all}
if [ $step = all ] || [ $step = host ]; then
  $CXX -std=c++20 -O2 $DEFS -I$L/include -I$V2/src \
    -DRESOURCE_DIR="\"$L/lib/clang/18\"" -DSRC_DIR="\"$V2/src\"" \
    src/bench_interp.cpp -o bin/bench_interp \
    -L$L/lib -lclang-cpp -l$LLVMLIB -rdynamic -Wl,-rpath,$L/lib
  echo "built bench_interp"
fi
if [ $step = all ] || [ $step = aot ]; then
  for o in O0 O2; do
    $CXX -std=c++20 -$o -c src/tick_impl.cpp -o bin/tick_impl_$o.o
    $CXX -std=c++20 -O2 src/tick_native.cpp bin/tick_impl_$o.o -o bin/tick_aot_$o
  done
  echo "built aot"
fi
if [ $step = all ] || [ $step = wasm ]; then
  $CC --target=wasm32 -O2 -nostdlib -fno-exceptions -x c++ \
    -Wl,--no-entry -Wl,--export=wasm_init -Wl,--export=wasm_tick -Wl,--export=wasm_checksum \
    -o bin/tick.wasm src/tick_wasm.cpp
  [ -d wasm3 ] || git clone -q --depth 1 https://github.com/wasm3/wasm3
  (cd wasm3 && git log -1 --format='wasm3 %h %cs')
  $CC -O3 -w -I wasm3/source wasm3/source/*.c src/wasm3_tick.c -o bin/wasm3_tick -lm
  ls -la bin/tick.wasm bin/wasm3_tick
fi

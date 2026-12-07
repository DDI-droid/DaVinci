set -e
V2=~/davinci/spikes/extensibility-bench/v2
P=$V2/prefix
L=$P/usr/lib/llvm-18
WIN=/mnt/c/Users/AnshulThakur/AppData/Local/Temp/claude/c2a12a380efb20d9/cd3a0071-45bb-48e4-b89e-d3309276f7d9/scratchpad/benchv2
cp $WIN/src/* $V2/src/
cd $V2
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
export PATH=$P/usr/bin:$PATH
CXX=$L/bin/clang++
CC=$L/bin/clang
NC="-ffp-contract=off"
step=${1:-all}

if [ $step = all ] || [ $step = native ]; then
  $CXX -std=c++20 -O2 -c src/tick_impl.cpp -o bin/n_brute.o
  $CXX -std=c++20 -O2 $NC -c src/grid_impl.cpp -o bin/n_grid.o
  $CXX -std=c++20 -O2 $NC -fPIC -c src/bulk_host.cpp -o bin/n_bulkhost.o
  $CXX -std=c++20 -O2 $NC -c src/bulk_prog.cpp -o bin/n_bulkprog.o
  $CXX -std=c++20 -O2 $NC src/run_native.cpp bin/n_brute.o bin/n_grid.o bin/n_bulkhost.o bin/n_bulkprog.o -o bin/run_native
  $CXX -shared bin/n_bulkhost.o -o bin/libdvbulk.so
  echo "built native + libdvbulk.so"
fi
if [ $step = all ] || [ $step = wasm ]; then
  W="--target=wasm32 -O2 -nostdlib -fno-exceptions $NC -x c++ -Wl,--no-entry"
  $CC $W -Wl,--export=wasm_init -Wl,--export=wasm_tick -Wl,--export=wasm_grid_tick -Wl,--export=wasm_checksum -o bin/tick2.wasm src/tick2_wasm.cpp
  $CC $W -Wl,--allow-undefined -Wl,--export=dv_bulk_prepare -Wl,--export=dv_bulk_tick -Wl,--export=dv_call_bench -o bin/bulk.wasm src/bulk_wasm.cpp
  ls -la bin/tick2.wasm bin/bulk.wasm
fi
if [ $step = all ] || [ $step = wasm3 ]; then
  mkdir -p bin/w3
  ls wasm3/source/*.c | xargs -P4 -I{} sh -c 'f={}; $0 -O3 -w -I wasm3/source -c $f -o bin/w3/$(basename $f .c).o' $CC
  $CXX -std=c++20 -O2 -I wasm3/source src/wasm_run.cpp bin/w3/*.o bin/n_bulkhost.o -o bin/wasm3_run
  echo "built wasm3_run"
fi
if [ $step = all ] || [ $step = wamr ]; then
  [ -d wamr ] || git clone -q --depth 1 https://github.com/bytecodealliance/wasm-micro-runtime wamr
  (cd wamr && git log -1 --format='wamr %h %cs')
  cmake -S wamr/product-mini/platforms/linux -B wamr-build -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=$CC -DCMAKE_CXX_COMPILER=$CXX \
    -DWAMR_BUILD_INTERP=1 -DWAMR_BUILD_FAST_INTERP=1 -DWAMR_BUILD_AOT=0 -DWAMR_BUILD_JIT=0 -DWAMR_BUILD_FAST_JIT=0 \
    -DWAMR_BUILD_LIBC_WASI=0 -DWAMR_BUILD_LIBC_BUILTIN=0 -DWAMR_BUILD_SIMD=0 > wamr-cmake.log 2>&1 || { tail -20 wamr-cmake.log; exit 1; }
  cmake --build wamr-build -j4 --target vmlib > wamr-build.log 2>&1 || { tail -30 wamr-build.log; exit 1; }
  ls wamr-build/*.a
  $CXX -std=c++20 -O2 -DUSE_WAMR -I wamr/core/iwasm/include src/wasm_run.cpp bin/n_bulkhost.o wamr-build/libiwasm.a -lpthread -lm -ldl -o bin/wamr_run
  echo "built wamr_run"
fi
if [ $step = all ] || [ $step = host ]; then
  bash $WIN/build.sh host 2>&1 | tail -1
fi
echo "python: $(python3 --version 2>&1)"; python3 -c 'import numpy' 2>&1 | tail -1; echo "cargo: $(which cargo rustc 2>&1 || echo missing)"

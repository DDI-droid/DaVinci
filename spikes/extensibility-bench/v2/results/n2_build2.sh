set -e
V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
cd $V2
X="$L/bin/clang++ --target=aarch64-linux-gnu -std=c++20 -O2"
$X -c src/tick_impl.cpp -o bin/a64_brute.o
$X -ffp-contract=off -c src/grid_impl.cpp -o bin/a64_grid.o
$X -ffp-contract=off -fPIC -c src/bulk_host.cpp -o bin/a64_bulkhost.o
$X -ffp-contract=off -c src/bulk_prog.cpp -o bin/a64_bulkprog.o
R=Documents/Anshul/davinci/spikes/extensibility-bench/v2
scp -F /tmp/sshcfg -q src/* sutradhar-n2:$R/src/
scp -F /tmp/sshcfg -q bin/a64_*.o bin/tick2.wasm bin/bulk.wasm sutradhar-n2:$R/bin/
ssh -F /tmp/sshcfg sutradhar-n2 'bash -s' <<'REMOTE'
set -e
S=~/Documents/Anshul/davinci/spikes/extensibility-bench
B=$S/llvm-project/build
W=$S/v2
cd $W
NI="nice -n 19"
$NI g++ -std=c++20 -O2 -ffp-contract=off src/run_native.cpp bin/a64_brute.o bin/a64_grid.o bin/a64_bulkhost.o bin/a64_bulkprog.o -o bin/run_native
mkdir -p bin/w3
for f in wasm3/source/*.c; do $NI gcc -O3 -w -I wasm3/source -c $f -o bin/w3/$(basename $f .c).o; done
$NI g++ -std=c++20 -O2 -I wasm3/source src/wasm_run.cpp bin/w3/*.o bin/a64_bulkhost.o -o bin/wasm3_run
echo "built run_native, wasm3_run"
if [ ! -d wamr ]; then timeout 120 git clone -q --depth 1 https://github.com/bytecodealliance/wasm-micro-runtime wamr || echo "wamr clone failed"; fi
if [ -d wamr ]; then
  (cd wamr && git log -1 --format='wamr %h %cs')
  cmake -S wamr/product-mini/platforms/linux -B wamr-build -DCMAKE_BUILD_TYPE=Release \
    -DWAMR_BUILD_INTERP=1 -DWAMR_BUILD_FAST_INTERP=1 -DWAMR_BUILD_AOT=0 -DWAMR_BUILD_JIT=0 -DWAMR_BUILD_FAST_JIT=0 \
    -DWAMR_BUILD_LIBC_WASI=0 -DWAMR_BUILD_LIBC_BUILTIN=0 -DWAMR_BUILD_SIMD=0 > wamr-cmake.log 2>&1 || { tail -20 wamr-cmake.log; exit 1; }
  $NI /usr/bin/time -f "wamr build maxrss=%MKB %es" cmake --build wamr-build -j1 --target vmlib > wamr-build.log 2>&1 || { tail -30 wamr-build.log; exit 1; }
  tail -1 wamr-build.log
  $NI g++ -std=c++20 -O2 -DUSE_WAMR -I wamr/core/iwasm/include src/wasm_run.cpp bin/a64_bulkhost.o wamr-build/libiwasm.a -lpthread -lm -ldl -o bin/wamr_run
  echo "built wamr_run"
fi
DEFS="-D_GNU_SOURCE -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS"
$NI /usr/bin/time -f "compile maxrss=%MKB %es" g++ -std=c++20 -O2 -fno-rtti $DEFS -I$B/include -I$S/llvm-project/llvm/include -I$S/llvm-project/clang/include -I$B/tools/clang/include -I$W/src -DRESOURCE_DIR="\"$B/lib/clang/18\"" -DSRC_DIR="\"$W/src\"" -c src/bench_interp.cpp -o bin/bench_interp.o
cd $B && $NI /usr/bin/time -f "link maxrss=%MKB %es" bash $W/link.sh
ls -la $W/bin | grep -E 'run_native|wasm3_run|wamr_run|bench_interp$'
REMOTE

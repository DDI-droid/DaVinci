V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18; B=$V2/bin
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
cd $V2
$B/tick_aot_O2 aot-O2 10
$B/wasm3_tick $B/tick.wasm 5
$P/usr/bin/lua5.4 src/tick.lua flat 2
$B/bench_interp tick O0 5 2>&1 | tail -5
$B/bench_interp tick O2 5 2>&1 | tail -5
$B/bench_interp tick O2pm 5 2>&1 | tail -5
$B/bench_interp snippets O0 5 2>&1 | tail -30

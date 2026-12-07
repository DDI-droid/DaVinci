V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18; B=$V2/bin
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
export PATH=$P/usr/bin:$PATH
cd $V2
echo "== machine"; lscpu | grep -E 'Model name|^CPU\(s\)'; uname -r; free -m | head -2; uptime
echo "== wasm compile cost (clang -> wasm32, offline step)"
for i in 1 2 3; do /usr/bin/time -f "%e s" $L/bin/clang --target=wasm32 -O2 -nostdlib -fno-exceptions -x c++ -Wl,--no-entry -Wl,--export=wasm_init -Wl,--export=wasm_tick -Wl,--export=wasm_checksum -o /tmp/t.wasm src/tick_wasm.cpp; done
echo "== tick"
$B/tick_aot_O2 aot-O2 100
$B/tick_aot_O0 aot-O0 20
$B/bench_interp tick O0 30 2>/dev/null
$B/bench_interp tick O2 100 2>/dev/null
$B/bench_interp tick O2pm 100 2>/dev/null
$B/wasm3_tick $B/tick.wasm 20
$P/usr/bin/lua5.4 src/tick.lua flat 6
$P/usr/bin/lua5.4 src/tick.lua obj 6
$B/tick_aot_O2 aot-O2-again 100
echo "== snippets O0"; $B/bench_interp snippets O0 500 2>snip_O0.err
echo "== snippets O2"; $B/bench_interp snippets O2 500 2>snip_O2.err
echo "== live O0"; $B/bench_interp live O0 2>/dev/null
echo "== live O2"; $B/bench_interp live O2 2>/dev/null
for c in nullderef recover_toplevel recover_tick throw_init throw_tick undo_live; do
  echo "--- crash $c"; timeout 60 $B/bench_interp crash $c 2>/dev/null; echo "EXIT $c = $?"
done
echo "== done"; free -m | head -2

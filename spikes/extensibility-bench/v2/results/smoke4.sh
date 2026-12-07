V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18; B=$V2/bin
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
cd $V2
N=1000
for m in brute grid bulk; do $B/run_native $m $N 5; done
$B/bench_interp tick2 O2 brute $N 5 2>/dev/null
$B/bench_interp tick2 O2 grid $N 5 2>/dev/null
for r in wasm3_run wamr_run; do
  $B/$r $B/tick2.wasm brute $N 3; $B/$r $B/tick2.wasm grid $N 5; $B/$r $B/bulk.wasm bulk $N 5; $B/$r $B/bulk.wasm callbench 1000000 0
done
python3 src/tick.py grid $N 3
python3 src/tick.py bulk $N 5 $B/libdvbulk.so
python3 src/tick.py callbench 0 0 $B/libdvbulk.so
python3 src/tick.py brute $N 1

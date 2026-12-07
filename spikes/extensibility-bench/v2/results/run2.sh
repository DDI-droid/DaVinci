V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18; B=$V2/bin
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
cd $V2
echo "== machine"; lscpu | grep -m1 'Model name'; uptime
tk() { case "$1:$2" in brute:1000) echo 200;; brute:10000) echo 50;; brute:100000) echo 10;;
  wbrute:1000) echo 20;; wbrute:10000) echo 5;; wbrute:100000) echo 3;;
  grid:1000) echo 500;; grid:10000) echo 200;; grid:100000) echo 50;;
  wgrid:1000) echo 200;; wgrid:10000) echo 50;; wgrid:100000) echo 10;;
  pgrid:1000) echo 50;; pgrid:10000) echo 10;; pgrid:100000) echo 3;;
  pbrute:1000) echo 3;; pbrute:10000) echo 3;; esac; }
for N in 1000 10000 100000; do
  echo "== N=$N"
  $B/run_native brute $N $(tk brute $N)
  $B/bench_interp tick2 O2 brute $N $(tk brute $N) 2>/dev/null
  $B/run_native grid $N $(tk grid $N)
  $B/bench_interp tick2 O2 grid $N $(tk grid $N) 2>/dev/null
  $B/run_native bulk $N $(tk grid $N)
  for r in wasm3_run wamr_run; do
    $B/$r $B/tick2.wasm brute $N $(tk wbrute $N)
    $B/$r $B/tick2.wasm grid $N $(tk wgrid $N)
    $B/$r $B/bulk.wasm bulk $N $(tk grid $N)
  done
  python3 src/tick.py grid $N $(tk pgrid $N)
  python3 src/tick.py bulk $N $(tk grid $N) $B/libdvbulk.so
  [ $N -lt 100000 ] && python3 src/tick.py brute $N $(tk pbrute $N)
done
echo "== per-call overhead"
for r in wasm3_run wamr_run; do $B/$r $B/bulk.wasm callbench 10000000 0; done
python3 src/tick.py callbench 0 0 $B/libdvbulk.so
uptime
echo "== python brute 100k (1 tick)"
python3 src/tick.py brute 100000 1
uptime

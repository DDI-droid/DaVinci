ssh -F /tmp/sshcfg sutradhar-n2 'bash -s' <<'REMOTE'
W=~/Documents/Anshul/davinci/spikes/extensibility-bench/v2
cd $W; B=$W/bin
ulimit -c 0
CORE=$(awk '/^processor/{p=$3} /CPU part/ && $4=="0xd85"{print p; exit}' /proc/cpuinfo)
echo "== n2 pinned cpu$CORE (Cortex-X925), nice 10"; uptime
R="nice -n 10 taskset -c $CORE"
tk() { case "$1:$2" in brute:1000) echo 200;; brute:10000) echo 50;; brute:100000) echo 10;;
  wbrute:1000) echo 20;; wbrute:10000) echo 5;; wbrute:100000) echo 3;;
  grid:1000) echo 500;; grid:10000) echo 200;; grid:100000) echo 50;;
  wgrid:1000) echo 200;; wgrid:10000) echo 50;; wgrid:100000) echo 10;; esac; }
for N in 1000 10000 100000; do
  echo "== N=$N"
  $R $B/run_native brute $N $(tk brute $N)
  $R $B/bench_interp tick2 O2 brute $N $(tk brute $N) 2>/dev/null
  $R $B/run_native grid $N $(tk grid $N)
  $R $B/bench_interp tick2 O2 grid $N $(tk grid $N) 2>/dev/null
  $R $B/run_native bulk $N $(tk grid $N)
  for r in wasm3_run wamr_run; do
    $R $B/$r $B/tick2.wasm brute $N $(tk wbrute $N)
    $R $B/$r $B/tick2.wasm grid $N $(tk wgrid $N)
    $R $B/$r $B/bulk.wasm bulk $N $(tk grid $N)
  done
done
echo "== per-call overhead"
for r in wasm3_run wamr_run; do $R $B/$r $B/bulk.wasm callbench 10000000 0; done
uptime
REMOTE

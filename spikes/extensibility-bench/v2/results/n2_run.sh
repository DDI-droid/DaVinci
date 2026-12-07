ssh -F /tmp/sshcfg sutradhar-n2 'bash -s' <<'REMOTE'
W=~/Documents/Anshul/davinci/spikes/extensibility-bench/v2
cd $W
ulimit -c 0
CORE=$(awk '/^processor/{p=$3} /CPU part/ && $4=="0xd85"{print p; exit}' /proc/cpuinfo)
echo "== machine: $(lscpu | grep -m1 'Model name' | sed 's/ \+/ /g'), pinned to cpu$CORE (X925), nice 10"; uptime; free -m | head -2
R="nice -n 10 taskset -c $CORE"
$R bin/tick_aot_gcc_O2 aot-gcc-O2 100
$R bin/tick_aot_gcc_O0 aot-gcc-O0 20
$R bin/bench_interp tick O0 30 2>/dev/null
$R bin/bench_interp tick O2 100 2>/dev/null
$R bin/bench_interp tick O2pm 100 2>/dev/null
$R bin/wasm3_tick bin/tick.wasm 20
echo "== snippets O0"; $R /usr/bin/time -f "maxrss=%MKB" bin/bench_interp snippets O0 100 2>&1 | grep -v 'error\|^\s'
echo "== snippets O2"; $R /usr/bin/time -f "maxrss=%MKB" bin/bench_interp snippets O2 100 2>&1 | grep -v 'error\|^\s'
echo "== live O0"; $R bin/bench_interp live O0 2>/dev/null
for c in nullderef recover_toplevel recover_tick throw_init throw_tick undo_live; do
  echo "--- crash $c"; timeout 60 $R bin/bench_interp crash $c 2>/dev/null; echo "EXIT $c = $?"
done
uptime
REMOTE

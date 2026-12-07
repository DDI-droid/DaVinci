ssh -F /tmp/sshcfg sutradhar-n2 'bash -s' <<'REMOTE'
S=~/Documents/Anshul/davinci/spikes/extensibility-bench
B=$S/llvm-project/build
W=$S/v2
cd $W
while pgrep -u $(id -u) -f 'v2/bin/(wasm3_run|wamr_run|run_native|bench_interp)' >/dev/null; do sleep 5; done
NI="nice -n 19"
DEFS="-D_GNU_SOURCE -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS"
$NI g++ -std=c++20 -O2 -fno-rtti -ffp-contract=off $DEFS -I$B/include -I$S/llvm-project/llvm/include -I$S/llvm-project/clang/include -I$B/tools/clang/include -I$W/src -DRESOURCE_DIR="\"$B/lib/clang/18\"" -DSRC_DIR="\"$W/src\"" -c src/bench_interp.cpp -o bin/bench_interp.o
(cd $B && $NI bash $W/link.sh)
CORE=$(awk '/^processor/{p=$3} /CPU part/ && $4=="0xd85"{print p; exit}' /proc/cpuinfo)
R="nice -n 10 taskset -c $CORE"
echo "== JIT rows rerun with host init code also built -ffp-contract=off"
for N in 1000 10000 100000; do
  T=$([ $N = 1000 ] && echo 200 || ([ $N = 10000 ] && echo 50 || echo 10))
  G=$([ $N = 1000 ] && echo 500 || ([ $N = 10000 ] && echo 200 || echo 50))
  $R bin/bench_interp tick2 O2 brute $N $T 2>/dev/null | head -1
  $R bin/bench_interp tick2 O2 grid $N $G 2>/dev/null | head -1
done
REMOTE

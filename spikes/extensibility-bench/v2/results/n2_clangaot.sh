V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
cd $V2
for o in O0 O2; do $L/bin/clang++ --target=aarch64-linux-gnu -std=c++20 -$o -c src/tick_impl.cpp -o bin/tick_impl_a64_clang_$o.o; done
file bin/tick_impl_a64_clang_O2.o
R=Documents/Anshul/davinci/spikes/extensibility-bench/v2
scp -F /tmp/sshcfg -q bin/tick_impl_a64_clang_O0.o bin/tick_impl_a64_clang_O2.o sutradhar-n2:$R/bin/
ssh -F /tmp/sshcfg sutradhar-n2 'bash -s' <<'REMOTE'
W=~/Documents/Anshul/davinci/spikes/extensibility-bench/v2
cd $W
for o in O0 O2; do g++ -std=c++20 -O2 src/tick_native.cpp bin/tick_impl_a64_clang_$o.o -o bin/tick_aot_clang_$o; done
CORE=$(awk '/^processor/{p=$3} /CPU part/ && $4=="0xd85"{print p; exit}' /proc/cpuinfo)
R="nice -n 10 taskset -c $CORE"
$R bin/tick_aot_clang_O2 aot-clang18-O2 100
$R bin/tick_aot_clang_O0 aot-clang18-O0 20
$R bin/tick_aot_gcc_O2 aot-gcc-O2 50
$R bin/bench_interp tick O2 100 2>/dev/null | tail -1
REMOTE

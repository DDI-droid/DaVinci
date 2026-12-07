WIN=/mnt/c/Users/AnshulThakur/AppData/Local/Temp/claude/c2a12a380efb20d9/cd3a0071-45bb-48e4-b89e-d3309276f7d9/scratchpad/benchv2
R=Documents/Anshul/davinci/spikes/extensibility-bench/v2
ssh -n -F /tmp/sshcfg sutradhar-n2 "mkdir -p $R/src $R/bin"
scp -F /tmp/sshcfg -q $WIN/src/* sutradhar-n2:$R/src/
scp -F /tmp/sshcfg -q ~/davinci/spikes/extensibility-bench/v2/bin/tick.wasm sutradhar-n2:$R/bin/
ssh -F /tmp/sshcfg sutradhar-n2 'bash -s' <<'REMOTE'
set -e
S=~/Documents/Anshul/davinci/spikes/extensibility-bench
B=$S/llvm-project/build
W=$S/v2
cd $W
NI="nice -n 19"
DEFS="-D_GNU_SOURCE -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS -D__STDC_LIMIT_MACROS"
$NI /usr/bin/time -f "compile maxrss=%MKB %es" g++ -std=c++20 -O2 -fno-rtti $DEFS -I$B/include -I$S/llvm-project/llvm/include -I$S/llvm-project/clang/include -I$B/tools/clang/include -I$W/src -DRESOURCE_DIR="\"$B/lib/clang/18\"" -DSRC_DIR="\"$W/src\"" -c src/bench_interp.cpp -o bin/bench_interp.o
sed -e "s#$S/live_object_test.o#$W/bin/bench_interp.o#" -e "s#-o $S/live_object_test #-o $W/bin/bench_interp -Wl,--no-keep-memory -Wl,--reduce-memory-overheads #" $S/final_link_cmd.sh > $W/link.sh
grep -c bench_interp $W/link.sh
cd $B && $NI /usr/bin/time -f "link maxrss=%MKB %es" bash $W/link.sh
cd $W
g++ -std=c++20 -O2 -c src/tick_impl.cpp -o bin/tick_impl_O2.o && g++ -std=c++20 -O2 src/tick_native.cpp bin/tick_impl_O2.o -o bin/tick_aot_gcc_O2
g++ -std=c++20 -O0 -c src/tick_impl.cpp -o bin/tick_impl_O0.o && g++ -std=c++20 -O2 src/tick_native.cpp bin/tick_impl_O0.o -o bin/tick_aot_gcc_O0
[ -d wasm3 ] || timeout 60 git clone -q --depth 1 https://github.com/wasm3/wasm3 || echo "wasm3 clone failed"
if [ -d wasm3 ]; then $NI gcc -O3 -w -I wasm3/source wasm3/source/*.c src/wasm3_tick.c -o bin/wasm3_tick -lm; fi
ls -la bin
REMOTE

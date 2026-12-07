V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18; B=$V2/bin
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
cd $V2
$B/bench_interp live O0 2> live_O0.err
echo "exit=$?"; grep -E 'error' live_O0.err | head -20

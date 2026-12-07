V3=~/davinci/spikes/extensibility-bench/v3
P=~/davinci/spikes/extensibility-bench/v2/prefix
export LD_LIBRARY_PATH=$P/usr/lib/llvm-18/lib:$P/usr/lib/x86_64-linux-gnu
cd $V3
# Each run is its own process, so RSS and session state never leak between variants.
/usr/bin/time -f "PEAK_RSS_KB %M wall %es" ./bin/bench_v3 "$@"

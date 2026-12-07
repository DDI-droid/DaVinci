V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18; B=$V2/bin
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
bash /mnt/c/Users/AnshulThakur/AppData/Local/Temp/claude/c2a12a380efb20d9/cd3a0071-45bb-48e4-b89e-d3309276f7d9/scratchpad/benchv2/build.sh host 2>&1 | tail -1
cd $V2
uptime
for o in O0 O2; do echo "== snippets $o (rerun)"; $B/bench_interp snippets $o 500 2>/dev/null | grep -E 'snippet|drift|rss growth|include'; done
uptime

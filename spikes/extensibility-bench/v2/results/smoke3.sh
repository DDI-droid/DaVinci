V2=~/davinci/spikes/extensibility-bench/v2; P=$V2/prefix; L=$P/usr/lib/llvm-18; B=$V2/bin
export LD_LIBRARY_PATH=$L/lib:$P/usr/lib/x86_64-linux-gnu
cd $V2
bash /mnt/c/Users/AnshulThakur/AppData/Local/Temp/claude/c2a12a380efb20d9/cd3a0071-45bb-48e4-b89e-d3309276f7d9/scratchpad/benchv2/build.sh host 2>&1 | tail -3
$B/bench_interp live O0 2>/dev/null | sed -n '/compile errors/,/reflection/p'
for c in nullderef recover_toplevel recover_tick throw_init throw_tick undo_live; do
  echo "--- crash $c"
  timeout 60 $B/bench_interp crash $c 2> crash_$c.err
  echo "EXIT $c = $?"; grep -vE '^\s*$' crash_$c.err | head -4
done

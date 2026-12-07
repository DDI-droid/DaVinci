ssh -F /tmp/sshcfg -o ConnectTimeout=15 sutradhar-n2 'bash -s' <<'REMOTE'
S=~/Documents/Anshul/davinci/spikes/extensibility-bench
B=$S/llvm-project/build
ls $S/local; ls $S/local/* | head -20
head -c 1500 $S/final_link_cmd.sh; echo
wc -c $S/real_link_cmd.txt; head -c 600 $S/real_link_cmd.txt; echo
ls -la $S/live_object_test
ls $B/lib/clang/ 2>/dev/null; ls $B/lib/clang/*/include 2>/dev/null | head -3
cat $B/include/llvm/Config/llvm-config.h 2>/dev/null | grep -E 'LLVM_VERSION_STRING|LLVM_DEFAULT_TARGET'
which ld.gold ld.lld lld 2>/dev/null
lscpu | grep -E 'Model name|^CPU\(s\)|Vendor'
ps -eo pid,pcpu,rss,comm --sort=-pcpu | head -6
REMOTE

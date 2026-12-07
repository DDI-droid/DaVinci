ssh -F /tmp/sshcfg -o ConnectTimeout=15 sutradhar-n2 'bash -s' <<'REMOTE'
S=~/Documents/Anshul/davinci/spikes/extensibility-bench
wc -c $S/final_link_cmd.sh
cat $S/final_link_cmd.sh | tr ' ' '\n' | grep -vE '^lib/libLLVM|^lib/libclang' | grep -v '^-W[^l]' | tr '\n' ' '; echo
cat $S/final_link_cmd.sh | tr ' ' '\n' | grep -E 'Passes|JITLink|OrcTarget|clangCodeGen|clangSema' | sort -u | tr '\n' ' '; echo
tail -c 400 $S/final_link_cmd.sh; echo
head -40 $S/live_object_test.cpp | grep -nE 'resource|args|-O|Xclang' 
REMOTE

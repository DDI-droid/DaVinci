cd ~/davinci/spikes/extensibility-bench/v3
R=results
F='^ |input_line|^In file|errors? generated'
bash run.sh pch > $R/pch.log 2>&1
bash run.sh A 500 2>&1 | grep -Ev "$F" > $R/A.log
DV_B_WORKAROUND=1 bash run.sh B 500 2>&1 | grep -Ev "$F" > $R/B.log
bash run.sh C 500 2>&1 | grep -Ev "$F" > $R/C.log
for v in A B C; do for n in 10 100; do
  DV_B_WORKAROUND=1 bash run.sh rebuild $v $n 2>&1 | grep -Ev "$F" >> $R/rebuild.log
done; done
bash run.sh share 2>&1 | grep -Ev "$F" > $R/share.log
echo done

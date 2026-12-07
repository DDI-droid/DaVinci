#!/bin/bash
# usage: lo_run.sh <pionbin> <secs> <runs>; loopback series interleaving transports, then analysis
exec 2>&1; cd "$(dirname "$0")" && mkdir -p logs && rm -f logs/*
P=$1; S=$2; N=$3
for r in $(seq 1 $N); do
  bin/udpbench loop 47000 $S logs/udp_s$r.csv logs/udp_r$r.bin 2>&1 | tr '\n' ' '
  bin/$P loop $S logs/pion_s$r.csv logs/pion_r$r.bin 2>&1 | grep -v '^$' | tr '\n' ' '
  bin/ldcbench loop 127.0.0.1 $S logs/ldc_s$r.csv logs/ldc_r$r.bin 2>&1 | tr '\n' ' '
  echo " run $r done"
done
for t in udp pion ldc; do
  k=$([ $t = udp ] && echo udp || echo rtp); a=""
  for r in $(seq 1 $N); do a="$a logs/${t}_s$r.csv logs/${t}_r$r.bin"; done
  echo "$t $(python3 analyze.py $k $a)"
done

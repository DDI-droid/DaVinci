#!/usr/bin/env bash
# Runs contenders one process at a time under a 6 GB cap; same log format as ../run_all.sh so ../parse.py reads it.
cd "$(dirname "$0")"
R=${R:-results/wsl}
MEM=${MEM:-6000000}
: > "$R.log"
run() {
    local name=$1; shift
    echo "### BEGIN $name" >> "$R.log"
    local t0=$(date +%s)
    ( ulimit -v "$MEM"; timeout "${TO:-900}" "$@" ) >> "$R.log" 2>&1
    echo "### END $name rc=$? secs=$(( $(date +%s) - t0 ))" >> "$R.log"
}
CONTENDERS=${CONTENDERS:-"davinci:default soa:default entt:default entt:group gaia:default flecs:parent_imm flecs:parent_imm_traits"}
MODES=${MODES:-"main tree treeinc explode scale mt"}
SIZES=${SIZES:-"10000 100000 1000000 10000000"}
for c in $CONTENDERS; do
    b=${c%%:*}; v=${c##*:}
    for m in $MODES; do
        case $m in
            main) run "$b/$v main" ./bin/$b --mode main --variant $v ;;
            tree) [ "$v" = group ] && continue
                  for d in 1 5 10; do run "$b/$v tree$d" ./bin/$b --mode tree --depth $d --variant $v --cap 120; done ;;
            treeinc) [ "$b" = davinci ] || continue
                  for d in 1 5 10; do run "$b/$v treeinc$d" ./bin/$b --mode treeinc --depth $d --variant $v; done ;;
            explode) [ "$v" = group ] && continue; run "$b/$v explode" ./bin/$b --mode explode --variant $v ;;
            scale) [ "$v" = group ] && continue
                   for n in $SIZES; do
                       if [ "$n" = 10000000 ] && [ "$b" = entt ]; then echo "### SKIP $b/$v scale$n 32bit_ids" >> "$R.log"; continue; fi
                       run "$b/$v scale$n" ./bin/$b --mode scale --n $n --variant $v --cap 60
                   done ;;
            mt) [ "$v" = group ] && continue; run "$b/$v mt" ./bin/$b --mode mt --variant $v --frames 300 ;;
        esac
    done
done
echo "### ALL DONE" >> "$R.log"

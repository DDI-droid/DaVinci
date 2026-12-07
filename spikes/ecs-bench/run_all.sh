#!/usr/bin/env bash
# Full sequential benchmark run; one contender process at a time, 6 GB address-space cap each.
cd "$(dirname "$0")"
mkdir -p results
R=${R:-results/wsl}
MEM=${MEM:-6000000}
: > "$R.log"
run() {
    local name=$1; shift
    echo "### BEGIN $name" >> "$R.log"
    local t0=$(date +%s)
    ( ulimit -v "$MEM"; timeout "${TO:-900}" "$@" ) >> "$R.log" 2>&1
    local rc=$?
    echo "### END $name rc=$rc secs=$(( $(date +%s) - t0 ))" >> "$R.log"
}
CONTENDERS=${CONTENDERS:-"soa:default oop:default godot:default figma:default entt:default entt:group gaia:default flecs:parent flecs:childof"}
MODES=${MODES:-"main tree explode scale mt"}
SIZES=${SIZES:-"10000 100000 1000000 10000000"}
for c in $CONTENDERS; do
    b=${c%%:*}; v=${c##*:}
    for m in $MODES; do
        case $m in
            main) run "$b/$v main" ./bin/$b --mode main --variant $v ;;
            tree) [ "$v" = group ] && continue
                  for d in 1 5 10; do run "$b/$v tree$d" ./bin/$b --mode tree --depth $d --variant $v --cap 120; done ;;
            explode) [ "$v" = group ] && continue; run "$b/$v explode" ./bin/$b --mode explode --variant $v ;;
            scale) [ "$v" = group ] && continue
                   for n in $SIZES; do
                       if [ "$n" = 10000000 ] && [ "$b" = figma ]; then echo "### SKIP $b/$v scale$n est_memory_over_cap" >> "$R.log"; continue; fi
                       run "$b/$v scale$n" ./bin/$b --mode scale --n $n --variant $v --cap 60
                   done ;;
            mt) [ "$v" = group ] && continue; run "$b/$v mt" ./bin/$b --mode mt --variant $v --frames 300 ;;
        esac
    done
done
echo "### ALL DONE" >> "$R.log"

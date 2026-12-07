#!/bin/bash
cd "$(dirname "$0")"
echo "component_v1.cpp -> .so compile times (ms), 8 runs:"
for i in 1 2 3 4 5 6 7 8; do
  t0=$(date +%s.%N)
  g++ -O2 -shared -fPIC component_v1.cpp -o component_v1.so
  t1=$(date +%s.%N)
  python3 -c "print(f'{($t1-$t0)*1000:.2f} ms')"
done

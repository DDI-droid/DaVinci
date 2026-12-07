#!/usr/bin/env bash
# Builds the DaVinci store and the same-session baselines with identical flags: g++ -std=c++20 -O2 -DNDEBUG.
set -euo pipefail
cd "$(dirname "$0")"
E=..
F="-std=c++20 -O2 -DNDEBUG -pthread"
mkdir -p bin obj
g++ $F -o bin/davinci bench_davinci.cpp
g++ $F -o bin/soa $E/bench_soa.cpp
g++ $F -I$E/entt/single_include -o bin/entt $E/bench_entt.cpp
g++ $F -I$E/gaia-ecs/single_include -o bin/gaia $E/bench_gaia.cpp 2>/dev/null
[ -f obj/flecs.o ] || gcc -std=gnu99 -O2 -DNDEBUG -c $E/flecs/distr/flecs.c -o obj/flecs.o
g++ $F -I$E/flecs/distr -c bench_flecs_traits.cpp -o obj/bench_flecs_traits.o
g++ $F -o bin/flecs obj/bench_flecs_traits.o obj/flecs.o
echo built

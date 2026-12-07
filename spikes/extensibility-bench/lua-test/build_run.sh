#!/bin/bash
cd "$(dirname "$0")"
PREFIX=/home/anshulthakur/davinci/spikes/extensibility-bench/local/prefix
g++ -O2 -I"$PREFIX/usr/include/lua5.4" -I"$PREFIX/usr/include/x86_64-linux-gnu" lua_bench.cpp -o lua_bench "$PREFIX/usr/lib/x86_64-linux-gnu/liblua5.4.a" -lm -ldl
LD_LIBRARY_PATH="$PREFIX/usr/lib/x86_64-linux-gnu" ./lua_bench

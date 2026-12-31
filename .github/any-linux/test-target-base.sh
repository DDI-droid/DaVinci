#!/usr/bin/env bash
set -euo pipefail
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
test -f .github/any-linux/target-base.sh || { echo 'missing target base builder'; exit 1; }
for arch in x64 arm64; do
    target=$out/headers/targets/$arch
    bash .github/any-linux/target-base.sh "$arch" "$target"
    test -f "$target/c++/bits/c++config.h"
    test -f "$target/sysroot/usr/include/stdio.h"
    test -f "$target/sysroot/usr/lib64/crt1.o"
    test -f "$target/gcc/crtbeginS.o"
    test -f "$target/lib/libstdc++.so.6"
    test -f "$target/lib/libgcc_s.so.1"
    test -s "$target/packages.txt" || { echo "missing $arch target package list"; exit 1; }
    grep -q "sysroot_linux" "$target/packages.txt"
    grep -q "libstdcxx-devel" "$target/packages.txt"
    case "$arch" in x64) machine='Advanced Micro Devices X86-64';; arm64) machine='AArch64';; esac
    readelf -h "$target/lib/libstdc++.so.6" | grep -F "$machine"
    readelf -h "$target/sysroot/usr/lib64/crt1.o" | grep -F "$machine"
    test ! -d "$target/bin"
done
mkdir -p "$out/program"
cp "$out/headers/targets/x64/sysroot/lib64/libc-2.28.so" "$out/program/not-an-input.so"
if python3 .github/any-linux/check_archive.py "$out" > "$out/check.log"; then
    echo 'archive check accepted a program with GLIBC_PRIVATE'
    exit 1
fi
rm -r "$out/program"
if ! python3 .github/any-linux/check_archive.py "$out" > "$out/check.log"; then
    tail -20 "$out/check.log"
    exit 1
fi

#!/usr/bin/env bash
set -euo pipefail
arch=${1:?usage: target-base.sh x64|arm64 OUTPUT}
out=${2:?usage: target-base.sh x64|arm64 OUTPUT}
case "$arch" in
    x64) triple=x86_64-conda-linux-gnu ;;
    arm64) triple=aarch64-conda-linux-gnu ;;
    *) echo "unknown target: $arch" >&2; exit 1 ;;
esac
here=$(dirname "$(realpath "$0")")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/base" "$out"
: > "$out/packages.txt"
while read -r hash name; do
    case "$name" in
        *libstdcxx-devel*|*libgcc-devel*|*sysroot_linux*|*kernel-headers*|*/libstdcxx-*|*/libgcc-*)
            file=${name##*/}
            curl -fsSL --retry 3 "https://conda.anaconda.org/conda-forge/$name" -o "$tmp/$file"
            echo "$hash  $tmp/$file" | sha256sum -c --quiet
            echo "$hash  $name" >> "$out/packages.txt"
            unzip -p "$tmp/$file" "pkg-${file%.conda}.tar.zst" | tar --zstd -x -C "$tmp/base"
            ;;
    esac
done < "$here/packages-$arch.txt"
base=$tmp/base
gcc=$base/lib/gcc/$triple/13.3.0
mkdir -p "$out/c++" "$out/sysroot/usr" "$out/gcc" "$out/lib"
cp -r "$gcc/include/c++/." "$out/c++"
cp -r "$out/c++/$triple/." "$out/c++"
rm -r "$out/c++/$triple"
cp -a "$base/$triple/sysroot/usr/include" "$out/sysroot/usr/"
mkdir -p "$out/sysroot/usr/lib64" "$out/sysroot/lib64"
shopt -s nullglob
cp -a "$base/$triple/sysroot/usr/lib64/"*.so* "$base/$triple/sysroot/usr/lib64/"*.o "$base/$triple/sysroot/usr/lib64/"*.a "$out/sysroot/usr/lib64/"
cp -a "$base/$triple/sysroot/lib64/"*.so* "$out/sysroot/lib64/"
rm -f "$out/sysroot/lib64/libSegFault.so"
cp -a "$gcc"/*.o "$gcc"/*.a "$out/gcc/"
cp -L "$base/lib/libstdc++.so.6" "$base/lib/libgcc_s.so.1" "$out/lib/"

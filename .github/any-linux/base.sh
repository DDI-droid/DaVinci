#!/usr/bin/env bash
# The old base the main node's programs are built on: glibc 2.28, GCC 14 and LLVM 18 from conda-forge, and OpenSSL built static with them.
set -euo pipefail

ARCH=${1:?usage: base.sh x64|arm64 BASE OPENSSL}
BASE=${2:?usage: base.sh x64|arm64 BASE OPENSSL}
OPENSSL=${3:?usage: base.sh x64|arm64 BASE OPENSSL}
HERE=$(dirname "$(realpath "$0")")
TRIPLE=$(uname -m)-conda-linux-gnu
GCC=$BASE/lib/gcc/$TRIPLE/14.3.0

# Each line of the list is a package's SHA-256 and its place on conda-forge.
unpack_packages() {
    local downloads name package
    downloads=$(mktemp -d)
    (
        cd "$downloads"
        sed 's|^[0-9a-f]*  |https://conda.anaconda.org/conda-forge/|' "$HERE/packages-$ARCH.txt" | xargs curl -fsSL --retry 3 -Z --remote-name-all
        sed 's|  .*/|  |' "$HERE/packages-$ARCH.txt" | sha256sum -c --quiet
    )
    mkdir -p "$BASE/licenses"
    for package in "$downloads"/*.conda; do
        name=$(basename "$package" .conda)
        unzip -p "$package" "pkg-$name.tar.zst" | tar --zstd -x -C "$BASE"
        mkdir "$BASE/licenses/$name"
        unzip -p "$package" "info-$name.tar.zst" | tar --zstd -x -C "$BASE/licenses/$name" --strip-components=2 --wildcards 'info/licenses/*' 2>/dev/null || rmdir "$BASE/licenses/$name"
    done
    rm -r "$downloads"
    # conda's specs would write this folder into every program as a place to look for libraries.
    rm "$GCC/specs"
}

# The headers agent code is compiled with: Clang's own, and the C++ library's, the C library's and the kernel's of this base.
gather_headers() {
    local headers=$BASE/headers
    mkdir -p "$headers"
    cp -r "$BASE/lib/clang/18" "$headers/clang"
    cp -r "$GCC/include/c++" "$headers/c++"
    cp -r "$headers/c++/$TRIPLE/." "$headers/c++"
    rm -r "$headers/c++/$TRIPLE"
    cp -r "$BASE/$TRIPLE/sysroot/usr/include" "$headers/c"
}

# The release the iPad app is built with; without the machine's openssl.cnf, which belongs to another OpenSSL.
build_openssl() {
    local version source
    if [ -f "$OPENSSL/lib/libcrypto.a" ]; then return; fi
    version=$(sed -n 's/^VERSION=//p' "$HERE/../apple/openssl.sh")
    source=$(mktemp -d)
    git clone --quiet --depth 1 --branch "$version" https://github.com/openssl/openssl.git "$source"
    cd "$source"
    CC=$BASE/bin/$TRIPLE-gcc ./Configure "linux-$(uname -m)" no-shared no-tests no-apps no-autoload-config --prefix="$OPENSSL" --libdir=lib > configure.log
    make -j"$(nproc)" build_libs > build.log 2>&1 || { tail -80 build.log; exit 1; }
    make install_dev > install.log 2>&1 || { tail -40 install.log; exit 1; }
    cp LICENSE.txt "$OPENSSL"
}

unpack_packages
gather_headers
build_openssl

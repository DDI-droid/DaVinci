#!/usr/bin/env bash
# The old base the main node's programs are built on: glibc 2.28, GCC 13.3 (Ubuntu 24.04's release) and LLVM 18 from conda-forge, and OpenSSL built static with them.
set -euo pipefail

ARCH=${1:?usage: base.sh x64|arm64 BASE OPENSSL}
BASE=${2:?usage: base.sh x64|arm64 BASE OPENSSL}
OPENSSL=${3:?usage: base.sh x64|arm64 BASE OPENSSL}
HERE=$(dirname "$(realpath "$0")")
TRIPLE=$(uname -m)-conda-linux-gnu
GCC=$BASE/lib/gcc/$TRIPLE/13.3.0

# Each line of the list is a package's SHA-256 and its place on conda-forge.
unpack_packages() {
    local downloads name package
    downloads=$(mktemp -d)
    (
        cd "$downloads"
        sed 's|^[0-9a-f]*  |https://conda.anaconda.org/conda-forge/|' "$HERE/packages-$ARCH.txt" | xargs curl -fsSL --retry 3 -Z --remote-name-all
        sed 's|  .*/|  |' "$HERE/packages-$ARCH.txt" | sha256sum -c --quiet
    )
    for package in "$downloads"/*.conda; do
        name=$(basename "$package" .conda)
        mkdir -p "$BASE/packages/$name"
        unzip -p "$package" "pkg-$name.tar.zst" | tar --zstd -x -C "$BASE" --transform "s|^info/|packages/$name/info/|"
        unzip -p "$package" "info-$name.tar.zst" | tar --zstd -x -C "$BASE/packages/$name"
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

# What agents' code for an iPad is compiled with: the C and the C++ library for WebAssembly, as Ubuntu 24.04 has them for LLVM 18.
gather_webassembly() {
    local headers=$BASE/headers licenses=$BASE/licenses downloads package
    downloads=$(mktemp -d)
    (cd "$downloads" && apt-get download -qq libc++-18-dev-wasm32 libc++abi-18-dev-wasm32 libclang-rt-18-dev-wasm32 wasi-libc)
    for package in "$downloads"/*.deb; do dpkg-deb -x "$package" "$downloads/all"; done
    mkdir -p "$headers/wasm/include" "$headers/wasm/lib" "$headers/clang/lib" "$licenses"
    cp -rL "$downloads/all/usr/include/wasm32-wasi" "$headers/wasm/include"
    # Clang finds the C++ library beside the C library's folder.
    mv "$headers/wasm/include/wasm32-wasi/c++" "$headers/wasm/include"
    cp -rL "$downloads/all/usr/lib/wasm32-wasi" "$headers/wasm/lib"
    cp -rL "$downloads/all/usr/lib/llvm-18/lib/clang/18/lib/wasi" "$headers/clang/lib"
    cp "$downloads/all/usr/share/doc/wasi-libc/copyright" "$licenses/wasi-libc-copyright"
    cp "$downloads/all/usr/share/doc/libc++-18-dev-wasm32/copyright" "$licenses/libc++-for-webassembly-copyright"
    rm -r "$downloads"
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

# The licences of what the programs carry, and the list of packages it came from.
gather_licenses() {
    local licenses=$BASE/licenses
    mkdir -p "$licenses"
    cp "$HERE/packages-$ARCH.txt" "$licenses/conda-forge-packages.txt"
    cp "$BASE"/packages/llvmdev-*/info/licenses/llvm/LICENSE.TXT "$licenses/llvm-and-clang-LICENSE.txt"
    # conda-forge's package of lld comes without its own.
    curl -fsSL --retry 3 -o "$licenses/lld-LICENSE.txt" https://raw.githubusercontent.com/llvm/llvm-project/llvmorg-18.1.8/lld/LICENSE.TXT
    echo "f7891568956e34643eb6a0db1462db30820d40d7266e2a78063f2fe233ece5a0  $licenses/lld-LICENSE.txt" | sha256sum -c --quiet
    cp "$BASE"/packages/zlib-*/info/licenses/LICENSE "$licenses/zlib-LICENSE"
    cp "$BASE"/packages/zstd-static-*/info/licenses/LICENSE "$licenses/zstd-LICENSE"
    cp "$OPENSSL/LICENSE.txt" "$licenses/openssl-LICENSE.txt"
    cp /usr/share/common-licenses/GPL-3 "$licenses/gcc-libraries-COPYING3"
    cp "$BASE/share/licenses/libstdc++/RUNTIME.LIBRARY.EXCEPTION" "$licenses/gcc-libraries-RUNTIME.LIBRARY.EXCEPTION"
    cp "$BASE/$TRIPLE/sysroot/usr/share/licenses/glibc/COPYING.LIB" "$licenses/glibc-headers-COPYING.LIB"
    cp /usr/share/common-licenses/GPL-2 "$licenses/linux-headers-COPYING"
}

unpack_packages
gather_headers
gather_webassembly
build_openssl
gather_licenses

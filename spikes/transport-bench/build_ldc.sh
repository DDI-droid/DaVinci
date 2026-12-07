#!/bin/bash
# Builds OpenSSL (static) and libdatachannel from source under third_party/, then ldcbench.
set -e
cd "$(dirname "$0")"
H=$PWD
T=$H/third_party
mkdir -p $T bin && cd $T
V=$(git ls-remote --tags https://github.com/openssl/openssl | grep -o 'openssl-3\.5\.[0-9]*$' | sort -V | tail -1)
if [ ! -f openssl/lib/libssl.a ]; then
  [ -d $V ] || curl -sL https://github.com/openssl/openssl/releases/download/$V/$V.tar.gz | tar xz
  (cd $V && ./Configure no-shared no-tests no-docs --prefix=$T/openssl --libdir=lib >/dev/null && make -j4 >/dev/null && make install_sw >/dev/null)
fi
echo "openssl $V ok"
[ -d libdatachannel ] || git clone -q --depth 1 --branch v0.24.9 --recurse-submodules --shallow-submodules https://github.com/paullouisageneau/libdatachannel
cmake -S $H/ldc -B $T/ldc-build -DCMAKE_BUILD_TYPE=Release -DTP=$T -DOPENSSL_ROOT_DIR=$T/openssl -DOPENSSL_USE_STATIC_LIBS=ON >/dev/null
cmake --build $T/ldc-build -j4 --target ldcbench 2>&1 | grep -E 'error|warning: unused|Linking' || true
cp $T/ldc-build/ldcbench $H/bin/ && echo "ldcbench built"

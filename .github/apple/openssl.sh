#!/usr/bin/env bash
# The node's TLS library, OpenSSL, built static from one pinned release for an Apple target into a prefix: macos, ios (the iPad) or ios-simulator.
set -euo pipefail

TARGET=${1:?usage: openssl.sh macos|ios|ios-simulator PREFIX [ENV_NAME]}
PREFIX=${2:?usage: openssl.sh macos|ios|ios-simulator PREFIX [ENV_NAME]}
VERSION=openssl-3.5.10

# CMake's flags for this build go to the job's environment under the name given, for the configure steps after.
export_flags() {
    if [[ -n "${3:-}" && -n "${GITHUB_ENV:-}" ]]; then
        echo "$3=-DOPENSSL_ROOT_DIR=$PREFIX -DOPENSSL_INCLUDE_DIR=$PREFIX/include -DOPENSSL_SSL_LIBRARY=$PREFIX/lib/libssl.a -DOPENSSL_CRYPTO_LIBRARY=$PREFIX/lib/libcrypto.a" >> "$GITHUB_ENV"
    fi
}

if [[ -f "$PREFIX/lib/libssl.a" && -f "$PREFIX/lib/libcrypto.a" ]]; then
    echo "$VERSION for $TARGET is in $PREFIX already"
    export_flags "$@"
    exit 0
fi
case "$TARGET" in
macos) CONFIG=("darwin64-$(uname -m)-cc") ;;
ios) CONFIG=(ios64-xcrun -miphoneos-version-min=17.0) ;;
ios-simulator) CONFIG=(iossimulator-arm64-xcrun -mios-simulator-version-min=17.0) ;;
*)
    echo "unknown target $TARGET" >&2
    exit 1
    ;;
esac
SOURCE="$(mktemp -d)/openssl"
git clone --quiet --depth 1 --branch "$VERSION" https://github.com/openssl/openssl.git "$SOURCE"
cd "$SOURCE"
./Configure "${CONFIG[@]}" no-shared no-tests no-apps --prefix="$PREFIX"
make -j4 build_libs > build.log 2>&1 || { tail -80 build.log; exit 1; }
make install_dev > install.log 2>&1 || { tail -40 install.log; exit 1; }
ls -l "$PREFIX/lib"
export_flags "$@"

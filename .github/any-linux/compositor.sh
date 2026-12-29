#!/usr/bin/env bash
# What davinci-compositor is built with beside the old base: X11's client libraries, which conda-forge has only as shared ones, and the machine's own parts.
set -euo pipefail

BASE=${1:?usage: compositor.sh BASE}
HERE=$(dirname "$(realpath "$0")")
GCC=$BASE/bin/$(uname -m)-conda-linux-gnu-gcc

# conda's packages name the folder they were built in.
sed -i "s|/home/conda/[^ ]*placehold[^/ ]*|$BASE|" "$BASE"/lib/pkgconfig/*.pc
# This libdrm stands for the one that the machine's libgbm brings, so only the linker may find it; wlroots builds its own.
rm "$BASE/lib/pkgconfig/libdrm.pc"
# Xwayland is the machine's, and so is the kernel, whose graphics interface is newer than this base's.
printf '%s\n' 'xwayland=/usr/bin/Xwayland' 'Name: xwayland' 'Description: X11 programs on Wayland' 'Version: 21.1' > "$BASE/lib/pkgconfig/xwayland.pc"
mkdir "$BASE/kernel"
ln -s /usr/include/linux /usr/include/asm-generic "/usr/include/$(uname -m)-linux-gnu/asm" "$BASE/kernel"

cd "$(mktemp -d)"
sed 's|^[0-9a-f]*  |https://xorg.freedesktop.org/archive/individual/|' "$HERE/xcb.txt" | xargs curl -fsSL --retry 3 --remote-name-all
sed 's|  .*/|  |' "$HERE/xcb.txt" | sha256sum -c --quiet
export PKG_CONFIG_LIBDIR=$BASE/lib/pkgconfig:$BASE/share/pkgconfig
for archive in $(sed 's|.*/||' "$HERE/xcb.txt"); do
    tar xf "$archive"
    (cd "${archive%.tar.xz}" && ./configure CC="$GCC" --prefix="$BASE" --libdir="$BASE/lib" --disable-shared --with-pic && make -j"$(nproc)" install) > build.log 2>&1 || { tail -40 build.log; exit 1; }
done
for library in libXau libxcb xcb-util-wm; do cp "$library"-*/COPYING "$BASE/licenses/$library-COPYING"; done
cp "$BASE"/packages/libffi-*/info/licenses/LICENSE "$BASE/licenses/libffi-LICENSE"

#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Build the pinned XLibre server and its libinput driver as Debian i386 packages,
# and stage the ABI 28 SDK the XLibre DDX builds against.
# Usage: build-xlibre.sh <sources-dir> <out-dir> <jobs> <server-version> <input-version>
# Output: <out>/debs/*.deb and <out>/sdk/usr/{include,lib/pkgconfig}.
set -eu
test "$#" -eq 5
sources=$1
out=$2
jobs=$3
ver=$4
in_ver=$5
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
files=$recipe/../../files
debpkg="python3 -I -B $recipe/../../tools/debpkg.py"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT HUP INT TERM
mkdir -p "$out/debs" "$out/sdk/usr"

# XLibre needs presentproto and dri3proto 1.4; Debian 12's x11proto-dev has 1.2.
# Only then, build against the pinned xorgproto, used at build time only.
if ! pkg-config --atleast-version=1.4 presentproto dri3proto; then
    mkdir "$work/xorgproto"
    tar -xf "$sources/xorgproto.tar.xz" -C "$work/xorgproto" --strip-components=1
    meson setup "$work/xp-build" "$work/xorgproto" --prefix=/usr
    DESTDIR="$work/xp-stage" ninja -C "$work/xp-build" -j "$jobs" install
    export PKG_CONFIG_PATH="$work/xp-stage/usr/share/pkgconfig:$work/xp-stage/usr/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
    export C_INCLUDE_PATH="$work/xp-stage/usr/include${C_INCLUDE_PATH:+:$C_INCLUDE_PATH}"
    own_protocols=yes
fi

mkdir "$work/server" "$work/input"
tar -xf "$sources/server.tar.gz" -C "$work/server" --strip-components=1
meson setup "$work/xl-build" "$work/server" \
    --prefix=/usr \
    --libdir=lib \
    --libexecdir=lib/xorg \
    -Dmodule_dir=/usr/lib/xorg/modules \
    -Dxorg=true \
    -Dxvfb=false \
    -Dxnest=false \
    -Dxephyr=false \
    -Dxfbdev=false \
    -Dglamor=true \
    -Ddri2=true \
    -Ddri3=true \
    -Dglx=true \
    -Dudev=true \
    -Dsystemd_logind=true \
    -Dsuid_wrapper=false \
    -Dlegacy_nvidia_padding=false \
    -Dxcsecurity=true \
    -Dsha1=libnettle \
    -Dxkb_dir=/usr/share/X11/xkb \
    -Dxkb_output_dir=/var/lib/xkb \
    -Ddefault_font_path="/usr/share/fonts/X11/misc,/usr/share/fonts/X11/100dpi/:unscaled,/usr/share/fonts/X11/75dpi/:unscaled,/usr/share/fonts/X11/Type1,/usr/share/fonts/X11/100dpi,/usr/share/fonts/X11/75dpi,built-ins"
ninja -C "$work/xl-build" -j "$jobs"
dest=$work/xl-dest
DESTDIR="$dest" ninja -C "$work/xl-build" install
sh "$recipe/../../tools/check-xlibre-abi.sh" "$dest/usr/include/xorg"

# The SDK for the DDX build: headers and relocatable pkg-config files.
cp -a "$dest/usr/include" "$dest/usr/lib" "$out/sdk/usr/"
find "$out/sdk/usr/lib" -mindepth 1 -maxdepth 1 ! -name pkgconfig -exec rm -rf {} +
# pkg-config expands ${pcfiledir}, not this shell.
# shellcheck disable=SC2016
sed -i 's|^prefix=/usr$|prefix=${pcfiledir}/../..|' "$out/sdk/usr/lib/pkgconfig/"*.pc

tar -xf "$sources/input_libinput.tar.gz" -C "$work/input" --strip-components=1
mkdir -p "$work/pc"
for pc in xlibre-server.pc xorg-server.pc; do
    sed "s|^prefix=/usr$|prefix=$dest/usr|" "$dest/usr/lib/pkgconfig/$pc" > "$work/pc/$pc"
done
PKG_CONFIG_PATH="$work/pc${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" meson setup "$work/in-build" \
    "$work/input" \
    --prefix=/usr --libdir=lib \
    -Dsdkdir=/usr/include/xorg \
    -Dxorg-module-dir=/usr/lib/xorg/modules/xlibre-25/input \
    -Dxorg-conf-dir=/usr/share/X11/xorg.conf.d
DESTDIR="$work/in-dest" ninja -C "$work/in-build" -j "$jobs" install

copyright() {
    { cat "$files/copyright-xlibre"; sed 's/^/ /; s/^ $/ ./' "$1"; } > "$work/copyright"
}
maintainer="Maintainer: Poulsback <repo@poulsback.in>"

# xserver-xlibre-core: the server and its bundled modules. It provides only the
# module ABIs it implements; Debian's ABI 25/24 drivers cannot load into it, so
# their own xorg-video-abi-25/xorg-input-abi-24 dependencies keep them out.
root=$work/pkg-core
mkdir -p "$root/DEBIAN" "$root/usr/bin" "$root/usr/lib/xorg"
cp -a "$dest/usr/bin/Xorg" "$root/usr/bin/"
ln -s Xorg "$root/usr/bin/X"
cp -a "$dest/usr/lib/xorg/modules" "$root/usr/lib/xorg/"
mkdir -p "$root/usr/share/man/man1" "$root/usr/share/man/man5"
cp -a "$dest/usr/share/man/man1/Xorg.1" "$root/usr/share/man/man1/"
ln -s Xorg.1 "$root/usr/share/man/man1/X.1"
cp -a "$dest/usr/share/man/man5/xorg.conf.5" "$dest/usr/share/man/man5/xorg.conf.d.5" \
    "$root/usr/share/man/man5/"
if test -d "$dest/usr/share/X11/xorg.conf.d"; then
    mkdir -p "$root/usr/share/X11"
    cp -a "$dest/usr/share/X11/xorg.conf.d" "$root/usr/share/X11/"
fi
cat > "$root/DEBIAN/control" <<EOF
Package: xserver-xlibre-core
Version: $ver
Architecture: i386
$maintainer
Section: x11
Priority: optional
Depends: \${shlibs:Depends}, xserver-common, xkb-data, x11-xkb-utils, udev
Provides: xorg-video-abi-28, xorg-input-abi-26, xserver-xorg-video-modesetting
Conflicts: xserver-xorg-core
Replaces: xserver-xorg-core
Homepage: https://x11libre.net/
Description: XLibre X server - core server
 The XLibre X server (video driver ABI 28, input ABI 26) with its built-in
 modesetting driver. Drivers built for Xorg's ABI 25 do not load into it.
EOF
copyright "$work/server/COPYING"
$debpkg "$root" "$out/debs" --copyright "$work/copyright"

# xserver-xlibre-dev needs presentproto/dri3proto 1.4 from the system; Debian 12
# does not ship them, so the development package exists only where it installs.
if test -z "${own_protocols:-}"; then
    droot=$work/pkg-dev
    mkdir -p "$droot/DEBIAN" "$droot/usr/include" "$droot/usr/lib/i386-linux-gnu" \
        "$droot/usr/share/lintian/overrides"
    cp -a "$dest/usr/include/xorg" "$droot/usr/include/"
    # Multiarch pkg-config directory, as Debian's xserver-xorg-dev.
    cp -a "$dest/usr/lib/pkgconfig" "$droot/usr/lib/i386-linux-gnu/"
    # The server's own Cflags, as in Debian's xorg-server.pc: drivers build with hidden visibility.
    echo 'xserver-xlibre-dev: pkg-config-bad-directive -fvisibility=hidden *' \
        > "$droot/usr/share/lintian/overrides/xserver-xlibre-dev"
    cat > "$droot/DEBIAN/control" <<EOF
Package: xserver-xlibre-dev
Version: $ver
Architecture: i386
$maintainer
Section: x11
Priority: optional
Depends: libpixman-1-dev, libpciaccess-dev, x11proto-dev (>= 2024.1)
Conflicts: xserver-xorg-dev
Replaces: xserver-xorg-dev
Homepage: https://x11libre.net/
Description: XLibre X server - development files
 Headers and pkg-config files for building drivers against the XLibre
 server's module ABI.
EOF
    $debpkg "$droot" "$out/debs" --copyright "$work/copyright"
fi

iroot=$work/pkg-input
mkdir -p "$iroot/DEBIAN" "$iroot/usr"
cp -a "$work/in-dest/usr/lib" "$work/in-dest/usr/share" "$iroot/usr/"
rm -rf "$iroot/usr/lib/pkgconfig"
find "$iroot" -name '*.la' -delete
cat > "$iroot/DEBIAN/control" <<EOF
Package: xserver-xlibre-input-libinput
Version: $in_ver
Architecture: i386
$maintainer
Section: x11
Priority: optional
Depends: \${shlibs:Depends}, xorg-input-abi-26
Provides: xorg-driver-input
Conflicts: xserver-xorg-input-libinput
Replaces: xserver-xorg-input-libinput
Homepage: https://x11libre.net/
Description: XLibre X server - libinput input driver
 The libinput input driver built for the XLibre server's input ABI 26.
EOF
copyright "$work/input/COPYING"
$debpkg "$iroot" "$out/debs" --copyright "$work/copyright"

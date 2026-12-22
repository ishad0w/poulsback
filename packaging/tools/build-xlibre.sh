#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Build the pinned xlibre-xserver and xlibre-xf86-input-libinput (release.lock.json) in the
# target SDK, for targets whose distro packages no XLibre (Alpine, Void). Installs into
# <out-dir>/server and <out-dir>/input, which the target's package step signs into its
# candidate, and stages the server's SDK, which the DDX compiles against, in <out-dir>/sdk.
# <suid-wrapper> (true|false) follows the distro's own Xorg: Void ships Xorg.wrap, Alpine not.
# Usage: build-xlibre.sh <sources-dir> <out-dir> <jobs> <suid-wrapper>
set -eu
test "$#" -eq 4
sources=$1
out=$2
jobs=$3
suid_wrapper=$4
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT HUP INT TERM

# The SDKs' xorgproto (Alpine 3.25, Void) is new enough for XLibre 25.2.
mkdir "$work/server" "$work/input"
tar -xf "$sources/server.tar.gz" -C "$work/server" --strip-components=1
meson setup "$work/xl-build" "$work/server" \
    --prefix=/usr \
    --libdir=lib \
    --libexecdir=libexec \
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
    -Dsystemd_logind=false \
    -Dsuid_wrapper="$suid_wrapper" \
    -Dlegacy_nvidia_padding=false \
    -Dxcsecurity=true \
    -Dsha1=libnettle \
    -Dxkb_dir=/usr/share/X11/xkb \
    -Dxkb_output_dir=/var/lib/xkb
ninja -C "$work/xl-build" -j "$jobs"
DESTDIR="$out/server" ninja -C "$work/xl-build" install
# The SDK of the server packaged here (headers and pkg-config files) for the DDX build.
mkdir -p "$out/sdk"
DESTDIR="$out/sdk" meson install -C "$work/xl-build" --no-rebuild --tags devel --quiet
# pkg-config expands ${pcfiledir}, not this shell.
# shellcheck disable=SC2016
sed -i 's|^prefix=/usr$|prefix=${pcfiledir}/../..|' "$out/sdk/usr/lib/pkgconfig/"*.pc
sh "$(dirname -- "$0")/check-xlibre-abi.sh" "$out/sdk/usr/include/xorg"

# The input driver builds against the server just installed.
tar -xf "$sources/input_libinput.tar.gz" -C "$work/input" --strip-components=1
mkdir "$work/pc"
for f in xlibre-server.pc xorg-server.pc; do
    sed "s|^prefix=/usr|prefix=$out/server/usr|" "$out/server/usr/lib/pkgconfig/$f" > "$work/pc/$f"
done
PKG_CONFIG_PATH="$work/pc${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" meson setup "$work/in-build" \
    "$work/input" \
    --prefix=/usr \
    --libdir=lib \
    -Dsdkdir=/usr/include/xorg \
    -Dxorg-module-dir=/usr/lib/xorg/modules/xlibre-25/input \
    -Dxorg-conf-dir=/usr/share/X11/xorg.conf.d
DESTDIR="$out/input" ninja -C "$work/in-build" -j "$jobs" install

# Each package's notices, as Debian's build-xlibre.sh combines them: the XLibre header and
# the upstream COPYING it ships with.
files=$(CDPATH='' cd -- "$(dirname -- "$0")/../files" && pwd)
for part in server:xlibre-xserver input:xlibre-xf86-input-libinput; do
    tree=${part%%:*}
    licences=$out/$tree/usr/share/licenses/${part#*:}
    mkdir -p "$licences"
    { cat "$files/copyright-xlibre"; sed 's/^/ /; s/^ $/ ./' "$work/$tree/COPYING"; } > "$licences/copyright"
done

#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Stage the XLibre ABI 28 SDK (headers and pkg-config files) from the pinned server
# source, configured as the distro's XLibre builds it, for a target that installs
# XLibre from its own upstream repositories (Gentoo). Nothing is compiled.
# Usage: stage-xlibre-sdk.sh <sources-dir> <out-dir>
set -eu
test "$#" -eq 2
sources=$1
out=$2
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT HUP INT TERM
mkdir "$work/server"
tar -xf "$sources/server.tar.gz" -C "$work/server" --strip-components=1
meson setup "$work/build" "$work/server" \
    --prefix=/usr --libdir=lib \
    -Dxorg=true -Dxvfb=false -Dxnest=false -Dxephyr=false \
    -Dglamor=true -Ddri2=true -Ddri3=true -Dglx=true -Dudev=true \
    -Dsystemd_logind=false -Dlegacy_nvidia_padding=false
mkdir -p "$out/sdk"
DESTDIR="$out/sdk" meson install -C "$work/build" --no-rebuild --tags devel --quiet
# pkg-config expands ${pcfiledir}, not this shell.
# shellcheck disable=SC2016
sed -i 's|^prefix=/usr$|prefix=${pcfiledir}/../..|' "$out/sdk/usr/lib/pkgconfig/"*.pc
sh "$(dirname -- "$0")/check-xlibre-abi.sh" "$out/sdk/usr/include/xorg"

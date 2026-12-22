#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Build the patched labwc compositor (packages.json poulsback-labwc) in the target's labwc
# apps image: the pinned upstream release archive, then each named patch in order, with the
# distribution's meson options. Installs into OUT/root (with the example configuration in
# usr/share/doc/labwc, as the distribution ships it), and builds the release-path check
# tools tests/labwc-layer-panel.c and tests/labwc-or-window.c into OUT (never packaged).
set -eu
tests=$(CDPATH='' cd -- "$(dirname -- "$0")/../tests" && pwd)
test "$#" -ge 5
archive=$1
version=$2
cpu_flags=$3
jobs=$4
out=$5
shift 5
case "$version" in ""|*[!0-9.]*) exit 2 ;; esac
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT HUP INT TERM
tar -xzf "$archive" -C "$work"
src=$work/labwc-$version
test -f "$src/meson.build"
for patch in "$@"; do
    patch -d "$src" -p1 -F0 --no-backup-if-mismatch < "$patch"
done
CFLAGS="-O2 $cpu_flags" LDFLAGS="-Wl,-O1,--as-needed" meson setup "$work/build" "$src" \
    --prefix=/usr --libdir=/usr/lib --buildtype=plain --wrap-mode=nodownload -Db_ndebug=true \
    -Dxwayland=enabled -Dsvg=enabled -Dicon=enabled -Dlabnag=enabled -Dman-pages=enabled -Dnls=enabled \
    > "$out/labwc-configure.log"
meson compile -C "$work/build" -j "$jobs" > "$out/labwc-compile.log"
DESTDIR="$out/root" meson install -C "$work/build" --strip > "$out/labwc-install.log"
test -x "$out/root/usr/bin/labwc"
# The written offer for the corresponding source travels with every package format.
install -D -m 644 "$(CDPATH='' cd -- "$(dirname -- "$0")/../files" && pwd)/copyright-labwc" \
    "$out/root/usr/share/licenses/poulsback-labwc/copyright"
# The full GPL text beside it, where no /usr/share/common-licenses exists (not Debian).
install -D -m 644 "$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)/LICENSES/GPL-2.0-only.txt" \
    "$out/root/usr/share/licenses/poulsback-labwc/GPL-2"
protocol=$src/protocols/wlr-layer-shell-unstable-v1.xml
xdg=$(pkg-config --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
wayland-scanner client-header "$protocol" "$work/wlr-layer-shell-unstable-v1-client-protocol.h"
wayland-scanner private-code "$protocol" "$work/layer-shell.c"
wayland-scanner private-code "$xdg" "$work/xdg-shell.c"
# shellcheck disable=SC2086  # a list of flags
cc -O2 $cpu_flags -I"$work" -o "$out/labwc-layer-panel" "$tests/labwc-layer-panel.c" \
    "$work/layer-shell.c" "$work/xdg-shell.c" -lwayland-client
# shellcheck disable=SC2086  # a list of flags
cc -O2 $cpu_flags -o "$out/labwc-or-window" "$tests/labwc-or-window.c" -lX11 -lXrandr
install -m 755 "$tests/labwc-top-layer-check.sh" "$out/labwc-top-layer-check"

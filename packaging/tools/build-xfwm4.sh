#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Build the patched xfwm4 window manager (packages.json poulsback-xfwm4) in the target's
# apps SDK: the pinned upstream release archive, then each named patch in order, with the
# distributions' configure options. Installs into OUT/root, and builds the release-path check
# tests/xfwm4-unredirect-probe.c as OUT/unredirect-probe (a test tool, never packaged).
set -eu
probe=$(CDPATH='' cd -- "$(dirname -- "$0")/../tests" && pwd)/xfwm4-unredirect-probe.c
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
tar -xjf "$archive" -C "$work"
src=$work/xfwm4-$version
test -x "$src/configure"
for patch in "$@"; do
    patch -d "$src" -p1 -F0 --no-backup-if-mismatch < "$patch"
done
cd "$src"
CFLAGS="-O2 $cpu_flags" LDFLAGS="-Wl,-O1,--as-needed" ./configure --prefix=/usr --sysconfdir=/etc \
    --disable-static --disable-debug --enable-compositor --enable-xpresent --enable-startup-notification \
    --enable-epoxy --enable-randr --enable-xi2 --enable-xsync > "$out/xfwm4-configure.log"
grep -q '#define HAVE_COMPOSITOR 1' config.h
make -j "$jobs" > "$out/xfwm4-compile.log"
make DESTDIR="$out/root" install-strip > "$out/xfwm4-install.log"
rm -rf "$out/root/usr/share/doc"
find "$out/root" -name '*.la' -delete
test -x "$out/root/usr/bin/xfwm4"
# The written offer for the corresponding source travels with every package format.
install -D -m 644 "$(CDPATH='' cd -- "$(dirname -- "$0")/../files" && pwd)/copyright-xfwm4" \
    "$out/root/usr/share/licenses/poulsback-xfwm4/copyright"
# The full GPL text beside it, where no /usr/share/common-licenses exists (not Debian).
install -D -m 644 "$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)/LICENSES/GPL-2.0-or-later.txt" \
    "$out/root/usr/share/licenses/poulsback-xfwm4/GPL-2"
# shellcheck disable=SC2086  # a list of flags
cc -O2 $cpu_flags -o "$out/unredirect-probe" "$probe" -lX11 -lXcomposite

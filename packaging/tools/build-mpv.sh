#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Build the patched mpv player (packages.json poulsback-mpv) in the target's mpv SDK:
# the pinned upstream release archive, then each named patch in order, linked against
# the distribution's own FFmpeg, libplacebo and libass. Installs into OUT/root, with the
# package's system configuration files/mpv.conf as /etc/mpv/mpv.conf.
set -eu
config=$(CDPATH='' cd -- "$(dirname -- "$0")/../files" && pwd)/mpv.conf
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
src=$work/mpv-$version
test -f "$src/meson.build"
# The version line names this build: "mpv v<version>-poulsback".
printf '%s-poulsback\n' "$version" > "$src/MPV_VERSION"
for patch in "$@"; do
    patch -d "$src" -p1 -F0 --no-backup-if-mismatch < "$patch"
done
# The distributions' own choices for a desktop player, minus libmpv (their libmpv
# package stays) and the documentation build; Vulkan is off (no Vulkan on GMA 500/600).
CFLAGS="-O2 $cpu_flags" LDFLAGS="-Wl,-O1,--as-needed" meson setup "$work/build" "$src" \
    --prefix=/usr --buildtype=plain --wrap-mode=nodownload \
    -Dcplayer=true -Dlibmpv=false -Dbuild-date=false -Dtests=false \
    -Dmanpage-build=disabled -Dhtml-build=disabled -Dpdf-build=disabled \
    -Dgl=enabled -Degl=enabled -Degl-x11=enabled -Degl-wayland=enabled -Degl-drm=enabled \
    -Dx11=enabled -Dwayland=enabled -Ddrm=enabled -Dgbm=enabled \
    -Dvaapi=enabled -Dvaapi-x11=enabled -Dvaapi-wayland=enabled -Dvaapi-drm=enabled \
    -Dalsa=enabled -Dlua=enabled -Dlibavdevice=enabled -Djpeg=enabled -Dzlib=enabled \
    -Dvulkan=disabled -Dvdpau=disabled -Dcaca=disabled -Djavascript=disabled \
    -Dsdl2-audio=disabled -Dsdl2-video=disabled -Dsdl2-gamepad=disabled \
    > "$out/mpv-configure.log"
ninja -C "$work/build" -j "$jobs" > "$out/mpv-compile.log"
DESTDIR="$out/root" meson install -C "$work/build" --strip --no-rebuild > "$out/mpv-install.log"
# Documentation, examples and the encoding profiles stay with the distribution's mpv packages.
rm -rf "$out/root/usr/share/doc" "$out/root/etc/mpv"
install -D -m 644 "$config" "$out/root/etc/mpv/mpv.conf"
# The written offer for the corresponding source travels with every package format.
install -D -m 644 "$(CDPATH='' cd -- "$(dirname -- "$0")/../files" && pwd)/copyright-mpv" \
    "$out/root/usr/share/licenses/poulsback-mpv/copyright"
# The full GPL text beside it, where no /usr/share/common-licenses exists (not Debian).
install -D -m 644 "$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)/LICENSES/GPL-2.0-or-later.txt" \
    "$out/root/usr/share/licenses/poulsback-mpv/GPL-2"
"$out/root/usr/bin/mpv" --no-config --version > "$out/mpv-version.txt"
grep -q "^mpv v$version-poulsback " "$out/mpv-version.txt"

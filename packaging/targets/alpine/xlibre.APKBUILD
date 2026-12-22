# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# XLibre for Alpine x86 (Alpine packages none), from build-xlibre.sh's install trees; abuild
# traces the shared-library dependencies. Packaged by package-native.sh with the candidate key.
# Like Debian's xserver-xlibre-core with xserver-common, the server takes protocol.txt from
# xorg-server-common, which Xwayland also keeps installed: Xorg's copy is XLibre's plus the
# removed DMX extension's request names.
# Each package provides the name of Xorg's, so that a world naming that one (setup-xorg-base's does)
# takes either: apk never installs both. Version 0 keeps Xorg's own the choice for the bare name and
# never meets poulsback-ddx's xorg-server>=21.
maintainer="Poulsback <repo@poulsback.in>"
pkgname=xlibre-xserver
pkgver=25.2.3
pkgrel=1
pkgdesc="XLibre X server"
url="https://github.com/X11Libre/xserver"
arch="x86"
license="MIT"
depends="xorg-server-common xkeyboard-config xkbcomp"
provides="xorg-server=0"
replaces="xorg-server"
subpackages="xlibre-xf86-input-libinput:_input"
options="!check !strip"

build() { :; }

package() {
    mkdir -p "$pkgdir/usr/bin" "$pkgdir/usr/lib/xorg"
    cp -a "$startdir/server/usr/bin/Xorg" "$pkgdir/usr/bin/"
    ln -s Xorg "$pkgdir/usr/bin/X"
    cp -a "$startdir/server/usr/lib/xorg/modules" "$pkgdir/usr/lib/xorg/"
    # The notices build-xlibre.sh combined (copyright-xlibre and the upstream COPYING).
    install -Dm644 "$startdir/server/usr/share/licenses/$pkgname/copyright" \
        "$pkgdir/usr/share/licenses/$pkgname/copyright"
}

_input() {
    pkgdesc="XLibre libinput input driver"
    depends="xlibre-xserver=$pkgver-r$pkgrel"
    provides="xf86-input-libinput=0"
    replaces="xf86-input-libinput"
    mkdir -p "$subpkgdir/usr/lib/xorg/modules/xlibre-25" "$subpkgdir/usr/share/X11"
    cp -a "$startdir/input/usr/lib/xorg/modules/xlibre-25/input" \
        "$subpkgdir/usr/lib/xorg/modules/xlibre-25/"
    cp -a "$startdir/input/usr/share/X11/xorg.conf.d" "$subpkgdir/usr/share/X11/"
    install -Dm644 "$startdir/input/usr/share/licenses/$subpkgname/copyright" \
        "$subpkgdir/usr/share/licenses/$subpkgname/copyright"
}

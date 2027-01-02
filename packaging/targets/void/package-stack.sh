#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Run in the pinned XBPS SDK of $XBPS_ARCH against a staged kernel and graphics build.
set -eu
test "$#" -eq 6
release=$1
version=$2
kernel_version=$3
payload=$4
output=$5
signing_key=$6
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
eval "$(python3 -I -B "$recipe/../../tools/render-packages.py" xbps-env \
    --version "$version" --kernel-release "$release" --kernel-version "$kernel_version")"
"$recipe/package-kernel.sh" "$release" "$kernel_version" "$payload/boot" \
    "$payload/modules" "$payload/headers" "$output" "$PB_KERNEL_PROVIDES" "$PB_KERNEL_CONFLICTS"
output=$(realpath "$output")
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT HUP INT TERM

graphics=$payload/graphics
driver=$(realpath "$recipe/../../..")
mkdir -p "$stage/meta/usr/share/doc/poulsback" "$stage/exclusive" \
    "$stage/meta-default" "$stage/meta-xorg" "$stage/meta-xlibre" "$stage/meta-wayland"
stage_files() {
    python3 -I -B "$recipe/../../tools/render-packages.py" stage "$1" --root "$stage/$2" \
        --libdir usr/lib --graphics "$graphics" --driver "$driver"
}
stage_files poulsback-mesa mesa
stage_files poulsback-vaapi va
# poulsback-env and its session hooks (packaging/files/env).
sh "$recipe/../../files/env/install.sh" "$stage/va" void
stage_files poulsback-ddx-xorg ddx
stage_files poulsback-ddx-xlibre ddx-xlibre
install -Dm755 "$graphics/ddx/poulsback_drv.so" "$stage/ddx/$PB_DDX_XORG_PATH"
install -Dm755 "$graphics/ddx-xlibre/poulsback_drv.so" "$stage/ddx-xlibre/$PB_DDX_XLIBRE_PATH"
printf '%s\n' "$release" > "$stage/meta/usr/share/doc/poulsback/kernel-release"
# XLibre (Void packages none): build_xlibre's install trees, minus what Void's
# xorg-server-common (protocol.txt) and other packages (gtf) own.
xlibre=$payload/xlibre
mkdir -p "$stage/xlibre-server/usr/lib/xorg" "$stage/xlibre-input/usr/lib/xorg/modules/xlibre-25" \
    "$stage/xlibre-input/usr/share/X11"
cp -a "$xlibre/server/usr/bin" "$xlibre/server/usr/libexec" "$stage/xlibre-server/usr/"
rm "$stage/xlibre-server/usr/bin/gtf"
cp -a "$xlibre/server/usr/lib/xorg/modules" "$stage/xlibre-server/usr/lib/xorg/"
cp -a "$xlibre/input/usr/lib/xorg/modules/xlibre-25/input" "$stage/xlibre-input/usr/lib/xorg/modules/xlibre-25/"
cp -a "$xlibre/input/usr/share/X11/xorg.conf.d" "$stage/xlibre-input/usr/share/X11/"
# Void's xorg-server ships this wrapper configuration; it is a conf_file of both servers, so
# swapping them keeps the installed copy, edited or not.
install -Dm644 /dev/stdin "$stage/xlibre-server/etc/X11/Xwrapper.config" <<'WRAPPER'
needs_root_rights = yes
WRAPPER
chmod 4755 "$stage/xlibre-server/usr/libexec/Xorg.wrap"
xlibre_version() {
    python3 -I -B -c 'import json, sys; print(json.load(open(sys.argv[1]))["xlibre"]["void_versions"][sys.argv[2]])' \
        "$driver/packaging/release.lock.json" "$1"
}

# conf_files DIR: print the package's conf_files (-F), every regular file its tree has in /etc.
# XBPS keeps an edited conf_file; the INSTALL script put into the tree keeps one in the upgrade
# from a package that had it as an ordinary file.
conf_files() {
    test -d "$stage/$1/etc" || return 0
    found=$(cd "$stage/$1" && find etc -type f -exec sha256sum {} + | sort -k 2 |
        sed 's|  |:/|' | tr '\n' ' ')
    sed "s|@CONF_FILES@|$found|" "$recipe/conf-files.sh" > "$stage/$1/INSTALL"
    chmod 0755 "$stage/$1/INSTALL"
    printf '%s' "$found" | sed 's/[0-9a-f]\{64\}://g'
}

# create_package NAME DESC DEPS CONFLICTS REPLACES PROVIDES DIR
# Packages with ELF payload get xbps-src's shared-library requires and depends. Every package
# carries the notices in $copyright as /usr/share/licenses/NAME/copyright and names $licence.
copyright=$recipe/../../files/copyright-poulsback
licence=MIT
create_package() {
    name=$1
    desc=$2
    deps=$3
    conflicts=$4
    replaces=$5
    provides=$6
    dir=$7
    install -Dm644 "$copyright" "$stage/$dir/usr/share/licenses/$name/copyright"
    conf=$(conf_files "$dir")
    requires=$(sh "$recipe/shlibs.sh" requires "$stage/$dir")
    if test -n "$requires"; then
        deps="$(sh "$recipe/shlibs.sh" depends "$stage/$dir")$deps"
    fi
    set -- xbps-create -A "$XBPS_ARCH" -n "${name}-${version}" -s "$desc" -D "$deps" \
        -l "$licence" -m 'Poulsback <repo@poulsback.in>' -H https://poulsback.in/
    test -z "$requires" || set -- "$@" --shlib-requires "$requires"
    test -z "$conflicts" || set -- "$@" -C "$conflicts"
    test -z "$replaces" || set -- "$@" -R "$replaces"
    test -z "$provides" || set -- "$@" -P "$provides"
    test -z "$conf" || set -- "$@" -F "$conf"
    "$@" "$stage/$dir"
}

cd "$output"
licence="MIT, SGI-B-2.0, BSD-3-Clause, BSD-2-Clause, HPND-sell-variant, ICU"
create_package poulsback-mesa "Poulsback OpenGL/EGL vendor for libglvnd" "$PB_MESA_DEPS" \
    "$PB_UAPI_CONFLICTS" "$PB_MESA_REPLACES" "" mesa
licence=MIT
create_package "$PB_DDX_XORG_NAME" "Poulsback Xorg driver" \
    "$PB_DDX_XORG_DEPS" "$PB_DDX_XORG_CONFLICTS" "$PB_DDX_XORG_REPLACES" "$PB_DDX_XORG_PROVIDES" ddx
create_package "$PB_DDX_XLIBRE_NAME" "Poulsback XLibre driver" \
    "$PB_DDX_XLIBRE_DEPS" "$PB_DDX_XLIBRE_CONFLICTS" "$PB_DDX_XLIBRE_REPLACES" "$PB_DDX_XLIBRE_PROVIDES" ddx-xlibre
create_package poulsback-vaapi "Poulsback VA-API driver and session environment" "" "$PB_UAPI_CONFLICTS" "" "" va
# Opt-in, never pulled by a metapackage: replaces (removes) the system Mesa vendor packages.
create_package poulsback-exclusive "Make Poulsback the only EGL vendor (opt-in)" \
    "$PB_EXCLUSIVE_DEPS" "" "$PB_EXCLUSIVE_REPLACES" "" exclusive
# The pinned XLibre packages carry their own versions and notices (build-xlibre.sh).
release_version=$version
version=$(xlibre_version server)
copyright=$xlibre/server/usr/share/licenses/xlibre-xserver/copyright
# Replacing and providing xorg-server hands its install mode (manual or automatic) to XLibre.
# It also replaces the Xorg selection's vesa fallback, whose ABI 25 dependency it does not provide.
create_package xlibre-xserver "XLibre X server" " xorg-server-common>=0 xkeyboard-config>=0 xkbcomp>=0" \
    "" "xorg-server>=0 xf86-video-vesa>=0" "xorg-server-$version" xlibre-server
server_version=$version
version=$(xlibre_version input_libinput)
copyright=$xlibre/input/usr/share/licenses/xlibre-xf86-input-libinput/copyright
create_package xlibre-xf86-input-libinput "XLibre libinput input driver" " xlibre-xserver>=$server_version" \
    "" "xf86-input-libinput>=0" "" xlibre-input
version=$release_version
copyright=$recipe/../../files/copyright-poulsback
create_package poulsback "Poulsback kernel and common graphics stack" "$PB_COMMON_DEPS" "" "" "" meta
# Opt-in replacement applications (release.lock apps), never pulled by a metapackage: they
# replace (remove) the system package and provide its name at the built upstream version, so
# its dependents stay satisfied. Their library relations were read in the apps image.
for built in "$payload"/apps/*; do
    test -d "$built/root" || continue
    app=$(basename "$built")
    cp -a "$built/root" "$stage/app-$app"
    license=$(python3 -I -B -c 'import json, sys; print(json.load(open(sys.argv[1]))["packages"][sys.argv[2]]["license"])' \
        "$recipe/../../packages.json" "poulsback-$app")
    conf=$(conf_files "app-$app")
    set -- xbps-create -A "$XBPS_ARCH" -n "poulsback-$app-$version" -s "$app built for GMA 500/600 (opt-in)" \
        -D "$(cat "$built/depends")" --shlib-requires "$(cat "$built/requires")" \
        -R "$app>=0" -P "$app-$(cat "$built/system-version")" -l "$license" \
        -m 'Poulsback <repo@poulsback.in>' -H https://poulsback.in/
    test -z "$conf" || set -- "$@" -F "$conf"
    "$@" "$stage/app-$app"
done
create_package poulsback-default-mode "Poulsback default display server selection (Xorg)" \
    "$PB_META_DEFAULT_DEPS" "$PB_META_DEFAULT_CONFLICTS" "" "$PB_META_DEFAULT_PROVIDES" meta-default
create_package poulsback-xorg "Poulsback stack for Xorg" \
    "$PB_META_XORG_DEPS" "$PB_META_XORG_CONFLICTS" "$PB_META_XORG_REPLACES" "$PB_META_XORG_PROVIDES" meta-xorg
create_package poulsback-xlibre "Poulsback stack for XLibre" \
    "$PB_META_XLIBRE_DEPS" "$PB_META_XLIBRE_CONFLICTS" "$PB_META_XLIBRE_REPLACES" "$PB_META_XLIBRE_PROVIDES" meta-xlibre
create_package poulsback-wayland "Poulsback stack for Wayland" \
    "$PB_META_WAYLAND_DEPS" "$PB_META_WAYLAND_CONFLICTS" "$PB_META_WAYLAND_REPLACES" "$PB_META_WAYLAND_PROVIDES" meta-wayland
xbps-rindex -a "$output"/*.xbps
xbps-rindex --sign --signedby 'Poulsback local test' --privkey "$signing_key" "$output"
xbps-rindex --sign-pkg --privkey "$signing_key" "$output"/*.xbps
openssl rsa -in "$signing_key" -pubout -out "$output/void-signing.pub.pem"

#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Assemble a candidate inside the native SDK from the canonical kernel payload.
set -eu
test "$#" -eq 6
format=$1
release=$2
version=$3
kernel_version=$4
release_id=$5
kernel_archive=$6
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
stage=$(mktemp -d /out/.native.XXXXXX)
trap 'rm -rf -- "$stage"' EXIT HUP INT TERM
case "$format" in
    apk)
        payload=$stage/alpine/package/payload
        xlibre=$stage/alpine/xlibre
        ;;
    *)
        payload=$stage/payload
        xlibre=$payload/xlibre
        ;;
esac
mkdir -p "$payload/graphics"
cp -a /kernel/boot /kernel/modules /kernel/headers "$payload/"
cp -a /out/graphics/mesa /out/graphics/ddx /out/graphics/ddx-xlibre /out/graphics/va \
    "$payload/graphics/"
# Replacement applications (release.lock apps), when the target has any.
if test -d /out/apps; then cp -a /out/apps "$payload/"; fi
# The XLibre packages, where the distribution has none.
if test -d /out/xlibre/server; then
    mkdir -p "$xlibre"
    cp -a /out/xlibre/server /out/xlibre/input "$xlibre/"
fi
# The builds ran as the calling user. The recipes and the package tools copy owners and modes, and
# that user's number is the first account's on an installed system.
chown -R 0:0 "$stage"
chmod -R go-w "$stage"
mkdir -m700 /out/local-signing
case "$format" in
    apk)
        mkdir "$stage/kbuild" /out/candidate
        tar -xf "$kernel_archive" --strip-components=1 -C "$stage/kbuild"
        cp /kernel/boot/config "$stage/kbuild/.config"
        sh "$recipe/../targets/alpine/native-headers.sh" "$stage/kbuild" "$payload/headers"
        # abuild >= 3.25 defaults to ~/.config/abuild; pin the key directory the copies below read.
        export ABUILD_USERDIR=/root/.abuild
        abuild-keygen -a -n
        cp /root/.abuild/*.rsa.pub /etc/apk/keys/
        cp /root/.abuild/*.rsa.pub /out/candidate/
        export REPODEST=/out/candidate
        # XLibre joins the same signed index.
        cp "$recipe/../targets/alpine/xlibre.APKBUILD" "$xlibre/APKBUILD"
        (cd "$xlibre" && abuild -F -d)
        sh "$recipe/../targets/alpine/package-stack.sh" "$release" "$version" "$stage/alpine/package"
        ;;
    xbps)
        export XBPS_ARCH="$POULSBACK_ARCH"
        openssl genrsa -out /out/local-signing/void.pem 3072
        sh "$recipe/../targets/void/package-stack.sh" "$release" "$version" "$kernel_version" \
            "$payload" /out/candidate /out/local-signing/void.pem
        ;;
    ebuild)
        sh "$recipe/../targets/gentoo/package-stack.sh" "$release" "$version" "$kernel_version" \
            "$release_id" "$payload" /out/candidate /out/local-signing/gnupg
        ;;
    *) exit 2 ;;
esac

#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# install.sh ROOT FAMILY: stage poulsback-env, its sets and its session hooks under ROOT.
# FAMILY debian: Xsession.d and the systemd user generator; gentoo: xinitrc.d and the
# generator (OpenRC or systemd); void, alpine: xinitrc.d (no systemd).
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
root=$1
case "$2" in
    debian) xhook=etc/X11/Xsession.d/60poulsback-env generator=yes ;;
    gentoo) xhook=etc/X11/xinit/xinitrc.d/60-poulsback-env.sh generator=yes ;;
    void | alpine) xhook=etc/X11/xinit/xinitrc.d/60-poulsback-env.sh generator=no ;;
    *) exit 2 ;;
esac
install -Dm755 "$here/poulsback-env" "$root/usr/bin/poulsback-env"
for set in gstreamer-va gtk3-gles; do
    install -Dm644 "$here/$set.env" "$root/usr/share/poulsback/env/$set.env"
done
mkdir -p "$root/usr/share/poulsback/env/default"
ln -sfn ../gstreamer-va.env "$root/usr/share/poulsback/env/default/gstreamer-va"
install -Dm644 "$here/profile.sh" "$root/etc/profile.d/poulsback-env.sh"
# xinit and display-manager session scripts source only executable xinitrc.d scripts;
# Debian's Xsession.d (run-parts --list) takes any mode.
case "$xhook" in
    *xinitrc.d*) install -Dm755 "$here/xsession" "$root/$xhook" ;;
    *) install -Dm644 "$here/xsession" "$root/$xhook" ;;
esac
if test "$generator" = yes; then
    install -Dm755 "$here/generator" "$root/usr/lib/systemd/user-environment-generators/20-poulsback-env"
fi

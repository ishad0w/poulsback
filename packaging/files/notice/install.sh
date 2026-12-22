#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# install.sh ROOT: the notice files under a package's staging root, on every target.
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
install -Dm755 "$here/notice" "$1/usr/libexec/poulsback/notice"
install -Dm644 "$here/poulsback-notice.desktop" "$1/etc/xdg/autostart/poulsback-notice.desktop"
install -Dm644 "$here/70-poulsback-sleep.rules" "$1/usr/lib/udev/rules.d/70-poulsback-sleep.rules"

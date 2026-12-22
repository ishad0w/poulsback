# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# shellcheck shell=sh
# The files of Void and Alpine releases up to 0.20261217 belong to uid 1000, normally the first
# account, which could replace a kernel module. An upgrade corrects the files it replaces; this
# gives root those it keeps: the kernels and headers beside the new ones, and poulsback-mpv's
# configuration once it is edited, with its directory and the copy that its own upgrade script
# makes.
for path in /lib/modules/*-poulsback-* /usr/src/*-poulsback-* /etc/mpv/mpv.conf*; do
    test ! -e "$path" || chown -hR 0:0 "$path"
done
test ! -d /etc/mpv || chown -h 0:0 /etc/mpv

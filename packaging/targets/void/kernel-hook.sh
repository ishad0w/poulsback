#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
#
# Void's generic kernel INSTALL/REMOVE script: run the kernel-hooks trigger for
# /etc/kernel.d with this kernel's release. Arguments: ACTION PKGNAME VERSION UPDATE CONF_FILE.
export PATH="/bin:/sbin:/usr/bin:/usr/sbin:/usr/local/bin:/usr/local/sbin"
TRIGGERSDIR="./usr/libexec/xbps-triggers"
export kernel_hooks_version="@RELEASE@"
case "$1" in
pre|post)
    "$TRIGGERSDIR/kernel-hooks" run "$1-@ACTION@" "$2" "$3" "$4" "$5" || exit $?
    ;;
esac
exit 0

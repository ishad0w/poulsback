#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# APT candidate checks in a clean Debian container (packaging/tests/package-check.py):
#   deb.sh prepare|install   with the candidate at /candidate and SUITE set.
set -eu
export DEBIAN_FRONTEND=noninteractive
apt="apt-get -y -q -o Acquire::Retries=5 -o Dpkg::Use-Pty=0"
# The recommended command of docs/using/install.md.
packages="poulsback poulsback-exclusive"
case "$1" in
    prepare)
        echo "deb [signed-by=/candidate/test-keyring.gpg] file:/candidate $SUITE main" \
            > /etc/apt/sources.list.d/poulsback.list
        apt-get -q -o Acquire::Retries=5 update
        # shellcheck disable=SC2086
        $apt --download-only install $packages
        ;;
    install)
        # shellcheck disable=SC2086
        $apt install $packages
        ;;
    *) exit 2 ;;
esac

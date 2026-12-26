#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# The server and DDX relations of an APT candidate (relations.sh):
#   deb-relations.sh switch|wayland   with the candidate at /candidate and SUITE set.
set -eu
export DEBIAN_FRONTEND=noninteractive LC_ALL=C
# shellcheck source=packaging/tests/formats/relations.sh
. "$(dirname -- "$0")/relations.sh"

add() { apt-get -y -qq -o Acquire::Retries=5 -o Dpkg::Use-Pty=0 install "$1" > /dev/null; }
owner() { dpkg -S "$1" | cut -d: -f1; }
has() { dpkg -l "$1" 2> /dev/null | grep -q '^ii'; }
apart() {
    if output=$(dpkg --install /candidate/pool/main/"$1"_*.deb 2>&1); then
        fail "dpkg installed $1 next to $2"
    fi
    conflict "$1" "$output"
    dpkg --purge "$1" > /dev/null 2>&1 || true
}

echo "deb [signed-by=/candidate/test-keyring.gpg] file:/candidate $SUITE main" \
    > /etc/apt/sources.list.d/poulsback.list
apt-get -qq -o Acquire::Retries=5 update
xlibre_ddx=xserver-xlibre-video-poulsback
relations "$1" xserver-xorg-core xserver-xlibre-core xserver-xorg-video-poulsback "$xlibre_ddx"
if test "$1" = wayland; then
    # The XLibre DDX alone brings the only server with its ABI.
    add "$xlibre_ddx"
    only_ddx /usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so "$xlibre_ddx"
    has xserver-xlibre-core || fail "no xserver-xlibre-core with $xlibre_ddx"
    ! has xserver-xorg-core || fail "xserver-xorg-core installed next to XLibre"
    echo "PASS $xlibre_ddx alone"
fi

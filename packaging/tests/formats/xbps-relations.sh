#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# The server and DDX relations of an XBPS candidate, which carries the XLibre server
# (relations.sh):
#   xbps-relations.sh switch|wayland   with the candidate at /candidate.
set -eu
# shellcheck source=packaging/tests/formats/relations.sh
. "$(dirname -- "$0")/relations.sh"

add() { xbps-install -y "$1" > /dev/null; }
owner() { xbps-uhelper getpkgname "$(xbps-query -o "$1" | sed -n '1s/: .*//p')"; }
has() { xbps-query "$1" > /dev/null 2>&1; }
apart() {
    # The candidate's xlibre-xserver replaces xorg-server and gives way to it: the servers swap.
    if output=$(xbps-install -n "$1" 2>&1); then
        printf '%s\n' "$output" | grep -q "^$2-[0-9][^ ]* remove " || fail "xbps keeps $2 next to $1"
    else
        conflict "$1" "$output"
    fi
}

echo repository=/candidate > /etc/xbps.d/00-poulsback.conf
# xbps asks on stdin whether to trust a new repository key; the check trusts the candidate's.
yes | xbps-install -S > /dev/null
xbps-install -y -u xbps > /dev/null
xbps-install -y findutils > /dev/null
relations "$1" xorg-server xlibre-xserver poulsback-ddx poulsback-ddx-xlibre

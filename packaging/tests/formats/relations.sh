#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# shellcheck shell=sh
# The server and DDX relations of a candidate in a clean container, sourced by deb-relations.sh
# and xbps-relations.sh (package-check.py --relations). They define:
#   add PACKAGE        install from the candidate
#   owner PATH         the package that owns PATH
#   has PACKAGE        whether it is installed
#   apart DDX SERVER   fail if DDX can join the installed SERVER, the other DDX's
# and call relations CASE with the names of their server and DDX packages. switch: Xorg,
# XLibre and back; each server loads its DDX and does not take the other one. wayland: neither a
# server nor a DDX.

fail() {
    echo "FAIL $*" >&2
    exit 1
}

ddx_files() {
    find /usr/lib/xorg/modules -name poulsback_drv.so 2>/dev/null | sort
}

# only_ddx PATH PACKAGE: the one installed DDX.
only_ddx() {
    found=$(ddx_files)
    test "$found" = "$1" || fail "expected only $1, found: $found"
    package=$(owner "$1")
    test "$package" = "$2" || fail "expected $2 to own $1, not $package"
}

# conflict PACKAGE OUTPUT: the package manager refused PACKAGE for a conflict, not for another
# reason such as a missing dependency.
conflict() {
    printf '%s\n' "$2" | grep -qi conflict || fail "$1 refused without a conflict: $2"
}

# headless SERVER ABI: SERVER loads the Poulsback DDX, for video driver ABI, and libinput.
headless() {
    log=/tmp/test-xorg.log
    rm -f "$log"
    cat > /tmp/test-xorg.conf <<'EOF'
Section "Module"
    Load "libinput"
EndSection
Section "Device"
    Identifier "pb"
    Driver "poulsback"
EndSection
EOF
    /usr/bin/Xorg :99 -config /tmp/test-xorg.conf -logfile "$log" -novtswitch -sharevts \
        > /dev/null 2>&1 || true
    for line in "$1" "Loading .*/poulsback_drv.so" "poulsback: driver for poulsback" \
        "ABI class: X.Org Video Driver, version $2" "Loading .*/libinput_drv.so"; do
        grep -q "$line" "$log" || { cat "$log"; fail "not in the server's log: $line"; }
    done
    ! grep -E "undefined symbol|ABI major version|module requirement mismatch" "$log" ||
        fail "ABI or symbol error in the server's log"
}

# relations CASE XORG XLIBRE XORG_DDX XLIBRE_DDX
relations() {
    xorg=$2
    xlibre=$3
    xorg_ddx=$4
    xlibre_ddx=$5
    xorg_path=/usr/lib/xorg/modules/drivers/poulsback_drv.so
    xlibre_path=/usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so
    case "$1" in
        switch)
            echo "--- poulsback-xorg ---"
            add poulsback-xorg
            only_ddx "$xorg_path" "$xorg_ddx"
            apart "$xlibre_ddx" "$xorg"
            headless "X.Org X Server" "25\."
            echo "--- poulsback-xorg -> poulsback-xlibre ---"
            add poulsback-xlibre
            only_ddx "$xlibre_path" "$xlibre_ddx"
            apart "$xorg_ddx" "$xlibre"
            headless "XLibre X Server" "28\.0"
            echo "--- poulsback-xlibre -> poulsback-xorg ---"
            add poulsback-xorg
            only_ddx "$xorg_path" "$xorg_ddx"
            ;;
        wayland)
            echo "--- poulsback-wayland ---"
            add poulsback-wayland
            for package in "$xorg" "$xlibre" "$xorg_ddx" "$xlibre_ddx"; do
                ! has "$package" || fail "$package installed with poulsback-wayland"
            done
            test -z "$(ddx_files)" || fail "a DDX is present with poulsback-wayland"
            ;;
        *) exit 2 ;;
    esac
    echo "PASS $1"
}

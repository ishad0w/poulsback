#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Headless check of the labwc patch (packaging/patches/labwc): labwc on the wlroots headless
# backend with Xwayland, a top-layer panel (labwc-layer-panel, red) and override-redirect
# windows (labwc-or-window, green). The pixel under the panel shows which one is on top.
# Prints one "ok STEP" or "FAIL STEP" line per step, then probe=<failures>.
# Usage: labwc-top-layer-check.sh DIR, with DIR holding labwc-layer-panel and
# labwc-or-window. Run it as a user with a passwd entry: Xwayland admits local users only.
set -u
dir=$1
if [ "${2-}" != session ]; then
    XDG_RUNTIME_DIR=$(mktemp -d)
    export XDG_RUNTIME_DIR WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
    export WLR_LIBINPUT_NO_DEVICES=1
    unset WAYLAND_DISPLAY DISPLAY
    timeout 180 labwc -s "sh $0 $dir session" 2>/dev/null
    rm -rf "$XDG_RUNTIME_DIR"
    exit 0
fi

failures=0
pixel() { grim -t ppm -g "$1,$2 1x1" - 2>/dev/null | tail -c 3 | od -An -tx1 | tr -d ' \n'; }
# expect STEP TOP [MID]: after 2 s, the pixel at (5,5) under the panel is TOP and the one at
# (600,400) inside the output is MID.
expect() {
    sleep 2
    top=$(pixel 5 5)
    mid=$(pixel 600 400)
    if [ "$top" = "$2" ] && { [ -z "${3-}" ] || [ "$mid" = "${3-}" ]; }; then
        echo "ok $1"
    else
        echo "FAIL $1 (top $top, mid $mid)"
        failures=$((failures + 1))
    fi
}
window() {
    "$dir/labwc-or-window" "$@" >/dev/null &
    win=$!
}
close() {
    kill "$win"
    wait "$win" 2>/dev/null
}
panel=ff0000
game=00ff00

# labwc starts Xwayland for the first X client. A window mapped while Xwayland is still starting
# was never drawn (1 in 2 first starts of a release walk), so the check starts it first.
tries=0
until "$dir/labwc-or-window" ready 2>/dev/null; do
    tries=$((tries + 1))
    if [ "$tries" -ge 20 ]; then
        echo "FAIL Xwayland does not start"
        failures=$((failures + 1))
        break
    fi
    sleep 1
done
sleep 1

"$dir/labwc-layer-panel" >/dev/null &
bar=$!
expect "the panel is drawn" $panel
window full
expect "a root-sized override-redirect window hides the panel" $game $game
close
expect "the panel is back after it unmaps" $panel
window emul 640 480
expect "a 640x480 window in an emulated 640x480 mode hides the panel" $game $game
close
expect "the panel is back after the emulated mode ends" $panel
window small 300 200
expect "a 300x200 override-redirect window leaves the panel" $panel
close
window grow 300 200
expect "a 300x200 window before it grows leaves the panel" $panel
expect "the window grown to the root hides the panel" $game $game
close
expect "the panel is back after the grown window unmaps" $panel
kill "$bar"
echo "probe=$failures"
kill "$LABWC_PID"

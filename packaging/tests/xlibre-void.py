#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Container XBPS tests of a matrix Void candidate (it carries the XLibre server): Xorg/XLibre
switches, the other DDX refused, headless loads of each DDX (a, c, e) and Wayland only (b).
Upgrades to newer releases are release-path.py's (QEMU, real kernel).
"""

import argparse
import json
from pathlib import Path
import subprocess


TEST_SCRIPT = r"""
set -eu
export XBPS_ARCH=i686
mkdir -p /etc/xbps.d

xi() {
    yes | xbps-install -y -S "$@" >/dev/null
}
xq() {
    xbps-query "$@"
}

check_one_ddx() {
    expected_path=$1
    expected_pkg=$2
    found=$(find /usr/lib/xorg/modules -name 'poulsback_drv.so' 2>/dev/null | sort)
    if [ "$found" != "$expected_path" ]; then
        echo "FAIL expected only $expected_path, found: $found" >&2
        exit 1
    fi
    owner=$(xq -o "$expected_path" | awk -F: '{print $1}' | sed 's/-[0-9].*$//')
    if [ "$owner" != "$expected_pkg" ]; then
        echo "FAIL expected owner $expected_pkg, got $owner" >&2
        exit 1
    fi
}

check_headless() {
    expected_server=$1
    expected_abi=$2
    conf=/tmp/test-xorg.conf
    log=/tmp/test-xorg.log
    rm -f "$log"
    cat > "$conf" <<'EOF'
Section "Module"
    Load "libinput"
EndSection
Section "Device"
    Identifier "pb"
    Driver "poulsback"
EndSection
EOF
    /usr/bin/Xorg :99 -config "$conf" -logfile "$log" -novtswitch -sharevts >/dev/null 2>&1 || true
    grep -q "$expected_server" "$log" || { echo "FAIL $expected_server not in log"; cat "$log"; exit 1; }
    grep -q "Loading .*/poulsback_drv.so" "$log" || { echo "FAIL poulsback_drv.so not loaded"; cat "$log"; exit 1; }
    grep -q "ABI class: X.Org Video Driver, version $expected_abi" "$log" || { echo "FAIL ABI $expected_abi not in log"; cat "$log"; exit 1; }
    grep -q "poulsback: driver for poulsback" "$log" || { echo "FAIL poulsback Identify not in log"; cat "$log"; exit 1; }
    grep -q "Loading .*/libinput_drv.so" "$log" || { echo "FAIL libinput_drv.so not loaded"; cat "$log"; exit 1; }
    if grep -E "undefined symbol|ABI major version|module requirement mismatch" "$log"; then
        echo "FAIL ABI/symbol error in log" >&2
        exit 1
    fi
}

case "$1" in
  a_c_e)
    echo "--- (a) step 1: poulsback-xorg ---"
    xi -R /repos/new poulsback-xorg
    check_one_ddx /usr/lib/xorg/modules/drivers/poulsback_drv.so poulsback-ddx
    echo "--- (c) with Xorg installed, poulsback-ddx-xlibre cannot coexist with xorg-server ---"
    # The candidate's xlibre-xserver replaces xorg-server: refused, or the servers swap.
    if plan=$(xbps-install -n -R /repos/new --ignore-conf-repos poulsback-ddx-xlibre 2>&1) &&
        ! printf '%s\n' "$plan" | grep -q '^xorg-server-[^ ]* remove '; then
        echo "FAIL xbps keeps xorg-server alongside poulsback-ddx-xlibre" >&2
        exit 1
    fi
    echo "--- (e) headless Xorg ---"
    check_headless "X.Org X Server" "25."

    echo "--- (a) step 2: switch poulsback-xorg -> poulsback-xlibre ---"
    xi -R /repos/new poulsback-xlibre
    check_one_ddx /usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so poulsback-ddx-xlibre
    echo "--- (c) with XLibre installed, poulsback-ddx cannot coexist with xlibre-xserver (xlibre conflict check) ---"
    if xbps-install -n -R /repos/new --ignore-conf-repos poulsback-ddx >/dev/null 2>&1; then
        echo "FAIL xbps allowed poulsback-ddx with xlibre-xserver installed (xlibre conflict check)" >&2
        exit 1
    fi
    echo "--- (e) headless XLibre ---"
    check_headless "XLibre X Server" "28.0"

    echo "--- (a) step 3: switch poulsback-xlibre -> poulsback-xorg ---"
    xi -R /repos/new poulsback-xorg
    check_one_ddx /usr/lib/xorg/modules/drivers/poulsback_drv.so poulsback-ddx
    echo "PASS (a)(c)(e)"
    ;;
  b)
    echo "--- (b) poulsback-wayland on clean system ---"
    xi -R /repos/new poulsback-wayland
    for pkg in xorg-server xlibre-xserver poulsback-ddx poulsback-ddx-xlibre; do
        if xq "$pkg" >/dev/null 2>&1; then
            echo "FAIL $pkg installed with poulsback-wayland" >&2
            exit 1
        fi
    done
    if find /usr/lib/xorg/modules -name 'poulsback_drv.so' 2>/dev/null | grep -q .; then
        echo "FAIL poulsback_drv.so present with poulsback-wayland" >&2
        exit 1
    fi
    echo "PASS (b)"
    ;;
esac
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cell", required=True, type=Path, help="Matrix Void target output")
    parser.add_argument("--image", default="pb-pkg-void:sdk-r3-i686")
    args = parser.parse_args()
    cell = args.cell.resolve()
    manifest = json.loads((cell / "manifest.json").read_text())
    for case in ("a_c_e", "b"):
        subprocess.run(
            [
                "docker",
                "run",
                "--rm",
                "--pull=never",
                "--memory=4g",
                "--pids-limit=256",
                "-v",
                f"{cell / 'candidate'}:/repos/new:ro",
                args.image,
                "sh",
                "-c",
                TEST_SCRIPT,
                "test",
                case,
            ],
            check=True,
        )
    print(f"ALL PASS {manifest['target']} XLibre/Xorg/Wayland relations on {args.image}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
"""Clean-container APT tests of a matrix Debian candidate: Xorg/XLibre switches, the
other DDX refused, headless server loads of each DDX (a, c, e) and Wayland only (b).
Upgrades to newer releases are release-path.py's (QEMU, real kernel).
"""

import argparse
import json
from pathlib import Path
import subprocess


TEST_SCRIPT = r"""
set -eu
export DEBIAN_FRONTEND=noninteractive
suite=$2
# The candidate exactly as the matrix signed it; the guest trusts only its key.
printf 'deb [signed-by=/repos/new/test-keyring.gpg] file:/repos/new %s main\n' "$suite" \
    > /etc/apt/sources.list.d/poulsback-test.list
apt-get update -qq

check_one_ddx() {
    expected_path=$1
    expected_pkg=$2
    found=$(find /usr/lib/xorg/modules -name 'poulsback_drv.so' 2>/dev/null | sort)
    if [ "$found" != "$expected_path" ]; then
        echo "FAIL expected only $expected_path, found: $found" >&2
        exit 1
    fi
    owner=$(dpkg -S "$expected_path" | cut -d: -f1)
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
    apt-get install -y -qq poulsback-xorg >/dev/null
    check_one_ddx /usr/lib/xorg/modules/drivers/poulsback_drv.so xserver-xorg-video-poulsback
    echo "--- (c) with Xorg installed, XLibre DDX is refused (dry-run without removing Xorg) ---"
    if dpkg --install /repos/new/pool/main/xserver-xlibre-video-poulsback_*.deb >/dev/null 2>&1; then
        echo "FAIL dpkg allowed xserver-xlibre-video-poulsback alongside Xorg" >&2
        exit 1
    fi
    dpkg --purge xserver-xlibre-video-poulsback >/dev/null 2>&1 || true
    echo "--- (e) headless Xorg ---"
    check_headless "X.Org X Server" "25."

    echo "--- (a) step 2: switch poulsback-xorg -> poulsback-xlibre ---"
    apt-get install -y -qq poulsback-xlibre >/dev/null
    check_one_ddx /usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so xserver-xlibre-video-poulsback
    echo "--- (c) with XLibre installed, Xorg DDX is refused ---"
    if dpkg --install /repos/new/pool/main/xserver-xorg-video-poulsback_*.deb >/dev/null 2>&1; then
        echo "FAIL dpkg allowed xserver-xorg-video-poulsback alongside XLibre" >&2
        exit 1
    fi
    dpkg --purge xserver-xorg-video-poulsback >/dev/null 2>&1 || true
    echo "--- (e) headless XLibre ---"
    check_headless "XLibre X Server" "28.0"

    echo "--- (a) step 3: switch poulsback-xlibre -> poulsback-xorg ---"
    apt-get install -y -qq poulsback-xorg >/dev/null
    check_one_ddx /usr/lib/xorg/modules/drivers/poulsback_drv.so xserver-xorg-video-poulsback
    echo "PASS (a)(c)(e)"
    ;;
  b)
    echo "--- (b) poulsback-wayland on clean system ---"
    apt-get install -y -qq poulsback-wayland >/dev/null
    if dpkg -l xserver-xorg-core xserver-xlibre-core xserver-xorg-video-poulsback xserver-xlibre-video-poulsback 2>/dev/null | grep -q '^ii'; then
        echo "FAIL X server or DDX installed with poulsback-wayland" >&2
        dpkg -l | grep -E 'xserver|poulsback'
        exit 1
    fi
    if find /usr/lib/xorg/modules -name 'poulsback_drv.so' 2>/dev/null | grep -q .; then
        echo "FAIL poulsback_drv.so present with poulsback-wayland" >&2
        exit 1
    fi
    echo "--- the XLibre DDX alone pulls the only server with its ABI (xserver-xlibre-core) ---"
    apt-get install -y -qq xserver-xlibre-video-poulsback >/dev/null
    check_one_ddx /usr/lib/xorg/modules/xlibre-25/drivers/poulsback_drv.so xserver-xlibre-video-poulsback
    dpkg -l xserver-xlibre-core 2>/dev/null | grep -q '^ii' || { echo "FAIL no xserver-xlibre-core"; exit 1; }
    if dpkg -l xserver-xorg-core 2>/dev/null | grep -q '^ii'; then
        echo "FAIL xserver-xorg-core installed next to XLibre" >&2
        exit 1
    fi
    echo "PASS (b) + standalone XLibre DDX"
    ;;
esac
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cell", required=True, type=Path, help="Matrix Debian target output")
    parser.add_argument("--image", required=True, help="Clean Debian i386 image of that suite")
    args = parser.parse_args()
    cell = args.cell.resolve()
    manifest = json.loads((cell / "manifest.json").read_text())
    suite = json.loads((Path(__file__).resolve().parents[1] / "release.lock.json").read_text())[
        "targets"
    ][manifest["target"]]["suite"]
    for case in ("a_c_e", "b"):
        subprocess.run(
            [
                "docker",
                "run",
                "--rm",
                "--pull=never",
                "--platform=linux/386",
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
                suite,
            ],
            check=True,
        )
    print(f"ALL PASS {manifest['target']} XLibre/Xorg/Wayland relations on {args.image}")


if __name__ == "__main__":
    main()

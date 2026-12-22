#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Build the DDX (Xorg, plus XLibre when its SDK is staged) and VA-API against the container's SDK.
set -eu
test "$#" -eq 3
driver=$1
raster=$2
out=$3
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
test -f "$raster"
mkdir -p "$out/ddx"
python3 -I -B "$recipe/build-ddx.py" \
    --driver "$driver" \
    --raster "$raster" \
    --output "$out/ddx/poulsback_drv.so" \
    --server xorg
xorg_sdk=$(pkg-config --variable=sdkdir xorg-server)
python3 -I -B "$recipe/check-ddx-module.py" \
    "$out/ddx/poulsback_drv.so" \
    --server xorg \
    --sdk-dir "$xorg_sdk"
# Every target packages both servers: XLIBRE_PKG_CONFIG_PATH names the staged XLibre SDK.
mkdir -p "$out/ddx-xlibre"
python3 -I -B "$recipe/build-ddx.py" \
    --driver "$driver" \
    --raster "$raster" \
    --output "$out/ddx-xlibre/poulsback_drv.so" \
    --server xlibre \
    --pkg-config-path "${XLIBRE_PKG_CONFIG_PATH:-}"
xlibre_sdk=$(PKG_CONFIG_PATH="${XLIBRE_PKG_CONFIG_PATH:-}${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" \
    pkg-config --variable=sdkdir xlibre-server)
python3 -I -B "$recipe/check-ddx-module.py" \
    "$out/ddx-xlibre/poulsback_drv.so" \
    --server xlibre \
    --sdk-dir "$xlibre_sdk"
python3 -I -B "$driver/tools/build-va.py" --output "$out/va" --raster-lib "$raster"

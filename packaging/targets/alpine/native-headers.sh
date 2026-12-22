#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Replace the kernel header package's host executables with musl builds.
set -eu
test "$#" -eq 2
source=$1
headers=$2
make -C "$source" ARCH=x86 olddefconfig
make -C "$source" ARCH=x86 -j4 modules_prepare
find "$headers/scripts" "$headers/tools" -type f | while IFS= read -r host_tool; do
    if ! readelf -h "$host_tool" >/dev/null 2>&1; then
        continue
    fi
    compiled="$source/${host_tool#"$headers"/}"
    if [ -x "$compiled" ]; then
        install -m755 "$compiled" "$host_tool"
    else
        rm -f "$host_tool"
    fi
done
test -x "$headers/scripts/basic/fixdep"
test -x "$headers/scripts/mod/modpost"
test -s "$headers/Module.symvers"

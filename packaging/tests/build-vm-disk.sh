#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Run on a new 8 GiB disk with one DOS partition at sector 2048. Use a
# disposable root container to preserve archive ownership.
set -eu
test "$#" -eq 3
archive=$1
output=$2
owner=$3
test -f "$output"
test "$(stat -c %s "$output")" -eq 8589934592
root=$(mktemp -d)
trap 'rm -rf -- "$root"' EXIT HUP INT TERM
tar -xf "$archive" -C "$root"
rm -f "$root/.dockerenv" "$root/run/.containerenv"
mkdir -p "$root/boot" "$root/dev" "$root/proc" "$root/run" "$root/sys"
mke2fs -q -t ext4 -F -d "$root" -L pbvm-root -b 4096 -E offset=1048576,nodiscard \
    "$output" 2096896
chown "$owner" "$output"

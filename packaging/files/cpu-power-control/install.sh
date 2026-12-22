#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# install.sh ROOT: the CPU power settings' boot script and its systemd unit under a package's
# staging root, on every target (the unit is inert without systemd and until enabled).
set -eu
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
install -Dm755 "$here/cpu-power-control" "$1/usr/libexec/poulsback/cpu-power-control"
install -Dm644 "$here/poulsback-cpu-power-control.service" "$1/usr/lib/systemd/system/poulsback-cpu-power-control.service"

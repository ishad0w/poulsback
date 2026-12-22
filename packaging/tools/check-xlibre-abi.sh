#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Assert that a staged XLibre SDK has the video ABI the DDX package declares (28.0,
# no legacy NVIDIA padding). The pkg-config abi_videodrv value cannot say it:
# upstream's extraction prints both branches of the padding #ifdef.
# Usage: check-xlibre-abi.sh <sdk-include-xorg-dir>
set -eu
test "$#" -eq 1
# pkg-config prints a list of flags.
# shellcheck disable=SC2046
printf '%s\n' '#include <xorg-server.h>' '#include <xf86Module.h>' \
    '_Static_assert(ABI_VIDEODRV_VERSION == SET_ABI_VERSION(28, 0), "XLibre video ABI 28.0");' \
    '_Static_assert(ABI_XINPUT_VERSION == SET_ABI_VERSION(26, 0), "XLibre input ABI 26.0");' |
    cc -fsyntax-only -x c -I "$1" $(pkg-config --cflags pixman-1) -

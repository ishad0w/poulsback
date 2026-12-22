#!/bin/bash
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
#
# dracut module 90poulsback: as the initramfs-tools hook, poulsback.ko joins the initramfs of a
# kernel that carries it (udev binds it from its modalias), and any other kernel skips this
# module without a message.

check() {
    # dracut sets $kernel.
    # shellcheck disable=SC2154
    modinfo -k "$kernel" poulsback &>/dev/null || return 255
    return 0
}

depends() {
    return 0
}

installkernel() {
    # Not only when loaded: the host may run another kernel while this one's image is built.
    hostonly='' instmods poulsback
}

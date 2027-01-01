#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Build an architecture's common kernel, signed modules and external-module headers in the staged
# Linux tree (the working directory). Arguments: the kernel series directory (kernel/linux/SERIES,
# whose configuration tools/kernel_config.py resolves), the architecture (i686 or x86_64), the
# release, jobs, the payload directory and the build timestamp.
set -eu
test "$#" -eq 6
series=$1
arch=$2
release=$3
jobs=$4
payload=$5
case "$arch" in
    i686) settings='X86_32 X86_PAE HIGHMEM' ;;
    x86_64) settings=X86_64 ;;
    *) exit 2 ;;
esac
export KBUILD_BUILD_TIMESTAMP="$6"
export LC_ALL=C KBUILD_BUILD_USER=poulsback KBUILD_BUILD_HOST="$arch"
SOURCE_DATE_EPOCH=$(date -u -d "$KBUILD_BUILD_TIMESTAMP" +%s)
export SOURCE_DATE_EPOCH

kernel_make()
{
    make ARCH=x86 CC=gcc HOSTCC=gcc KCONFIG_CONFIG=.config "$@"
}

python3 -I -B "$(dirname "$0")/../../tools/kernel_config.py" "$series" "$arch" "$release"
for setting in $settings BLK_DEV_INITRD MODULES MODVERSIONS MODULE_SIG MODULE_SIG_ALL; do
    grep -Fx "CONFIG_${setting}=y" .config
done
grep -Fx CONFIG_DRM_GMA500=m .config
kernel_make -j"$jobs" bzImage modules
kernel_make INSTALL_MOD_PATH="$payload" INSTALL_MOD_STRIP=1 DEPMOD=true modules_install
rm -f "$payload/lib/modules/$release/build" "$payload/lib/modules/$release/source"
mv "$payload/lib/modules" "$payload/modules"
rmdir "$payload/lib"
mkdir "$payload/boot" "$payload/headers"
cp arch/x86/boot/bzImage "$payload/boot/vmlinuz"
cp .config "$payload/boot/config"
cp System.map "$payload/boot/"
# Preserve the exact generated inputs and native host utilities used by Kbuild.
{
    printf '%s\0' Makefile Kconfig .config Module.symvers
    find include scripts -type f -print0 -o -type l -print0
    # An external module's build runs objtool where the configuration has it (x86_64).
    test ! -f tools/objtool/objtool || printf '%s\0' tools/objtool/objtool
    find arch/x86 -type f \( -path '*/include/*' -o -path '*/scripts/*' -o -name 'Makefile*' -o -name Kbuild.platforms -o -name Platform \) -print0
} | tar --null -T - -cf - | tar -xf - -C "$payload/headers"
test -s "$payload/headers/Module.symvers"
test -s "$payload/modules/$release/kernel/drivers/gpu/drm/gma500/poulsback.ko"

#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Package an already qualified i686 kernel payload as Void packages its own kernels:
# one stable package name kept with --preserve, the stock /boot/vmlinuz-<release>
# layout, and the kernel-hooks trigger (dracut, grub, DKMS hooks in /etc/kernel.d).
# vkpurge removes old releases; the package runs no boot loader tool itself. Every release
# depends on the unversioned poulsback-initramfs, whose dracut module puts the driver into its
# initramfs.
#
# The single-quoted code is the INSTALL and REMOVE scripts', which expand it at install time.
# shellcheck disable=SC2016
set -eu
test "$#" -eq 8
release=$1
version=$2
boot=$3
modules=$4
headers=$5
output=$6
provides=$7
conflicts=$8
case "$release" in ""|*[!a-zA-Z0-9.-]*) exit 2 ;; esac
case "$version" in ""|*[!0-9._]*) exit 2 ;; esac
test -s "$boot/vmlinuz"
test -s "$modules/$release/kernel/drivers/gpu/drm/gma500/poulsback.ko"
test -s "$headers/Module.symvers"

recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
# The kernel's full licence text, which copyright-kernel names beside itself (not Debian).
gpl=$recipe/../../../LICENSES/GPL-2.0-only.txt
stage=$(mktemp -d "$(dirname "$output")/.void-kernel.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT HUP INT TERM
mkdir -p "$output"
output=$(realpath "$output")

image=$stage/image
mkdir -p "$image/boot" "$image/usr/lib/modules"
install -m 0644 "$boot/vmlinuz" "$image/boot/vmlinuz-$release"
install -m 0644 "$boot/config" "$image/boot/config-$release"
install -m 0644 "$boot/System.map" "$image/boot/System.map-$release"
cp -a "$modules/$release" "$image/usr/lib/modules/"
install -Dm644 "$recipe/../../files/copyright-kernel" \
    "$image/usr/share/licenses/linux-poulsback/copyright"
install -Dm644 "$gpl" "$image/usr/share/licenses/linux-poulsback/GPL-2"
# Like Void's own kernels, the package carries its module index (dracut needs it).
depmod -b "$image/usr" -F "$boot/System.map" "$release"
test -s "$image/usr/lib/modules/$release/modules.dep"
for hook in INSTALL REMOVE; do
    action=$(printf '%s' "$hook" | tr '[:upper:]' '[:lower:]')
    sed -e "s/@ACTION@/$action/g" -e "s/@RELEASE@/$release/g" "$recipe/kernel-hook.sh" \
        > "$image/$hook"
    chmod 0755 "$image/$hook"
done
# The shared minimum CPU check runs before the files are unpacked (INSTALL pre), as Debian's preinst;
# the files that an upgrade keeps get their owner corrected after it (INSTALL post).
{
    head -n 1 "$image/INSTALL"
    printf 'if [ "$1" = pre ]; then (\nset -- install\n'
    cat "$recipe/../../files/cpu-preinst.sh"
    printf ') || exit 1\nfi\nif [ "$1" = post ]; then\n'
    cat "$recipe/../../files/kept-files.sh"
    printf 'fi\n'
    tail -n +2 "$image/INSTALL"
} > "$image/INSTALL.new"
mv "$image/INSTALL.new" "$image/INSTALL"
chmod 0755 "$image/INSTALL"
# xbps shows INSTALL.msg after installation. Booting this kernel is the user's choice.
cat > "$image/INSTALL.msg" <<EOF
GRUB keeps booting Void's own kernel (it sorts first). To boot Poulsback, choose
Linux $release under "Advanced options", or set GRUB_DEFAULT yourself; nothing changes GRUB.
EOF

# One copy for every installed release; its post-install rebuilds the images of releases
# installed before it (xbps may configure it after the kernel), its post-remove those images
# again once it is removed.
early=$stage/initramfs
install -Dm755 "$recipe/../../files/initramfs/dracut-module-setup.sh" \
    "$early/usr/lib/dracut/modules.d/90poulsback/module-setup.sh"
sh "$recipe/../../files/notice/install.sh" "$early"
install -Dm644 "$recipe/../../files/copyright-poulsback" \
    "$early/usr/share/licenses/poulsback-initramfs/copyright"
sh "$recipe/../../files/cpu-power-control/install.sh" "$early"
{
    printf '#!/bin/sh\n[ "$1" = post ] || exit 0\n'
    cat "$recipe/../../files/initramfs/refresh.sh"
} > "$early/INSTALL"
{
    printf '#!/bin/sh\n[ "$1" = post ] || exit 0\n'
    cat "$recipe/../../files/initramfs/drop.sh"
} > "$early/REMOVE"
chmod 0755 "$early/INSTALL" "$early/REMOVE"

source=$stage/headers
mkdir -p "$source/usr/src" "$source/usr/lib/modules/$release"
cp -a "$headers" "$source/usr/src/kernel-headers-$release"
ln -s "../../../src/kernel-headers-$release" "$source/usr/lib/modules/$release/build"
install -Dm644 "$recipe/../../files/copyright-kernel" \
    "$source/usr/share/licenses/linux-poulsback-headers/copyright"
install -Dm644 "$gpl" "$source/usr/share/licenses/linux-poulsback-headers/GPL-2"

# Assigned first: a substitution inside an argument would hide shlibs.sh's failure.
header_requires=$(sh "$recipe/shlibs.sh" requires "$source")
header_depends=$(sh "$recipe/shlibs.sh" depends "$source")
cd "$output"
maintainer='Poulsback <repo@poulsback.in>'
xbps-create -A i686 -n "linux-poulsback-$version" -s "Poulsback Linux kernel for GMA500 netbooks" \
    --preserve -P "$provides" -C "$conflicts" -D "poulsback-initramfs>=0" -l GPL-2.0-only -m "$maintainer" \
    -H https://poulsback.in/ "$image"
xbps-create -A i686 -n "poulsback-initramfs-$version" \
    -s "Poulsback KMS driver in the initramfs, and its notices" \
    -F /etc/xdg/autostart/poulsback-notice.desktop \
    -D "kmod>=0" -l MIT -m "$maintainer" -H https://poulsback.in/ "$early"
xbps-create -A i686 -n "linux-poulsback-headers-$version" \
    -s "Poulsback Linux kernel headers" --preserve \
    --shlib-requires "$header_requires" \
    -D "$header_depends" \
    -l GPL-2.0-only -m "$maintainer" -H https://poulsback.in/ "$source"

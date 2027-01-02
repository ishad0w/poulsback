#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# APK candidate checks in a clean Alpine container (packaging/tests/package-check.py):
#   apk.sh prepare|install|lint   with the candidate at /candidate.
# The container becomes what setup-disk and setup-xorg-base make: extlinux boots the stock kernel and
# the world names Xorg. release-path.py boots a QEMU guest, with GRUB only: no test boots extlinux.
set -eu

# extlinux_lists KERNEL...: the menu has exactly these kernels (sorted), each with its initramfs and
# with one set of options, and the stock kernel is the default.
extlinux_lists() {
    menu=/boot/extlinux.conf
    test "$(sed -n 's/^  LINUX //p' "$menu" | sort | tr '\n' ' ')" = "$* "
    for kernel; do
        grep -qx "  INITRD initramfs-${kernel#vmlinuz-}" "$menu"
        test -s "/boot/$kernel"
        test -s "/boot/initramfs-${kernel#vmlinuz-}"
    done
    test "$(sed -n 's/^  APPEND //p' "$menu" | sort -u)" = "$options"
    test "$(grep -B 1 'MENU DEFAULT' "$menu" | head -n 1)" = "LABEL virt"
}

# grub_lists KERNEL...: the same for GRUB, whose first entry is the default.
grub_lists() {
    menu=/boot/grub/grub.cfg
    test "$(sed -n 's:^[[:space:]]*linux[[:space:]].*/\(vmlinuz[^ ]*\) .*:\1:p' "$menu" | tr '\n' ' ')" = "$* "
    for kernel; do
        grep -q "^[[:space:]]*initrd[[:space:]].*/initramfs-${kernel#vmlinuz-}\$" "$menu"
        test -s "/boot/$kernel"
        test -s "/boot/initramfs-${kernel#vmlinuz-}"
    done
    test "$(sed -n 's:^[[:space:]]*linux[[:space:]]*[^ ]* ::p' "$menu" | sort -u | wc -l)" -eq 1
}

# A container has no block device behind /, so grub-probe, which grub-mkconfig asks about the root
# file system, is replaced by a stand-in answering for an ext4 root on /dev/sda1.
stand_in_grub_probe() {
    cat > /usr/sbin/grub-probe <<'PROBE'
#!/bin/sh
for argument; do case "$argument" in --target=*) target=${argument#--target=} ;; esac; done
case "${target:-fs}" in
    device) echo /dev/sda1 ;;
    fs) echo ext2 ;;
    fs_uuid) echo 00000000-0000-4000-8000-000000000001 ;;
    partuuid) echo 00000000-01 ;;
    drive) echo '(hd0,msdos1)' ;;
    partmap) echo msdos ;;
    compatibility_hint) echo hd0,msdos1 ;;
esac
PROBE
}

root=UUID=00000000-0000-4000-8000-000000000001
options="root=$root modules=sd-mod,usb-storage,ext4 quiet rootfstype=ext4"
case "$1" in
    prepare)
        # Everything the install needs is downloaded here, in the retried step; the install
        # itself runs without the network.
        mkdir -p /var/cache/apk /etc/apk/repositories.d
        ln -sfn /var/cache/apk /etc/apk/cache
        cp /candidate/*.rsa.pub /etc/apk/keys/
        echo /candidate/alpine > /etc/apk/repositories.d/poulsback.list
        apk update
        # Before anything else brings their libraries: the headers' own programs must find them.
        apk add /candidate/alpine/*/linux-poulsback-headers-*.apk
        for tool in /usr/src/linux-headers-*/scripts/mod/modpost \
            /usr/src/linux-headers-*/tools/objtool/objtool; do
            test ! -f "$tool" || ldd "$tool" >/dev/null || echo "$tool"
        done > /var/tmp/broken-header-tools
        apk info | grep '^linux-poulsback-headers-' | xargs apk del
        apk add syslinux linux-virt linux-firmware-none xorg-server xf86-input-libinput
        # setup-disk's edits.
        sed -i -e "s:^root=.*:root=$root:" -e 's:^default=.*:default=virt:' \
            -e 's:^modules=.*:modules=sd-mod,usb-storage,ext4:' \
            -e 's:^default_kernel_opts=.*:default_kernel_opts="quiet rootfstype=ext4":' \
            /etc/update-extlinux.conf
        update-extlinux
        apk cache download --add-dependencies poulsback grub
        apk cache download --add-dependencies poulsback-xlibre
        ;;
    install)
        set -x
        test -z "$(cat /var/tmp/broken-header-tools)"
        stock=vmlinuz-virt
        extlinux_lists "$stock"
        apk add --no-network poulsback
        ours=vmlinuz-$(cat /usr/share/kernel/poulsback/kernel.release)
        test -z "$(apk info -e grub)"
        extlinux_lists "$ours" "$stock"
        # A stock kernel update rewrites the menu.
        apk fix --no-network linux-virt
        extlinux_lists "$ours" "$stock"

        # The world's xorg-server and xf86-input-libinput stay through the server switch.
        apk add --no-network poulsback-xlibre '!poulsback-xorg'
        test -f /usr/lib/xorg/modules/xlibre-25/input/libinput_drv.so
        apk add --no-network poulsback-xorg '!poulsback-xlibre'
        test -f /usr/lib/xorg/modules/input/libinput_drv.so

        # Both boot loaders.
        apk add --no-network --no-scripts grub
        stand_in_grub_probe
        apk fix --no-network linux-virt
        extlinux_lists "$ours" "$stock"
        grub_lists "$stock" "$ours"

        apk del --no-network poulsback poulsback-xorg poulsback-xlibre poulsback-mesa
        extlinux_lists "$stock"
        grub_lists "$stock"
        test -z "$(find /boot /lib/modules /usr/share/kernel -name '*poulsback*')"

        # Neither boot loader: the install names the files for the user's own entry. It also gives
        # a kernel that stays from an earlier release to root.
        apk del --no-network grub syslinux
        kept=/lib/modules/6.1.193-poulsback-0
        mkdir "$kept"
        touch "$kept/poulsback.ko"
        chown -R 1000:1000 "$kept"
        apk add --no-network poulsback > /tmp/install.log 2>&1
        cat /tmp/install.log
        grep -q "/boot/$ours\$" /tmp/install.log
        test -z "$(find /lib/modules -user 1000)"
        ;;
    lint)
        cp /candidate/*.rsa.pub /etc/apk/keys/
        apk verify /candidate/alpine/*/*.apk
        ;;
    *) exit 2 ;;
esac

# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# shellcheck shell=sh
# Rebuild the initramfs of each installed kernel that carries poulsback.ko while its image lacks
# it: the kernels installed before the hooks. Only the system's own generator rebuilds, and only
# its own image: initramfs-tools (update-initramfs), or dracut for an image dracut made. Other
# kernels and other generators' images stay as they are. A failed rebuild keeps the old image
# (the driver then binds later in the boot, as before) and warns.
for modules in /lib/modules/*/; do
    release=$(basename "$modules")
    modinfo -k "$release" poulsback >/dev/null 2>&1 || continue
    for image in "/boot/initrd.img-$release" "/boot/initramfs-$release.img"; do
        test -f "$image" || continue
        if command -v update-initramfs >/dev/null && command -v lsinitramfs >/dev/null; then
            lsinitramfs "$image" | grep -q '/poulsback\.ko' && continue
            update-initramfs -u -k "$release" ||
                echo "poulsback: could not rebuild $image; the driver loads later in the boot" >&2
        elif command -v dracut >/dev/null && lsinitrd "$image" 2>/dev/null | grep -q 'usr/lib/dracut/'; then
            lsinitrd "$image" | grep -q '/poulsback\.ko' && continue
            dracut --force "$image" "$release" ||
                echo "poulsback: could not rebuild $image; the driver loads later in the boot" >&2
        fi
    done
done

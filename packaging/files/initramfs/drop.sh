# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# shellcheck shell=sh
# Once the hook and the dracut module are gone (the package removed, not upgraded), rebuild the
# initramfs of each installed kernel that carries poulsback.ko and whose image holds our
# addition: the scope refresh.sh added it in. Only the system's own generator rebuilds, and only
# its own image. A dracut image counts by its poulsback module, not the .ko, which Void's own drm
# module copies as it does every KMS driver. A failed rebuild keeps the image and warns.
if [ ! -e /usr/share/initramfs-tools/hooks/poulsback ] &&
    [ ! -e /usr/lib/dracut/modules.d/90poulsback/module-setup.sh ]; then
    for modules in /lib/modules/*/; do
        release=$(basename "$modules")
        modinfo -k "$release" poulsback >/dev/null 2>&1 || continue
        for image in "/boot/initrd.img-$release" "/boot/initramfs-$release.img"; do
            test -f "$image" || continue
            if command -v update-initramfs >/dev/null && command -v lsinitramfs >/dev/null; then
                lsinitramfs "$image" | grep -q '/poulsback\.ko' || continue
                update-initramfs -u -k "$release" ||
                    echo "poulsback: could not rebuild $image; it still loads the driver early" >&2
            elif command -v dracut >/dev/null && lsinitrd "$image" 2>/dev/null | grep -q 'usr/lib/dracut/'; then
                lsinitrd -m "$image" | grep -qx poulsback || continue
                dracut --force "$image" "$release" ||
                    echo "poulsback: could not rebuild $image; it still loads the driver early" >&2
            fi
        done
    done
fi

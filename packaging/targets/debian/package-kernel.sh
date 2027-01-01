#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Assemble Debian kernel image and headers packages from the common kernel payload
# in the stock linux-image layout: /boot/vmlinuz-<release>, linux-base symlinks and
# the /etc/kernel/*.d hooks (initramfs-tools, zz-update-grub, DKMS) run as the
# stock maintainer scripts run them. The package calls no boot loader tool itself.
# Every release depends on the unversioned poulsback-initramfs, whose initramfs-tools hook and
# dracut module put the driver into its initramfs.
#
# The single-quoted code is the maintainer scripts', which expand it at install time.
# shellcheck disable=SC2016
set -eu
test "$#" -eq 6
release=$1
version=$2
payload=$3
out=$4
uapi=$5
arch=$6
case "$release" in ""|*[!a-zA-Z0-9.-]*) exit 2 ;; esac
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
files=$recipe/../../files
debpkg="python3 -I -B $recipe/../../tools/debpkg.py"
breaks=$(python3 -I -B "$recipe/../../tools/render-packages.py" deb-kernel-breaks)
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT HUP INT TERM
mkdir -p "$out"
# Modules live where the suite's own kernels put them: /lib/modules on Debian 12,
# /usr/lib/modules from Debian 13 on (DEP17). The build image is the target suite.
case "$(cut -d. -f1 /etc/debian_version)" in
    12) moddir=lib/modules ;;
    *) moddir=usr/lib/modules ;;
esac
# Only one model has run an amd64 kernel (docs/development/building.md#debian-12-amd64): its
# description says so.
note=
test "$arch" != amd64 || note='
 .
 This is the kernel for 64-bit systems. Only a Fujitsu STYLISTIC Q552 has
 run it. Support for GMA 3600 and GMA 3650 is experimental. Keep
 another kernel.'

# Write one stock-style maintainer script that ends in its /etc/kernel hook directory.
hook_script() {
    package=$1
    script=$2
    hooks=$3
    body=$4
    image_arg=' --arg=$image_path'
    test "$hooks" != header_postinst.d || image_arg=
    {
        printf '#!/bin/sh -e\n\nversion=%s\nimage_path=/boot/vmlinuz-$version\n\n' "$release"
        printf '%s\n' "$body"
        printf 'if [ -d /etc/kernel/%s ]; then\n' "$hooks"
        printf '    DEB_MAINT_PARAMS="$*" run-parts --report --exit-on-error --arg=$version%s /etc/kernel/%s\n' \
            "$image_arg" "$hooks"
        printf 'fi\n\nexit 0\n'
    } > "$stage/$package/DEBIAN/$script"
}

image=$stage/image
mkdir -p "$image/DEBIAN" "$image/$moddir"
install -Dm644 "$payload/boot/vmlinuz" "$image/boot/vmlinuz-$release"
install -Dm644 "$payload/boot/config" "$image/boot/config-$release"
install -Dm644 "$payload/boot/System.map" "$image/boot/System.map-$release"
cp -a "$payload/modules/$release" "$image/$moddir/"
cat > "$image/DEBIAN/control" <<CONTROL
Package: linux-image-$release
Version: $version
Architecture: $arch
Maintainer: Poulsback <repo@poulsback.in>
Section: kernel
Priority: optional
Depends: kmod, linux-base (>= 4.3~), initramfs-tools (>= 0.120+deb8u2) | linux-initramfs-tool, poulsback-initramfs
Suggests: grub-pc | extlinux
Provides: poulsback-kernel-uapi (= $uapi)
Breaks: $breaks
Homepage: https://poulsback.in/
Description: Linux $release for Intel GMA 500/600/3600/3650 netbooks
 Upstream Linux with the Poulsback GMA500 driver, installed in the stock
 Debian kernel layout. The boot loader and initramfs follow the system's
 /etc/kernel hooks.$note
CONTROL
# The kernel is built for Bonnell (MATOM) and refuses to boot without MOVBE: refuse the install
# instead, with the userspace packages' check.
hook_script image preinst preinst.d "$(cat "$files/cpu-preinst.sh")"'
[ "$1" = abort-upgrade ] && exit 0
if [ "$1" = install ]; then
    mkdir -p /lib/modules/$version
    touch /lib/modules/$version/.fresh-install
fi
'
hook_script image postinst postinst.d '[ "$1" = configure ] || exit 0
depmod $version
if [ -f /lib/modules/$version/.fresh-install ]; then
    change=install
else
    change=upgrade
fi
linux-update-symlinks $change $version $image_path
rm -f /lib/modules/$version/.fresh-install
'
hook_script image prerm prerm.d '[ "$1" = remove ] || exit 0
linux-check-removal $version
'
hook_script image postrm postrm.d 'rm -f /lib/modules/$version/.fresh-install
if [ "$1" != upgrade ] && command -v linux-update-symlinks >/dev/null; then
    linux-update-symlinks remove $version $image_path
fi
if [ "$1" = purge ]; then
    rm -f /lib/modules/$version/modules.*
    rmdir /lib/modules/$version 2>/dev/null || true
fi
'
$debpkg "$image" "$out" --copyright "$files/copyright-kernel" >/dev/null

# One copy for every installed release: a versioned path would be owned by each of them. Depends
# configures it before the kernel's postinst builds the image; its own postinst rebuilds the
# images of releases installed before it, and its postrm those images again once it is removed.
early=$stage/initramfs
install -Dm755 "$files/initramfs/initramfs-tools-hook" \
    "$early/usr/share/initramfs-tools/hooks/poulsback"
install -Dm755 "$files/initramfs/dracut-module-setup.sh" \
    "$early/usr/lib/dracut/modules.d/90poulsback/module-setup.sh"
sh "$files/notice/install.sh" "$early"
sh "$files/cpu-power-control/install.sh" "$early"
mkdir -p "$early/DEBIAN"
# An amd64 kernel on an i386 system finds this package, which counts as i386 there.
multi_arch=
test "${POULSBACK_MULTI_ARCH:-}" != yes || multi_arch='
Multi-Arch: foreign'
cat > "$early/DEBIAN/control" <<CONTROL
Package: poulsback-initramfs
Version: $version
Architecture: all$multi_arch
Maintainer: Poulsback <repo@poulsback.in>
Section: kernel
Priority: optional
Depends: kmod
Homepage: https://poulsback.in/
Description: Poulsback KMS driver in the initramfs, and its notices
 An initramfs-tools hook and a dracut module that add the Poulsback GMA500
 driver to the initramfs of each Poulsback kernel, so the display device
 exists before a display manager starts. Other kernels are left unchanged.
 .
 Its notices say at desktop login when a GMA 500, 600 or 3600/3650 runs
 without the Poulsback driver (a stock kernel), and why system sleep is
 unavailable after the driver refused it.
CONTROL
{
    printf '#!/bin/sh\nset -e\n[ "$1" = configure ] || exit 0\n'
    cat "$files/initramfs/refresh.sh"
} > "$early/DEBIAN/postinst"
{
    printf '#!/bin/sh\nset -e\ncase "$1" in remove | purge) ;; *) exit 0 ;; esac\n'
    cat "$files/initramfs/drop.sh"
} > "$early/DEBIAN/postrm"
chmod 0755 "$early/DEBIAN/postinst" "$early/DEBIAN/postrm"
$debpkg "$early" "$out" --copyright "$files/copyright-poulsback" >/dev/null

headers=$stage/headers
mkdir -p "$headers/DEBIAN" "$headers/usr/src" "$headers/$moddir/$release"
cp -a "$payload/headers" "$headers/usr/src/linux-headers-$release"
# Like Debian's headers packages: no VCS files, and only programs and scripts executable.
find "$headers/usr/src" -name .gitignore -delete
find "$headers/usr/src" -type f -perm -u+x | while IFS= read -r file; do
    magic=$(head -c 4 "$file" | od -An -c | tr -d ' ')
    case "$magic" in
        177ELF | '#!'*) ;;
        *) chmod a-x "$file" ;;
    esac
done
# Device-tree include links of other architectures point outside the header tree.
find "$headers/usr/src" -xtype l -delete
if test "$moddir" = lib/modules; then
    # /lib may be a link to usr/lib, so the link is absolute as in Debian 12's own headers.
    ln -s "/usr/src/linux-headers-$release" "$headers/$moddir/$release/build"
    mkdir -p "$headers/usr/share/lintian/overrides"
    printf '%s\n' "linux-headers-$release: absolute-symlink-in-top-level-folder *" \
        > "$headers/usr/share/lintian/overrides/linux-headers-$release"
else
    ln -s "../../../src/linux-headers-$release" "$headers/$moddir/$release/build"
fi
cat > "$headers/DEBIAN/control" <<CONTROL
Package: linux-headers-$release
Version: $version
Architecture: $arch
Maintainer: Poulsback <repo@poulsback.in>
Section: kernel
Priority: optional
Depends: \${shlibs:Depends}
Recommends: gcc, make, libc6-dev
Homepage: https://poulsback.in/
Description: Header files for Linux $release
 Kernel headers and host tools for building external modules (DKMS) against
 Poulsback Linux $release.$note
CONTROL
hook_script headers postinst header_postinst.d '[ "$1" = configure ] || exit 0
'
$debpkg "$headers" "$out" --copyright "$files/copyright-kernel" >/dev/null

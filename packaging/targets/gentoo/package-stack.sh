#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Assemble the Poulsback Portage overlay in the isolated Gentoo i686 SDK: a slotted
# kernel-install kernel and the graphics userspace, their distfiles under
# distfiles/<release-id>/ (binaries only), and a signed Manifest tree. Users build nothing.
set -eu
test "$#" -eq 7
release=$1
version=$2
kernel_version=$3
release_id=$4
payload=$5
output=$6
signing_home=$7
case "$release" in ""|*[!a-zA-Z0-9.-]*) exit 2 ;; esac
case "$version$kernel_version" in ""|*[!0-9.]*) exit 2 ;; esac
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
render="python3 -I -B $recipe/../../tools/render-packages.py"
stage=$(mktemp -d)
trap 'rm -rf -- "$stage"' EXIT HUP INT TERM
overlay=$output/overlay
distdir=$output/distfiles/$release_id
mkdir -p "$overlay/metadata" "$overlay/profiles" "$distdir" "$signing_home" \
    "$overlay/sys-kernel/poulsback-kernel-bin" "$overlay/x11-drivers/poulsback-bin"
printf '%s\n' poulsback > "$overlay/profiles/repo_name"
printf '%s\n' sys-kernel x11-drivers > "$overlay/profiles/categories"
printf '%s\n' 'masters = gentoo' 'thin-manifests = true' 'sign-manifests = false' \
    > "$overlay/metadata/layout.conf"

# Kernel distfile in the layout kernel-install expects.
kernel=$stage/kernel
src=$kernel/usr/src/linux-$release
mkdir -p "$kernel/lib/modules" "$kernel/usr/src"
cp -a "$payload/headers" "$src"
install -Dm644 "$payload/boot/vmlinuz" "$src/arch/x86/boot/bzImage"
install -m644 "$payload/boot/System.map" "$src/System.map"
cp -a "$payload/modules/$release" "$kernel/lib/modules/"
rm -f "$kernel/lib/modules/$release/build" "$kernel/lib/modules/$release/source"
# Like Gentoo's own binary kernels, the distfile carries its module index (dracut needs it).
depmod -b "$kernel" -F "$src/System.map" "$release"
test -s "$kernel/lib/modules/$release/modules.dep"
install -Dm644 "$recipe/../../files/copyright-kernel" \
    "$kernel/usr/share/licenses/poulsback-kernel-bin-$kernel_version/copyright"
# The kernel's full licence text, which copyright-kernel names beside itself.
install -Dm644 "$recipe/../../../LICENSES/GPL-2.0-only.txt" \
    "$kernel/usr/share/licenses/poulsback-kernel-bin-$kernel_version/GPL-2"
tar --sort=name --owner=0 --group=0 --numeric-owner -C "$kernel" -cJf \
    "$distdir/poulsback-kernel-bin-$kernel_version.tar.xz" lib usr

# Graphics distfile: the shared payload in rootfs/, one DDX tree per server USE flag.
graphics=$stage/graphics
driver=$(realpath "$recipe/../../..")
stage_files() {
    python3 -I -B "$recipe/../../tools/render-packages.py" stage "$1" --root "$graphics/$2" \
        --libdir usr/lib --graphics "$payload/graphics" --driver "$driver"
}
stage_files poulsback-mesa rootfs
stage_files poulsback-vaapi rootfs
sh "$recipe/../../files/env/install.sh" "$graphics/rootfs" gentoo
stage_files poulsback-ddx-xorg ddx-xorg
stage_files poulsback-ddx-xlibre ddx-xlibre
# The dracut module (installkernel's default initramfs generator) for every Poulsback kernel.
install -Dm755 "$recipe/../../files/initramfs/dracut-module-setup.sh" \
    "$graphics/rootfs/usr/lib/dracut/modules.d/90poulsback/module-setup.sh"
sh "$recipe/../../files/notice/install.sh" "$graphics/rootfs"
sh "$recipe/../../files/cpu-power-control/install.sh" "$graphics/rootfs"
install -Dm644 "$recipe/../../files/copyright-poulsback" \
    "$graphics/rootfs/usr/share/licenses/poulsback-bin-$version/copyright"
install -m755 "$payload/graphics/ddx/poulsback_drv.so" "$graphics/ddx-xorg/"
install -m755 "$payload/graphics/ddx-xlibre/poulsback_drv.so" "$graphics/ddx-xlibre/"
tar --sort=name --owner=0 --group=0 --numeric-owner -C "$stage/graphics" -cJf \
    "$distdir/poulsback-bin-$version.tar.xz" .

$render render-ebuild --template "$recipe/poulsback-kernel-bin.ebuild.in" \
    --output "$overlay/sys-kernel/poulsback-kernel-bin/poulsback-kernel-bin-$kernel_version.ebuild" \
    --kernel-release "$release" --kernel-version "$kernel_version" --release-id "$release_id"
$render render-ebuild --template "$recipe/poulsback-bin.ebuild.in" \
    --output "$overlay/x11-drivers/poulsback-bin/poulsback-bin-$version.ebuild" \
    --kernel-release "$release" --kernel-version "$kernel_version" --release-id "$release_id"

# Opt-in replacement applications (release.lock apps): the system package's own name at its
# upstream version with a _p<release> suffix, so the newer version replaces it for every
# dependent. The overlay masks them; a user opts in with package.unmask, and taking the
# unmask away again makes Portage return to the distribution's build.
for built in "$payload"/apps/*; do
    test -d "$built/root" || continue
    app=$(basename "$built")
    eval "$($render gentoo-app "poulsback-$app" --version "$(cat "$built/version")" --stack-version "$version" \
        --release-id "$release_id")"
    mkdir -p "$overlay/$PB_APP_ATOM"
    printf '%s\n' "${PB_APP_ATOM%%/*}" >> "$overlay/profiles/categories"
    printf '=%s/%s\n' "${PB_APP_ATOM%/*}" "$PB_APP_P" >> "$overlay/profiles/package.mask"
    tar --sort=name --owner=0 --group=0 --numeric-owner -C "$built/root" -cJf \
        "$distdir/$PB_APP_P-poulsback.tar.xz" .
    $render render-app-ebuild "poulsback-$app" --template "$recipe/app-bin.ebuild.in" \
        --output "$overlay/$PB_APP_ATOM/$PB_APP_P.ebuild" --version "$(cat "$built/version")" --stack-version "$version" \
        --release-id "$release_id" --rdepend "$(cat "$built/rdepend")"
done

chmod 700 "$signing_home"
gpg --homedir "$signing_home" --batch --passphrase '' \
    --quick-gen-key 'Poulsback local test <repo@poulsback.in>' ed25519 sign 7d
gpg --homedir "$signing_home" --batch --export > "$output/test-signing-key.gpg"
gpg --homedir "$signing_home" --batch --export-secret-keys > "$signing_home/secret.gpg"
for ebuild in "$overlay"/*/*/*.ebuild; do
    # The SDK container has no namespaces to sandbox into, and the overlay is the caller's.
    FEATURES="-sandbox -usersandbox -userpriv -ipc-sandbox -network-sandbox -pid-sandbox" \
        DISTDIR=$distdir ebuild "$ebuild" manifest >/dev/null
done
# Portage reads DIST entries only from a package's plain Manifest: compress nothing.
gemato create --profile ebuild --compress-watermark 1000000000 --sign \
    --openpgp-key "$signing_home/secret.gpg" --timestamp "$overlay"

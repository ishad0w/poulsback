#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Run in the pinned x86 Alpine SDK. Inputs are staged by the build.
set -eu
test "$#" -eq 3
release=$1
version=$2
output=$3
case "$release" in ""|*[!a-zA-Z0-9.-]*) exit 2 ;; esac
case "$version" in ""|*[!0-9.]*) exit 2 ;; esac
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
test -d "$output/payload"
install -m644 "$recipe/../../files/copyright-kernel" "$recipe/../../files/copyright-poulsback" \
    "$output/payload/"
# The kernel's full licence text, which copyright-kernel names beside itself.
install -m644 "$recipe/../../../LICENSES/GPL-2.0-only.txt" "$output/payload/GPL-2"
install -m644 "$recipe/../../files/initramfs/modules-load.conf" "$output/payload/"
sh "$recipe/../../files/notice/install.sh" "$output/payload/notice"
sh "$recipe/../../files/cpu-power-control/install.sh" "$output/payload/notice"
sh "$recipe/../../files/env/install.sh" "$output/payload/env" alpine
# The DDX packages' declared files (10-poulsback.conf), as on the other targets.
for package in poulsback-ddx-xorg poulsback-ddx-xlibre; do
    python3 -I -B "$recipe/../../tools/render-packages.py" stage "$package" \
        --root "$output/payload/files/$package" --libdir usr/lib \
        --graphics "$output/payload/graphics" --driver "$(realpath "$recipe/../../..")"
done
cd "$output"
# !tracedeps: the hand-listed depends must name every package the payload's libraries link.
python3 -I -B "$recipe/../../tools/render-packages.py" check-apk-depends --payload "$output/payload"
python3 -I -B "$recipe/../../tools/render-packages.py" render-apkbuild \
    --template "$recipe/APKBUILD.in" \
    --output "$output/APKBUILD" \
    --version "$version" \
    --kernel-release "$release"
kernel=linux-poulsback-$release
# The shared minimum CPU check. apk prints its failure and installs the package all the same.
{
    printf '#!/bin/sh\nset -- install\n'
    cat "$recipe/../../files/cpu-preinst.sh"
} > "$kernel.pre-install"
cp "$kernel.pre-install" "$kernel.pre-upgrade"
# No hook installs the kernel: the triggers of Alpine's kmod, mkinitfs, syslinux and grub run depmod,
# build the initramfs and rewrite the boot menu, on removal too, as for Alpine's own kernels.
cat > "$kernel.post-install" <<SCRIPT
#!/bin/sh
if ! command -v update-extlinux > /dev/null && ! command -v update-grub > /dev/null; then
    cat <<MESSAGE
Neither extlinux nor GRUB is installed, so no boot menu was changed. In your boot loader,
copy the entry of the Alpine kernel with its options and name these files in it:
  /boot/vmlinuz-$release
  /boot/initramfs-$release
MESSAGE
fi
SCRIPT
cat "$recipe/../../files/kept-files.sh" >> "$kernel.post-install"
cp "$kernel.post-install" "$kernel.post-upgrade"
chmod 0755 "$kernel".post-*
abuild -F -d

# Opt-in replacement applications (release.lock apps), never pulled by a metapackage: each
# provides the system package's name at the built upstream version, so `apk add` swaps the
# system package out and `apk del` brings it back for a world that names it. The so: depends
# were read from the payload's NEEDED entries; shell completions and translations stay with
# the system's own subpackages.
for built in "$output"/payload/apps/*; do
    test -d "$built/root" || continue
    app=$(basename "$built")
    mkdir "$output/../app-$app"
    cd "$output/../app-$app"
    drop=$(python3 -I -B -c 'import json, sys; print(" ".join(json.load(open(sys.argv[1]))["packages"][sys.argv[2]]["apk_drop"]))' \
        "$recipe/../../packages.json" "poulsback-$app")
    license=$(python3 -I -B -c 'import json, sys; print(json.load(open(sys.argv[1]))["packages"][sys.argv[2]]["license"])' \
        "$recipe/../../packages.json" "poulsback-$app")
    cat > APKBUILD <<APKBUILD
maintainer="Poulsback <repo@poulsback.in>"
pkgname=poulsback-$app
pkgver=$version
pkgrel=0
pkgdesc="$app built for GMA 500/600 (opt-in)"
url="https://poulsback.in/"
arch="x86"
license="$license"
depends="$(cat "$built/depends")"
provides="$app=$(cat "$built/system-version")"
replaces="$app"
options="!check !tracedeps !strip"
build() { :; }
package() {
    mkdir -p "\$pkgdir"
    cp -a "$built/root/." "\$pkgdir/"
    for path in $drop; do rm -rf "\$pkgdir/\$path"; done
}
APKBUILD
    abuild -F -d
done

# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# Gentoo i686 build images (packaging/images/images.py; roles in images.json). The package sets are those of
# the lock's images as of 2026-12-13 (stage3 20261124 plus the atoms-*.txt lists), emerged with their recorded
# versions and USE from the Gentoo repository at d198a7671c42 (2026-11-25), which stays in every image.
# Expected build times on a 4 vCPU runner: base 0.3 h, sdk 1 h, glamor 0.5 h, packaging 0.1 h, apps 2.5 h.
# Builds use every CPU of the build machine (MAKEOPTS and emerge --jobs at build time, not in make.conf), so
# the machine changes the build time, not the image's tag.
# The nearest stage3 with a published image; atoms-base.txt returns its ten newer packages to the record.
# The gentoo-20261125 snapshot (the snapshot tarball itself is gone from distfiles.gentoo.org): data only, so
# it comes in the build machine's platform.
FROM --platform=$BUILDPLATFORM docker.io/gentoo/portage:20261126@sha256:4636be9c75b134050bebe47c86c6fb7f20ead2e91c4433bace049d29591071a0 AS portage
FROM docker.io/gentoo/stage3:i686-openrc-20261207@sha256:dece8da88e92cd1c40bf298bbb75961db83225edc79702420c770efb2d1006ae AS base
COPY --from=portage /var/db/repos/gentoo /var/db/repos/gentoo
COPY package.use/poulsback-sdk /etc/portage/package.use/
# Distfiles and the binary packages emerge --buildpkg writes stay in cache mounts, outside the image.
RUN --mount=type=bind,source=atoms-base.txt,target=/tmp/pb/atoms \
    --mount=type=cache,id=gentoo-i686-distfiles,target=/var/cache/distfiles,uid=250,gid=250,mode=0775,sharing=locked \
    --mount=type=cache,id=gentoo-i686-binpkgs,target=/var/cache/binpkgs,uid=250,gid=250,mode=0775,sharing=locked \
    test "$(cut -d' ' -f1 /var/db/repos/gentoo/metadata/timestamp.commit)" = d198a7671c4290e9122b34d43984bc3109ee271d \
    && gemato verify --no-refresh-keys -K /usr/share/openpgp-keys/gentoo-release.asc /var/db/repos/gentoo \
    && printf '%s\n' 'VIDEO_CARDS=""' 'INPUT_DEVICES=""' 'PYTHON_TARGETS="python3_13 python3_14"' \
      'EMERGE_DEFAULT_OPTS="--binpkg-respect-use=y"' \
      >> /etc/portage/make.conf \
    && FEATURES="-ipc-sandbox -network-sandbox -pid-sandbox -news" MAKEOPTS="-j$(nproc) -l$(nproc)" emerge --oneshot --buildpkg --usepkg \
      --jobs=$(($(nproc) / 8 + 1)) --load-average=$(nproc) --quiet-build=y --color=n --nospinner $(grep '^=' /tmp/pb/atoms) \
    && rm -rf /var/tmp/portage/*

# The packaging SDK (graphics_image): X server (minimal), libva, libglvnd, the distribution kernel, dracut, grub.
FROM base AS sdk
RUN --mount=type=bind,source=atoms-sdk.txt,target=/tmp/pb/atoms \
    --mount=type=cache,id=gentoo-i686-distfiles,target=/var/cache/distfiles,uid=250,gid=250,mode=0775,sharing=locked \
    --mount=type=cache,id=gentoo-i686-binpkgs,target=/var/cache/binpkgs,uid=250,gid=250,mode=0775,sharing=locked \
    FEATURES="-ipc-sandbox -network-sandbox -pid-sandbox -news" MAKEOPTS="-j$(nproc) -l$(nproc)" emerge --oneshot --buildpkg --usepkg \
      --jobs=$(($(nproc) / 8 + 1)) --load-average=$(nproc) --quiet-build=y --color=n --nospinner $(grep '^=' /tmp/pb/atoms) \
    && rm -rf /var/tmp/portage/*

# The SDK with glamor: Mesa without LLVM and xorg-server with udev.
FROM sdk AS glamor
COPY package.use/zz-pb-glamor /etc/portage/package.use/
RUN --mount=type=bind,source=atoms-glamor.txt,target=/tmp/pb/atoms \
    --mount=type=cache,id=gentoo-i686-distfiles,target=/var/cache/distfiles,uid=250,gid=250,mode=0775,sharing=locked \
    --mount=type=cache,id=gentoo-i686-binpkgs,target=/var/cache/binpkgs,uid=250,gid=250,mode=0775,sharing=locked \
    FEATURES="-ipc-sandbox -network-sandbox -pid-sandbox -news" MAKEOPTS="-j$(nproc) -l$(nproc)" emerge --oneshot --buildpkg --usepkg \
      --jobs=$(($(nproc) / 8 + 1)) --load-average=$(nproc) --quiet-build=y --color=n --nospinner $(grep '^=' /tmp/pb/atoms) \
    && rm -rf /var/tmp/portage/*

# The kernel and packaging image (image): glamor plus pkgcheck for the overlay lint (gemato is in the stage3).
# pkgcheck only adds Python packages and tree-sitter; no installed package changes.
FROM glamor AS packaging
RUN --mount=type=cache,id=gentoo-i686-distfiles,target=/var/cache/distfiles,uid=250,gid=250,mode=0775,sharing=locked \
    --mount=type=cache,id=gentoo-i686-binpkgs,target=/var/cache/binpkgs,uid=250,gid=250,mode=0775,sharing=locked \
    FEATURES="-ipc-sandbox -network-sandbox -pid-sandbox -news" MAKEOPTS="-j$(nproc) -l$(nproc)" emerge --oneshot --buildpkg --usepkg \
      --jobs=$(($(nproc) / 8 + 1)) --load-average=$(nproc) --quiet-build=y --color=n --nospinner =dev-util/pkgcheck-0.10.50 \
    && rm -rf /var/tmp/portage/*

# mpv 0.41 and xfwm4 4.20 build dependencies (apps_image), with the USE autounmask wrote for the recorded image.
FROM glamor AS apps
COPY package.use/zz-pb-apps /etc/portage/package.use/
RUN --mount=type=bind,source=atoms-apps.txt,target=/tmp/pb/atoms \
    --mount=type=bind,source=package.use/apps-autounmask,target=/tmp/pb/autounmask \
    --mount=type=cache,id=gentoo-i686-distfiles,target=/var/cache/distfiles,uid=250,gid=250,mode=0775,sharing=locked \
    --mount=type=cache,id=gentoo-i686-binpkgs,target=/var/cache/binpkgs,uid=250,gid=250,mode=0775,sharing=locked \
    sed '/^# SPDX-/d' /tmp/pb/autounmask >> /etc/portage/package.use/zz-pb-glamor \
    && FEATURES="-ipc-sandbox -network-sandbox -pid-sandbox -news" MAKEOPTS="-j$(nproc) -l$(nproc)" emerge --oneshot --buildpkg --usepkg \
      --jobs=$(($(nproc) / 8 + 1)) --load-average=$(nproc) --quiet-build=y --color=n --nospinner $(grep '^=' /tmp/pb/atoms) \
    && rm -rf /var/tmp/portage/*

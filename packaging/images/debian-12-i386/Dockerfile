# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# Debian 12 i386 build images (packaging/images/images.py; roles in images.json). The package sets are
# those of the lock's images as of 2026-12-13; apt reads the Debian archive as it was then. (Those
# images kept a few older security versions from a hand-made layer: libc6, linux-libc-dev, patch.)
FROM docker.io/i386/debian:bookworm-20261020-slim@sha256:69043d745eeca86e9b69b0d44a1736cc5a7ea99ae2b8016cf5843908531cc447 AS common
ARG SNAPSHOT=20261212T233000Z
ENV DEBIAN_FRONTEND=noninteractive
RUN printf '%s\n' \
      "Types: deb" "URIs: http://snapshot.debian.org/archive/debian/${SNAPSHOT}" \
      "Suites: bookworm bookworm-updates" "Components: main" \
      "Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg" "" \
      "Types: deb" "URIs: http://snapshot.debian.org/archive/debian-security/${SNAPSHOT}" \
      "Suites: bookworm-security" "Components: main" \
      "Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg" \
      > /etc/apt/sources.list.d/debian.sources \
    && echo 'Acquire::Check-Valid-Until "false"; Acquire::Retries "5";' \
      > /etc/apt/apt.conf.d/50snapshot \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
      libgl1 libglu1-mesa libegl1 libgles2 libx11-6 libxext6 libxrender1 libxmuu1 xvfb xfonts-base python3 \
      linux-headers-6.1.0-54-686-pae pkg-config \
      apt-utils bc bison build-essential cpio debhelper dpkg-dev dwarves fakeroot flex kmod libelf-dev \
      libglvnd-dev libssl-dev libva-dev openssl quilt python3-packaging rsync xserver-xorg-dev \
      initramfs-tools mesa-utils xauth xserver-xorg-core \
      libexpat1-dev libunwind-dev libudev-dev libzstd-dev libx11-xcb-dev libxext-dev libxrandr-dev \
      libxxf86vm-dev libxshmfence-dev libxcb-dri3-dev libxcb-glx0-dev libxcb-present-dev libxcb-randr0-dev \
      libxcb-shm0-dev libxcb-sync-dev libxcb-xfixes0-dev libwayland-egl-backend-dev ninja-build python3-mako \
      python3-yaml \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work

# The kernel and packaging image: the pinned zstd the kernel packages are compressed with, and
# ccache for packaging/build.py --ccache (its compiler links stay off the PATH otherwise).
FROM common AS kernel
RUN apt-get update \
    && apt-get install -y --no-install-recommends zstd=1.5.4+dfsg2-5+deb12u1 ccache \
    && rm -rf /var/lib/apt/lists/*

# XLibre's build dependencies stay out of the DDX build, which reads pkg-config xorg-server.
FROM common AS xlibre
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
      meson ninja-build libinput-dev libepoxy-dev libgbm-dev libdbus-1-dev libsystemd-dev \
      libbsd-dev nettle-dev libxt-dev libxaw7-dev libxmu-dev libxmuu-dev libxpm-dev \
      libxres-dev libxtst-dev libxv-dev libxinerama-dev libxfixes-dev libxrender-dev \
      libxi-dev libx11-xcb-dev libxcb-util-dev libxcb-image0-dev libxcb-icccm4-dev \
      libxcb-keysyms1-dev libxcb-render-util0-dev libxcb-shape0-dev libxcb-xkb-dev \
      libxcb-glx0-dev libxcb-randr0-dev libxcb-xv0-dev libxcb-shm0-dev \
      autoconf automake libtool xutils-dev xfonts-utils xkb-data x11-xkb-utils xserver-xorg-core \
    && rm -rf /var/lib/apt/lists/*

# Patched xfwm4 (release.lock apps).
FROM kernel AS apps
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
      build-essential pkg-config intltool gettext libxfce4ui-2-dev libxfce4util-dev libxfconf-0-dev \
      libwnck-3-dev libgtk-3-dev libstartup-notification0-dev libxpresent-dev libxcomposite-dev \
      libxdamage-dev libxfixes-dev libxrandr-dev libxrender-dev libxres-dev libxinerama-dev libxi-dev \
      libepoxy-dev libglib2.0-dev-bin \
    && rm -rf /var/lib/apt/lists/*

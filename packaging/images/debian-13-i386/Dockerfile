# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# Debian 13 i386 build images (packaging/images/images.py; roles in images.json). The package sets are
# those of the lock's images as of 2026-12-13; apt reads the Debian archive as it was then.
FROM docker.io/i386/debian:trixie-20261123@sha256:ac0ef3f4a9a01cd2d236e4b657323c0cf9a7bdafc2f8fd62e3eb302c82405fbc AS common
ARG SNAPSHOT=20261213T040000Z
ENV DEBIAN_FRONTEND=noninteractive
RUN printf '%s\n' \
      "Types: deb" "URIs: http://snapshot.debian.org/archive/debian/${SNAPSHOT}" \
      "Suites: trixie trixie-updates" "Components: main" \
      "Signed-By: /usr/share/keyrings/debian-archive-keyring.pgp" "" \
      "Types: deb" "URIs: http://snapshot.debian.org/archive/debian-security/${SNAPSHOT}" \
      "Suites: trixie-security" "Components: main" \
      "Signed-By: /usr/share/keyrings/debian-archive-keyring.pgp" \
      > /etc/apt/sources.list.d/debian.sources \
    && echo 'Acquire::Check-Valid-Until "false"; Acquire::Retries "5";' \
      > /etc/apt/apt.conf.d/50snapshot \
    && apt-get update \
    && apt-get install -y --no-install-recommends \
      apt-utils bison build-essential ca-certificates dpkg-dev flex gettext libdrm-dev libexpat1-dev \
      libpixman-1-dev libunwind-dev libva-dev libwayland-dev libx11-dev libx11-xcb-dev libxcb-dri2-0-dev \
      libxcb-dri3-dev libxcb-glx0-dev libxcb-present-dev libxcb-randr0-dev libxcb-shm0-dev libxcb-sync-dev \
      libxcb-xfixes0-dev libxext-dev libxfixes-dev libxrandr-dev libxshmfence-dev libxxf86vm-dev libzstd-dev \
      meson ninja-build patch pkg-config python3-mako python3-packaging wayland-protocols xserver-xorg-dev \
      zlib1g-dev python3-yaml libwayland-egl-backend-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work

# Mesa and the DDX against libglvnd.
FROM common AS graphics
RUN apt-get update \
    && apt-get install -y --no-install-recommends libglvnd-dev \
    && rm -rf /var/lib/apt/lists/*

# XLibre's build dependencies stay out of the DDX build, which reads pkg-config xorg-server.
FROM graphics AS xlibre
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

# mpv and the patched xfwm4 (release.lock apps).
FROM common AS apps
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
      libavcodec-dev libavdevice-dev libavfilter-dev libavformat-dev libavutil-dev libswresample-dev \
      libswscale-dev libplacebo-dev libass-dev liblua5.2-dev libegl-dev libgl-dev libgbm-dev libxinerama-dev \
      libxss-dev libxpresent-dev libxkbcommon-dev libasound2-dev libpulse-dev libpipewire-0.3-dev \
      libjpeg-dev liblcms2-dev libarchive-dev libuchardet-dev libzimg-dev libdisplay-info-dev \
      libxfce4ui-2-dev libxfce4util-dev libxfconf-0-dev libwnck-3-dev libgtk-3-dev libstartup-notification0-dev \
      libxcomposite-dev libxdamage-dev libxres-dev libxi-dev libepoxy-dev libglib2.0-dev-bin \
    && rm -rf /var/lib/apt/lists/*

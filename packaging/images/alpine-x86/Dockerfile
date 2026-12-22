# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# Alpine 3.25 x86 build images (packaging/images/images.py; roles in images.json). The package sets are
# those of the lock's images as of 2026-12-13; Alpine keeps no archive snapshots, so versions follow v3.25.
FROM docker.io/i386/alpine:3.25.0@sha256:c3fb4b93d2072fe6f8eb3a0d51c19c13ae4a628cfbc808e7a7c175fb4b709199 AS common
RUN printf '%s\n' https://cdn.alpinelinux.org/v3.25/main https://cdn.alpinelinux.org/v3.25/community \
      > /etc/apk/repositories \
    && apk update --no-progress \
    && apk add --no-progress \
      build-base abuild linux-headers meson ninja python3 py3-mako py3-packaging py3-yaml \
      libdrm-dev libva-dev xorg-server-dev pixman-dev libx11-dev libxcb-dev libxext-dev libxxf86vm-dev \
      libxfixes-dev libxrandr-dev libxshmfence-dev wayland-dev wayland-protocols expat-dev \
      libunwind-dev zlib-dev zstd-dev flex bison gettext-dev \
      openssl-dev elfutils-dev bc perl \
      libxkbfile-dev xkbcomp libbsd-dev eudev-dev libepoxy-dev libxfont2-dev libxcvt-dev \
      libtirpc-dev mesa-dev libpciaccess-dev libxdmcp-dev libxau-dev xtrans font-util-dev nettle-dev \
      xkeyboard-config libinput-dev
WORKDIR /work

# mpv and the patched xfwm4 (release.lock apps).
# The index stays (/var/cache/apk; no package files are cached): app-depends.sh asks it offline for the
# system version each replacement application provides.
FROM common AS apps
RUN apk update --no-progress \
    && apk add --no-progress \
      ffmpeg-dev libplacebo-dev libass-dev luajit-dev libxinerama-dev libxscrnsaver-dev \
      libxpresent-dev libxkbcommon-dev alsa-lib-dev pulseaudio-dev pipewire-dev libjpeg-turbo-dev lcms2-dev \
      libarchive-dev uchardet-dev zimg-dev libdisplay-info-dev \
      libxfce4ui-dev libxfce4util-dev xfconf-dev libwnck3-dev gtk+3.0-dev startup-notification-dev \
      libxcomposite-dev libxdamage-dev libxres-dev libxi-dev libepoxy-dev glib-dev

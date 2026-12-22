# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# Void Linux i686 (glibc) build images (packaging/images/images.py; roles in images.json). The package
# sets are those of the lock's images as of 2026-12-13. Void is rolling: xbps installs the mirror's
# current versions, so names are fixed here and versions are recorded beside every build.
FROM ghcr.io/void-linux/void-glibc:20261201R1@sha256:29553a65c00385e351b6cf4991a59f5197294f5729b87395ac122614626828b0 AS common
# The recorded base was the full i686 rootfs (base-container-full) without the container image's
# noextract rules, so man pages, udev rules and kernel module configs are installed as they were.
RUN rm -f /etc/xbps.d/noextract*.conf \
    && xbps-install -Syu xbps && xbps-install -yu \
    && xbps-install -y base-container-full \
      python3-setuptools meson ninja python3-MarkupSafe python3-Mako python3-parsing python3-packaging \
      python3-yaml libXau libXdmcp libxcb libX11 libglvnd libXext libXxf86vm libpciaccess libdrm libxml2 \
      libz3 libllvm22 libsensors libxshmfence mesa-libgallium libgbm wayland mesa libgbm-devel mesa-libclc \
      SPIRV-LLVM-Translator22 clang22-headers libclang-cpp22 mesa-opencl xorgproto libglvnd-devel \
      MesaLib-devel libICE libSM libXt libXmu libXpm libXaw libuuid-devel xtrans libICE-devel libSM-devel \
      libXt-devel libXmu-devel libXpm-devel libXaw-devel bzip2-devel libpng libpng-devel brotli \
      brotli-devel freetype freetype-devel libfontenc libfontenc-devel libXfont2 libXfont2-devel libXrender \
      libXrender-devel libXres libXres-devel libXi libXi-devel libXtst libXtst-devel libXv libXv-devel \
      libXxf86dga libXxf86dga-devel libdmx libdmx-devel libepoxy libepoxy-devel openssl-devel \
      libblkid-devel fuse fuse-devel e2fsprogs-devel libdb-cxx db-devel libsasl-devel libltdl libltdl-devel \
      libldap-devel mit-krb5-devel libgssglue libgssglue-devel libtirpc libtirpc-devel libxkbfile \
      libxkbfile-devel libxkbui libxkbui-devel xcb-util xcb-util-devel xcb-util-image xcb-util-image-devel \
      xcb-util-keysyms xcb-util-keysyms-devel xcb-util-renderutil xcb-util-renderutil-devel xcb-util-wm \
      xcb-util-wm-devel xkbcomp gmp-devel nettle nettle-devel libxcvt libxcvt-devel font-alias fontconfig \
      mkfontscale font-util xorg-server-devel pixman pixman-devel libXfixes libva libva-devel \
      eudev-libudev-devel libpciaccess-devel libdrm-devel libX11-devel libXdmcp-devel libXau-devel \
      libxcb-devel libXext-devel libXxf86vm-devel libXfixes-devel libXrandr libXrandr-devel \
      libxshmfence-devel libffi-devel wayland-devel wayland-protocols expat-devel libunwind libunwind-devel \
      zlib-devel libzstd-devel \
      autoconf automake base-devel bc binutils binutils-doc binutils-libs bison c-ares ed flex gcc gettext \
      git glibc-devel groff jansson json-c kernel-libc-headers libatomic libatomic-devel libcurl \
      libdebuginfod libev libfl-devel libgcc-devel libidn2 libpsl libssh2 libstdc++-devel libtool \
      libunistring linux6.1 linux6.1-headers linux7.3 linux7.3-headers m4 make nghttp2 nghttp3 ngtcp2 \
      pahole patch perl perl-Authen-SASL perl-Convert-BinHex perl-Crypt-URandom perl-Digest-HMAC \
      perl-IO-Socket-SSL perl-IO-stringy perl-MailTools perl-MIME-Base32 perl-MIME-tools perl-Net-SMTP-SSL \
      perl-Net-SSLeay perl-TimeDate perl-URI pkg-config public-suffix texinfo unzip xz \
    && rm -rf /var/cache/xbps/*
WORKDIR /work

# The kernel, graphics, XLibre and packaging image.
FROM common AS kernel
RUN xbps-install -Sy libinput-devel && rm -rf /var/cache/xbps/*

# mpv and the patched xfwm4 (release.lock apps); libinput-devel stays out as in the recorded image.
# gi-docgen came with glib-devel on 2026-12-13; later glib-devel revisions no longer pull it in.
FROM common AS apps
RUN xbps-install -Sy gi-docgen \
      ffmpeg6-devel libplacebo-devel libass-devel LuaJIT-devel libXinerama-devel libXScrnSaver-devel \
      libXpresent-devel libxkbcommon-devel alsa-lib-devel pulseaudio-devel pipewire-devel \
      libjpeg-turbo-devel lcms2-devel libarchive-devel uchardet-devel zimg-devel libdisplay-info-devel \
      libxfce4ui-devel libxfce4util-devel xfconf-devel libwnck-devel gtk+3-devel startup-notification-devel \
      libXcomposite-devel libXdamage-devel libXres-devel libXi-devel libepoxy-devel glib-devel \
    && rm -rf /var/cache/xbps/*

# labwc: its own image, since wlroots and its dependencies would change what meson autodetects in the
# other apps' builds.
FROM apps AS labwc
RUN xbps-install -Sy \
      wlroots0.20-devel cairo-devel pango-devel librsvg-devel libsfdo-devel libxml2-devel glib-devel \
      libpng-devel scdoc gettext pkg-config wayland-devel meson ninja xorg-server-xwayland grim \
      libXrandr-devel libX11-devel dejavu-fonts-ttf \
    && rm -rf /var/cache/xbps/*

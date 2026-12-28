#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# Build the i386 image that `make check` and `make check-series` run in on GitHub
# (.github/workflows/check.yml, kernel-series.yml): Debian 12 bookworm, with the packages they need,
# from the Debian archive as it was on 2026-11-28. The numbers of
# src/gallium/mesa/poulsback/tests/draw-price.txt hold for its GCC: count them anew with another one.
#   tools/ci/check-image.sh [TAG]   (default poulsback-check)
# Docker's default seccomp profile refuses socket() to i386 programs on some hosts, GitHub's runners
# among them, and `docker build` cannot lift it: the packages are installed in a container without
# that profile, which is then committed.
set -eu
tag=${1:-poulsback-check}
base=docker.io/i386/debian:bookworm-20261104@sha256:25a29406cd6945ae7cfc59f1f466c18a3b29a988c8e235c84360ba16161e60ed
name=poulsback-check-image-$$
trap 'docker rm --force "$name" >/dev/null 2>&1 || :' EXIT INT TERM
docker run --name "$name" --platform linux/386 --security-opt seccomp=unconfined "$base" sh -euc '
printf "%s\n" \
    "Types: deb" \
    "URIs: http://snapshot.debian.org/archive/debian/20261128T000000Z" \
    "Suites: bookworm bookworm-updates" \
    "Components: main" \
    "Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg" \
    "" \
    "Types: deb" \
    "URIs: http://snapshot.debian.org/archive/debian-security/20261128T000000Z" \
    "Suites: bookworm-security" \
    "Components: main" \
    "Signed-By: /usr/share/keyrings/debian-archive-keyring.gpg" \
    > /etc/apt/sources.list.d/debian.sources
apt-get -o Acquire::Check-Valid-Until=false -o Acquire::Retries=5 -o APT::Update::Error-Mode=any update
apt-get -o Acquire::Retries=5 install -y --no-install-recommends \
    apt-utils bc bison build-essential ca-certificates clang clang-format cpio curl \
    dpkg-dev dwarves fakeroot flex git gpg gpgv gzip kmod libdrm-dev libelf-dev libexpat1-dev \
    libglvnd-dev libpixman-1-dev libssl-dev libudev-dev libunwind-dev libva-dev libwayland-bin \
    libwayland-dev libwayland-egl-backend-dev libx11-xcb-dev libxcb-dri2-0-dev libxcb-dri3-dev \
    libxcb-glx0-dev libxcb-present-dev libxcb-randr0-dev libxcb-shm0-dev libxcb-sync-dev \
    libxcb-xfixes0-dev libxext-dev libxrandr-dev libxshmfence-dev libxxf86vm-dev libzstd-dev \
    ninja-build openssh-client openssl patch pkg-config python3 python3-mako python3-packaging \
    python3-venv python3-yaml rsync util-linux valgrind xserver-xorg-dev xz-utils zlib1g-dev
rm -rf /var/lib/apt/lists/*
'
docker commit --change 'ENV DRAW_PRICE=required' "$name" "$tag" >/dev/null
echo "$tag"

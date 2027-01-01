#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Run in the native Debian build image with apt-utils. Sign Release separately.
set -eu
test "$#" -eq 4
suite=$1
packages=$2
repo=$3
arch=$4
test ! -e "$repo"
mkdir -p "$repo/pool/main" "$repo/dists/$suite/main/binary-$arch"
cp "$packages"/*.deb "$repo/pool/main/"
cd "$repo"
index="dists/$suite/main/binary-$arch"
apt-ftparchive packages pool > "$index/Packages"
gzip -n -c "$index/Packages" > "$index/Packages.gz"
apt-ftparchive \
    -o "APT::FTPArchive::Release::Origin=Poulsback" \
    -o "APT::FTPArchive::Release::Suite=$suite" \
    -o "APT::FTPArchive::Release::Codename=$suite" \
    -o "APT::FTPArchive::Release::Architectures=$arch" \
    -o "APT::FTPArchive::Release::Components=main" \
    -o "APT::FTPArchive::Release::Acquire-By-Hash=yes" \
    release "dists/$suite" > Release
mv Release "dists/$suite/Release"
mkdir -p "$index/by-hash/SHA256" "$index/by-hash/SHA512"
for file in "$index/Packages" "$index/Packages.gz"; do
    sha256=$(sha256sum "$file")
    sha512=$(sha512sum "$file")
    ln "$file" "$index/by-hash/SHA256/${sha256%% *}"
    ln "$file" "$index/by-hash/SHA512/${sha512%% *}"
done

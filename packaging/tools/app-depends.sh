#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Runtime dependencies of a built replacement application (build.py apps/<name>), read in
# the apps image that holds the libraries it links: xbps writes OUT/requires and
# OUT/depends (void/shlibs.sh), apk OUT/depends (so: names), ebuild OUT/rdepend (the
# owning package of each library, pinned to its slot and subslot). xbps and apk also write
# OUT/system-version, the repository's version of the system package OUT names, which the
# replacement provides.
set -eu
test "$#" -eq 3
format=$1
root=$2
out=$3
recipe=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
name=$(basename "$out")
dynamic=$(find "$root" -type f -exec readelf -d {} + 2>/dev/null || :)
needed=$(printf '%s\n' "$dynamic" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u)
test -n "$needed"
case "$format" in
    xbps)
        sh "$recipe/../targets/void/shlibs.sh" requires "$root" > "$out/requires"
        sh "$recipe/../targets/void/shlibs.sh" depends "$root" > "$out/depends"
        xbps-query -R -p pkgver "$name" | sed "s/^$name-//" > "$out/system-version"
        test -s "$out/system-version"
        ;;
    apk)
        # shellcheck disable=SC2086  # one argument per library
        printf 'so:%s\n' $needed | tr '\n' ' ' > "$out/depends"
        apk search -x "$name" | sed "s/^$name-//" > "$out/system-version"
        test -s "$out/system-version"
        ;;
    ebuild)
        for soname in $needed; do
            # Merged /usr: the package database may name either directory.
            owner=
            for path in /usr/lib/$soname /lib/$soname; do
                test -e "$path" || continue
                for file in "$path" "$(realpath "$path")"; do
                    test -n "$owner" || owner=$(qfile -qCv "$file" | head -n1)
                done
            done
            test -n "$owner" || { echo "No package owns $soname" >&2; exit 1; }
            # category/package:slot/subslot; glibc and GCC's runtime come with every system and
            # their subslot changes would only block upgrades.
            atom=$(qatom -F '%{CATEGORY}/%{PN}' "$owner")
            case "$atom" in
                sys-libs/glibc|sys-devel/gcc|sys-libs/libgcc) printf '%s\n' "$atom" ;;
                *) printf '%s:%s\n' "$atom" "$(cat "/var/db/pkg/$owner/SLOT")" ;;
            esac
        done | sort -u | tr '\n' ' ' > "$out/rdepend"
        ;;
    deb) ;;
    *) exit 2 ;;
esac

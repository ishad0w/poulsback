#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# Shared-library relations of a staged package tree, as xbps-src derives them:
# "requires" prints the external sonames for --shlib-requires; "depends" prints
# "pkgname>=version" of the installed SDK package that provides each soname.
# Sonames the tree itself contains (private libraries) are not external.
# A soname listed in "floors" depends on the first version that provides it
# instead: Void can revert such a library to an older version (it once took
# OpenSSL 3.6.5_1 back to 3.5.9_1), which no installed-version bound allows.
set -eu
floors="libcrypto.so.3 libcrypto3>=3.0.0_1
libssl.so.3 libssl3>=3.0.0_1"
test "$#" -eq 2
mode=$1
tree=$2
dynamic=$(find "$tree" -type f ! -name '*.ko' -exec readelf -d {} + 2>/dev/null || :)
own=$(printf '%s\n' "$dynamic" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p' | sort -u)
needed=$(printf '%s\n' "$dynamic" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u)
# Collected first: an exit inside a pipeline's first stage would not end the script.
relations=$(for soname in $needed; do
    if printf '%s\n' "$own" | grep -qxF "$soname"; then
        continue
    fi
    case "$mode" in
        requires) printf '%s\n' "$soname" ;;
        depends)
            floor=$(printf '%s\n' "$floors" | awk -v s="$soname" '$1 == s {print $2}')
            if test -n "$floor"; then
                printf '%s\n' "$floor"
                continue
            fi
            owner=$(xbps-query -o "/usr/lib/$soname" | sed -n '1s/: .*//p')
            test -n "$owner" || { echo "No package provides $soname" >&2; exit 1; }
            printf '%s>=%s\n' "${owner%-*}" "${owner##*-}"
            ;;
        *) exit 2 ;;
    esac
done)
printf '%s\n' "$relations" | sed '/^$/d' | sort -u | tr '\n' ' '

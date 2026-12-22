#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT

# INSTALL of a package with configuration files: ACTION PKGNAME VERSION UPDATE CONF_FILE ARCH.
# XBPS keeps an edited conf_file only if the installed package also has it as one. The releases
# up to 0.20261217 had these as ordinary files, which an upgrade overwrites: pre copies an edited
# one to FILE.poulsback-kept, post puts it back and leaves the package's own beside it, named as
# XBPS names it. An upgrade may stop between the two and be repeated or finished later, after
# another edit: the newest edit stays FILE, an older one becomes FILE.old-VERSION.
entries="@CONF_FILES@"
for entry in $entries; do
    # SHA256:PATH of the file in this package.
    own=${entry%%:*}
    file=${entry#*:}
    kept=$file.poulsback-kept
    now=$(xbps-digest "$file" 2>/dev/null)
    copy=$(xbps-digest "$kept" 2>/dev/null)
    case "$1" in
        pre)
            test "$4" = yes && test -f "$file" || continue
            # The installed package's checksum of FILE, if it is an ordinary file there.
            shipped=$(sed -n '/<key>files</,$p' "/var/db/xbps/.$2-files.plist" |
                sed -n "\|>$file<|,\|</dict>|s|.*>\([0-9a-f]\{64\}\)<.*|\1|p")
            # FILE is this package's own already when a stopped upgrade has unpacked it.
            test -n "$shipped" && test "$now" != "$own" && test "$now" != "$copy" || continue
            # A failure here ends the transaction before XBPS unpacks any package.
            if test "$now" != "$shipped" && ! cp -p "$file" "$kept.tmp"; then
                rm -f "$kept.tmp"
                exit 1
            fi
            if test -e "$kept"; then
                mv "$kept" "$file.old-$3" || exit 1
                echo "An older edit of $file is $file.old-$3."
            fi
            test "$now" = "$shipped" || mv "$kept.tmp" "$kept" || exit 1
            ;;
        post)
            # A failure here must not keep XBPS from configuring the other packages.
            test -e "$kept" || continue
            if test "$now" = "$copy"; then
                rm "$kept"
            elif test "$now" != "$own"; then
                mv "$kept" "$file.old-$3" && echo "An older edit of $file is $file.old-$3."
            elif ln -f "$file" "$file.new-$3" && mv "$kept" "$file"; then
                echo "Kept the edited $file; the package's own is $file.new-$3."
            else
                echo "Your edited $file is $kept."
            fi
            ;;
    esac
done
exit 0

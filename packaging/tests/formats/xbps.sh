#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# XBPS candidate checks in a clean Void container (packaging/tests/package-check.py):
#   xbps.sh prepare|install|lint   with the candidate at /candidate.
set -eu
# The architecture is that of the candidate's index.
arch=$(basename /candidate/*-repodata)
arch=${arch%-repodata}
case "$1" in
    prepare)
        echo repository=/candidate > /etc/xbps.d/00-poulsback.conf
        # xbps asks on stdin whether to trust a new repository key; the check trusts the candidate's.
        yes | xbps-install -S
        xbps-install -y -u xbps
        # The file check after the install uses find.
        xbps-install -y findutils
        # Downloaded here, in the retried step; the install takes them from the cache.
        xbps-install -y -D poulsback
        ;;
    install)
        # The kernel package gives a kernel that stays from an earlier release to root.
        kept=/usr/lib/modules/6.1.193-poulsback-0
        mkdir -p "$kept"
        touch "$kept/poulsback.ko"
        chown -R 1000:1000 "$kept"
        xbps-install -y poulsback
        test -z "$(find "$kept" -user 1000)"
        rm -r "$kept"
        # An upgrade from a package that has its /etc files as ordinary files keeps an edited one:
        # run through (-u), and stopped once before and once after unpacking (-uU).
        hook=/etc/profile.d/poulsback-env.sh
        old=$(mktemp -d)
        mkdir -p "$old/root/etc/profile.d"
        echo '# shipped' > "$old/root$hook"
        cd "$old"
        # The oldest version the installed kernel package accepts: it refuses the ones before.
        oldest=$(xbps-query -p conflicts linux-poulsback | sed -n 's/^poulsback-vaapi<//p')
        xbps-create -A "$arch" -n "poulsback-vaapi-${oldest}_1" -s old root
        xbps-rindex -a ./*.xbps
        for upgrade in -u -uU; do
            xbps-remove -Fy poulsback-vaapi
            rm -f "$hook" "$hook".*
            xbps-install -y --ignore-conf-repos --repository="$old" poulsback-vaapi
            echo '# edited' >> "$hook"
            test "$upgrade" = -u || echo '# older edit' > "$hook.poulsback-kept"
            xbps-install -y "$upgrade" poulsback-vaapi
            xbps-reconfigure -a
            test "$(cat "$hook")" = "$(printf '# shipped\n# edited')"
            grep -q poulsback-env "$hook".new-*
            test ! -e "$hook.poulsback-kept"
        done
        ;;
    lint)
        # Every package has its detached signature and the index loads with the repository's key;
        # check-candidate.py verifies each signature against the pinned key.
        for package in /candidate/*.xbps; do
            test -f "$package.sig2" || { echo "unsigned: $package" >&2; exit 1; }
        done
        echo repository=/candidate > /etc/xbps.d/00-poulsback.conf
        yes | xbps-install -S >/dev/null
        xbps-query --repository=/candidate -s poulsback >/dev/null
        # XBPS keeps an edited file of /etc only if the package has it as a conf_file.
        for package in /candidate/*.xbps; do
            name=$(xbps-uhelper getpkgname "$(basename "$package" ."$arch".xbps)")
            shipped=$(xbps-query -i --repository=/candidate -f "$name" | grep '^/etc/' | sort)
            declared=$(xbps-query -i --repository=/candidate -p conf_files "$name" | sort)
            test "$shipped" = "$declared" || {
                echo "$name: files in /etc: $shipped; conf_files: $declared" >&2
                exit 1
            }
        done
        ;;
    *) exit 2 ;;
esac

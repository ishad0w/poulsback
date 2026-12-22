#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# Gentoo overlay checks in a fresh container of the Gentoo build image, which carries the pinned
# Gentoo repository (packaging/tests/package-check.py):   ebuild.sh prepare|install|lint
set -eu
# A container may not unshare namespaces: Portage's sandboxes that need it stay off.
export FEATURES="-news -ipc-sandbox -network-sandbox -pid-sandbox"
emerge="emerge --color=n --nospinner --quiet-build=y"
case "$1" in
    prepare)
        mkdir -p /etc/portage/repos.conf /etc/portage/package.accept_keywords /etc/portage/package.use
        printf '[poulsback]\nlocation = /candidate/overlay\nauto-sync = no\n' \
            > /etc/portage/repos.conf/poulsback.conf
        echo '*/*::poulsback ~x86' > /etc/portage/package.accept_keywords/poulsback
        echo 'x11-drivers/poulsback-bin xorg -xlibre' > /etc/portage/package.use/poulsback
        mkdir -p /var/cache/distfiles && cp /candidate/distfiles/*/* /var/cache/distfiles/
        $emerge --pretend x11-drivers/poulsback-bin
        # Distfiles are fetched here, in the retried step.
        $emerge --fetchonly x11-drivers/poulsback-bin
        ;;
    install) $emerge x11-drivers/poulsback-bin ;;
    lint)
        gemato verify --no-refresh-keys --require-signed-manifest \
            -K /candidate/test-signing-key.gpg /candidate/overlay
        # pkgcheck reports only: it reads gemato's full Manifests as thin ones, and the overlay's
        # XLibre dependencies are not in the pinned Gentoo repository. Its findings stay in the log.
        if command -v pkgcheck >/dev/null; then
            pkgcheck scan -r /candidate/overlay || true
        fi
        ;;
    *) exit 2 ;;
esac

#!/bin/sh
# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# Free the GitHub runner's disk for the package build images and trees: the preinstalled toolchains
# none of these jobs use (about 33 GB on ubuntu-24.04, of a 72 GB root with ~13 GB free).
set -eu
# Only on GitHub's own runners: a self-hosted machine keeps its software and images.
if [ "${RUNNER_ENVIRONMENT:-}" != github-hosted ]; then
    echo "free-disk: not a GitHub-hosted runner, nothing removed"
    exit 0
fi
sudo rm -rf /usr/local/lib/android /usr/share/dotnet /opt/ghc /usr/local/.ghcup /usr/share/swift \
    /opt/hostedtoolcache /usr/lib/jvm /usr/local/share/boost
sudo docker image prune --all --force >/dev/null
df -h /

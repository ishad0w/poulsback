# SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
# SPDX-License-Identifier: MIT
# shellcheck shell=sh
# Login shells and the display-manager sessions that read /etc/profile: Poulsback's
# environment sets (poulsback-env list). Part of the package, not a setting.
if [ -x /usr/bin/poulsback-env ]; then
    eval "$(/usr/bin/poulsback-env export)"
fi

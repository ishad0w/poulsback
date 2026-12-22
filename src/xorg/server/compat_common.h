// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SERVER_COMPAT_COMMON_H
#define POULSBACK_SERVER_COMPAT_COMMON_H

#include "server/compat.h"
#include "xf86Module.h"

#define POULSBACK_XLIBRE_MIN_MAJOR 25u

static inline Bool poulsback_server_check_family(Bool expect_xlibre, const char *built_name,
                                                 const char *other_name, const char *pkg_hint,
                                                 int *errmaj)
{
    CARD32 ver = xorgGetVersion();
    unsigned major = (ver / 100000u) % 100u;
    unsigned minor = (ver / 1000u) % 100u;
    unsigned patch = ver % 1000u;
    Bool running_xlibre = major >= POULSBACK_XLIBRE_MIN_MAJOR;

    if (running_xlibre != expect_xlibre) {
        xf86Msg(X_ERROR,
                "poulsback: module built for %s (video ABI %u.%u) cannot run on %s %u.%u.%u; "
                "install %s\n",
                built_name, GET_ABI_MAJOR(ABI_VIDEODRV_VERSION),
                GET_ABI_MINOR(ABI_VIDEODRV_VERSION), other_name, major, minor, patch, pkg_hint);
        if (errmaj)
            *errmaj = LDR_MISMATCH;
        return FALSE;
    }
    return TRUE;
}

#endif

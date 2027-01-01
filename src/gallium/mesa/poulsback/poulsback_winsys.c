// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_gpu_caps.h"
#include "poulsback_public.h"
#include <string.h>
#include <xf86drm.h>

static enum poulsback_drm_identity core_identify(int fd)
{
    enum sgx_use_core core;
    uint32_t caps;
    const int e = poulsback_gpu_caps(fd, &core, &caps);
    if (e && e != -EOPNOTSUPP)
        return POULSBACK_DRM_QUERY_FAILED;
    return e ? POULSBACK_DRM_OTHER_CORE : POULSBACK_DRM_NATIVE_UNQUALIFIED;
}

enum poulsback_drm_identity poulsback_drm_identify(int fd)
{
    drmVersionPtr version;
    enum poulsback_drm_identity result = POULSBACK_DRM_OTHER_DRIVER;
    static const char name[] = "poulsback";

    if (fd < 0)
        return POULSBACK_DRM_INVALID_FD;
    version = drmGetVersion(fd);
    if (!version)
        return POULSBACK_DRM_QUERY_FAILED;

    /* the name has an explicit length, so a prefix or an embedded NUL must not match */
    if (version->name && version->name_len == (int)(sizeof(name) - 1) &&
        memcmp(version->name, name, sizeof(name) - 1) == 0)
        result = core_identify(fd);
    drmFreeVersion(version);
    return result;
}

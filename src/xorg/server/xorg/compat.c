// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "server/compat_common.h"
#include "opaque.h"
#include "present.h"

Bool poulsback_server_check_runtime(int *errmaj)
{
    return poulsback_server_check_family(
        FALSE, "Xorg", "XLibre",
        "poulsback-xlibre (xserver-xlibre-video-poulsback or poulsback-ddx-xlibre)", errmaj);
}

Bool poulsback_server_can_window_flip(WindowPtr win)
{
    return present_can_window_flip(win);
}

Bool poulsback_server_is_regenerating(void)
{
    return !(dispatchException & DE_TERMINATE);
}

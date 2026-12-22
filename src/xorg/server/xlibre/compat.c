// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "server/compat_common.h"
#include "regionstr.h"
#include "windowstr.h"

Bool poulsback_server_check_runtime(int *errmaj)
{
    return poulsback_server_check_family(
        TRUE, "XLibre", "Xorg", "poulsback-xorg (xserver-xorg-video-poulsback or poulsback-ddx)",
        errmaj);
}

Bool poulsback_server_can_window_flip(WindowPtr win)
{
    ScreenPtr screen = win->drawable.pScreen;

    if (!screen || !screen->root)
        return FALSE;
    if (win->redirectDraw != RedirectDrawNone)
        return FALSE;
    if (win->drawable.x != 0 || win->drawable.y != 0)
        return FALSE;
    return RegionEqual(&win->clipList, &screen->root->winSize);
}

Bool poulsback_server_is_regenerating(void)
{
    /* XLibre 25.1 has no server generations: CloseScreen runs at exit only. */
    return FALSE;
}

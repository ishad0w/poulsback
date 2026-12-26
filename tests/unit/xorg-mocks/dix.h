// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A stand-in for the X server SDK header of this name: dixDestroyPixmap as XLibre has it, the
 * stricter of the two servers. The last drop first runs EXA's hook, which alone releases the
 * driver's record and its BO, and then the screen's DestroyPixmap, which frees only the header. A
 * suite defines the hook, and its DestroyPixmap checks that the hook ran, so a last drop that calls
 * the screen's DestroyPixmap directly fails. */
#ifndef DIX_H
#define DIX_H

#include "xorg_server_mocks.h"

void exa_pixmap_destroyed(PixmapPtr pixmap);

static inline int dixDestroyPixmap(void *value, uint32_t pid)
{
    PixmapPtr pixmap = value;
    (void)pid;
    if (pixmap->refcnt == 1)
        exa_pixmap_destroyed(pixmap);
    return pixmap->drawable.pScreen->DestroyPixmap(pixmap);
}

#endif

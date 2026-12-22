// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* DRI2 without buffers: only the server's AIGLX and libva before 2.20 connect through it, for the
 * driver name and the card node's authentication
 * (docs/internals/xorg.md#client-dri3-and-server-dri2). GL clients use DRI3. The name is not the
 * DRM driver's, since a Mesa that loads <DRM driver>_dri.so must not take the AIGLX stub for a
 * driver. */
#include "poulsback_drv.h"
#include "dri2.h"

static DRI2BufferPtr create_buffer(DrawablePtr draw, unsigned int attachment, unsigned int format)
{
    (void)draw;
    (void)attachment;
    (void)format;
    return NULL;
}

/* Never called: create_buffer makes no buffer. */
static void destroy_buffer(DrawablePtr draw, DRI2BufferPtr buffer)
{
    (void)draw;
    (void)buffer;
}

static void copy_region(DrawablePtr draw, RegionPtr region, DRI2BufferPtr dst, DRI2BufferPtr src)
{
    (void)draw;
    (void)region;
    (void)dst;
    (void)src;
}

void poulsback_dri2_pre_init(ScrnInfoPtr scrn)
{
    xf86CollectOptions(scrn, NULL);
    /* A GlxVendorLibrary the configuration names stays. */
    if (!xf86FindOptionValue(scrn->options, "GlxVendorLibrary"))
        scrn->options = xf86AddNewOption(scrn->options, "GlxVendorLibrary", POULSBACK_NAME);
}

Bool poulsback_dri2_screen_init(ScreenPtr screen, struct poulsback *pb)
{
    /* Version 3 has no authentication hook: DRI2 calls drmAuthMagic on this fd. */
    DRI2InfoRec info = {.version = 3,
                        .fd = pb->fd,
                        .driverName = "poulsback_glx",
                        .deviceName = pb->card_node,
                        .CreateBuffer = create_buffer,
                        .DestroyBuffer = destroy_buffer,
                        .CopyRegion = copy_region};
    return DRI2ScreenInit(screen, &info);
}

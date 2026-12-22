// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A stand-in for the X server SDK header of this name (xorg_drv_mocks.h), with the Present screen
 * hooks poulsback_present.c fills and the server calls it makes, which a test defines. */
#ifndef PRESENT_MOCKS_H
#define PRESENT_MOCKS_H

#include "xorg_drv_mocks.h"

#define BadMatch 8
#define PRESENT_SCREEN_INFO_VERSION 1
#define PresentCapabilityAsync 1
typedef struct {
    uint32_t version;
    RRCrtcPtr (*get_crtc)(WindowPtr);
    int (*get_ust_msc)(RRCrtcPtr, uint64_t *, uint64_t *);
    Bool (*queue_vblank)(RRCrtcPtr, uint64_t, uint64_t);
    void (*abort_vblank)(RRCrtcPtr, uint64_t, uint64_t);
    void (*flush)(WindowPtr);
    uint32_t capabilities;
    Bool (*check_flip)(RRCrtcPtr, WindowPtr, PixmapPtr, Bool);
    Bool (*flip)(RRCrtcPtr, uint64_t, uint64_t, PixmapPtr, Bool);
    void (*unflip)(ScreenPtr, uint64_t);
} present_screen_info_rec;
void present_event_notify(uint64_t event_id, uint64_t ust, uint64_t msc);
Bool present_screen_init(ScreenPtr screen, present_screen_info_rec *info);

_Noreturn void FatalError(const char *format, ...);

#endif

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A stand-in for the X server SDK's dri2.h: the DRI2InfoRec fields through version 3, which
 * poulsback_dri2.c fills, and DRI2ScreenInit and DRI2CloseScreen, which a test defines. */
#ifndef XORG_MOCK_DRI2_H
#define XORG_MOCK_DRI2_H

#include "xorg_server_mocks.h"

typedef struct {
    unsigned int attachment, name, pitch, cpp, flags, format;
    void *driverPrivate;
} DRI2BufferRec, *DRI2BufferPtr;

typedef DRI2BufferPtr (*DRI2CreateBufferProcPtr)(DrawablePtr, unsigned int, unsigned int);
typedef void (*DRI2DestroyBufferProcPtr)(DrawablePtr, DRI2BufferPtr);
typedef void (*DRI2CopyRegionProcPtr)(DrawablePtr, RegionPtr, DRI2BufferPtr, DRI2BufferPtr);
typedef void (*DRI2WaitProcPtr)(WindowPtr, unsigned int);

typedef struct {
    unsigned int version;
    int fd;
    const char *driverName;
    const char *deviceName;
    DRI2CreateBufferProcPtr CreateBuffer;
    DRI2DestroyBufferProcPtr DestroyBuffer;
    DRI2CopyRegionProcPtr CopyRegion;
    DRI2WaitProcPtr Wait;
} DRI2InfoRec, *DRI2InfoPtr;

Bool DRI2ScreenInit(ScreenPtr screen, DRI2InfoPtr info);
void DRI2CloseScreen(ScreenPtr screen);

#endif

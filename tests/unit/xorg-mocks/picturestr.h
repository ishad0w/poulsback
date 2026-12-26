// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A stand-in for the X server SDK header of this name: the types and fields poulsback_render.c uses,
 * X's values for its constants, and declarations of the server functions it calls, which a test
 * defines. */
#ifndef XORG_PICTURESTR_MOCK_H
#define XORG_PICTURESTR_MOCK_H

#include "xorg_server_mocks.h"

typedef int16_t INT16;
typedef uint8_t CARD8;
typedef uint16_t CARD16;

#define PictFilterNearest 0
#define PictFilterBilinear 1
#define PictFilterFast 2
#define PictFilterConvolution 5

#define PictOpClear 0
#define PictOpSrc 1
#define PictOpDst 2
#define PictOpOver 3
#define PictOpOverReverse 4
#define PictOpIn 5
#define PictOpInReverse 6
#define PictOpOut 7
#define PictOpOutReverse 8
#define PictOpAtop 9
#define PictOpAtopReverse 10
#define PictOpXor 11
#define PictOpAdd 12
#define PictOpSaturate 13
#define PictOpDisjointMinimum 0x10
#define PictOpDisjointMaximum 0x1b
#define PictOpConjointMinimum 0x20
#define PictOpConjointMaximum 0x2b

#define RepeatNone 0
#define RepeatNormal 1
#define RepeatPad 2

#define PICT_a8r8g8b8 0x20028888
#define PICT_x8r8g8b8 0x20020888
#define PICT_x8b8g8r8 0x20030888
#define PICT_a8 0x08018000

typedef struct {
    int32_t matrix[3][3];
} PictTransform;
typedef struct {
    CARD16 red, green, blue, alpha;
} xRenderColor;
#define SourcePictTypeSolidFill 0
typedef union {
    unsigned type;
    struct {
        unsigned type;
        CARD32 color;
        xRenderColor fullcolor;
    } solidFill;
} SourcePict, *SourcePictPtr;
typedef struct {
    CARD32 format;
    unsigned char depth;
} PictFormatRec, *PictFormatPtr;

typedef struct _Picture *PicturePtr;
typedef struct _Picture {
    DrawablePtr pDrawable;
    CARD32 format;
    unsigned repeat : 1, componentAlpha : 1, repeatType : 2;
    PicturePtr alphaMap;
    RegionPtr clientClip, pCompositeClip;
    PictTransform *transform;
    SourcePictPtr pSourcePict;
    int filter;
    int32_t *filter_params;
    int filter_nparams;
} PictureRec;

typedef struct {
    int32_t x, y;
} xPointFixed;
typedef struct {
    xPointFixed p1, p2;
} xLineFixed;
typedef struct {
    int32_t top, bottom;
    xLineFixed left, right;
} xTrapezoid;
typedef struct {
    xPointFixed p1, p2, p3;
} xTriangle;

typedef void (*CompositeProcPtr)(CARD8, PicturePtr, PicturePtr, PicturePtr, INT16, INT16, INT16,
                                 INT16, INT16, INT16, CARD16, CARD16);
typedef void (*TrapezoidsProcPtr)(CARD8, PicturePtr, PicturePtr, PictFormatPtr, INT16, INT16, int,
                                  xTrapezoid *);
typedef void (*TrianglesProcPtr)(CARD8, PicturePtr, PicturePtr, PictFormatPtr, INT16, INT16, int,
                                 xTriangle *);
typedef struct {
    CompositeProcPtr Composite;
    TrapezoidsProcPtr Trapezoids;
    TrianglesProcPtr Triangles;
} PictureScreenRec, *PictureScreenPtr;
PictureScreenPtr GetPictureScreenIfSet(ScreenPtr screen);
void CompositePicture(CARD8 op, PicturePtr src, PicturePtr mask, PicturePtr dst, INT16 sx, INT16 sy,
                      INT16 mx, INT16 my, INT16 dx, INT16 dy, CARD16 width, CARD16 height);

typedef union {
    CARD32 val;
    void *ptr;
} ChangeGCVal;
#define GCFunction (1L << 0)
#define GCForeground (1L << 2)
int ChangeGC(ClientPtr client, GCPtr gc, unsigned long mask, ChangeGCVal *values);

void RegionInit(RegionPtr region, BoxPtr box, int size);
void RegionNull(RegionPtr region);
void RegionUninit(RegionPtr region);
Bool RegionCopy(RegionPtr dst, RegionPtr src);
Bool RegionIntersect(RegionPtr dst, RegionPtr a, RegionPtr b);
Bool RegionSubtract(RegionPtr dst, RegionPtr a, RegionPtr b);
Bool RegionNotEmpty(RegionPtr region);

#endif

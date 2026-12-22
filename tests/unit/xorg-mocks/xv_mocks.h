// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for the X server SDK headers the DDX's Xv adaptors add (xf86xv.h, fourcc.h,
 * regionstr.h, windowstr.h, X11/extensions/Xv.h): the adaptor records and the fields the driver
 * fills, X's values for the image ids and masks, and declarations of the server functions it
 * calls (atoms, regions, the colour key, damage), which a test defines. */
#ifndef XV_MOCKS_H
#define XV_MOCKS_H

#include "xorg_drv_mocks.h"

typedef int16_t INT16;
typedef int32_t INT32;
typedef CARD32 Atom;
#ifndef BadValue
#define BadValue 2
#endif
#ifndef BadMatch
#define BadMatch 8
#endif
#ifndef BadAccess
#define BadAccess 10
#endif
#define TrueColor 4

/* X11/extensions/Xv.h */
#define XvInputMask (1L << 0)
#define XvImageMask (1L << 4)
#define XvWindowMask (1L << 17)
#define XvYUV 1
#define XvPlanar 1
#define XvTopToBottom 0
#define XvGettable 0x01
#define XvSettable 0x02

/* fourcc.h */
#define FOURCC_YUY2 0x32595559
#define FOURCC_UYVY 0x59565955
#define FOURCC_I420 0x30323449
#define FOURCC_YV12 0x32315659
#define FOURCC_NV12 0x3231564e

/* regionstr.h */
void RegionNull(RegionPtr region);
void RegionEmpty(RegionPtr region);
void RegionUninit(RegionPtr region);
Bool RegionEqual(RegionPtr a, RegionPtr b);
Bool RegionCopy(RegionPtr dst, RegionPtr src);
BoxPtr RegionExtents(RegionPtr region);
void RegionInit(RegionPtr region, BoxPtr box, int size);
Bool RegionIntersect(RegionPtr dst, RegionPtr a, RegionPtr b);

Atom MakeAtom(const char *name, unsigned len, Bool create);

/* resource.h and dix.h: a pixmap by its XID. */
typedef uint32_t XID;
typedef uint32_t RESTYPE;
typedef uint32_t Mask;
#define RT_PIXMAP ((RESTYPE)2 | (RESTYPE)1 << 30)
#define DixReadAccess (1 << 0)
extern ClientPtr serverClient;
int dixLookupResourceByType(void **result, XID id, RESTYPE rtype, ClientPtr client, Mask access);
void DamageDamageRegion(DrawablePtr drawable, RegionPtr region);

/* xf86xv.h */
typedef union {
    void *ptr;
} DevUnion;
typedef struct {
    int numerator, denominator;
} XvRationalRec;
typedef struct {
    int id;
    const char *name;
    unsigned short width, height;
    XvRationalRec rate;
} XF86VideoEncodingRec, *XF86VideoEncodingPtr;
typedef struct {
    char depth;
    short class;
} XF86VideoFormatRec, *XF86VideoFormatPtr;
typedef struct {
    int id, type, byte_order;
    char guid[16];
    int bits_per_pixel, format, num_planes, depth;
    unsigned int red_mask, green_mask, blue_mask;
    unsigned int y_sample_bits, u_sample_bits, v_sample_bits;
    unsigned int horz_y_period, horz_u_period, horz_v_period;
    unsigned int vert_y_period, vert_u_period, vert_v_period;
    char component_order[32];
    int scanline_order;
} XF86ImageRec, *XF86ImagePtr;
#define XVIMAGE_YUY2 {.id = FOURCC_YUY2}
#define XVIMAGE_UYVY {.id = FOURCC_UYVY}
#define XVIMAGE_I420 {.id = FOURCC_I420}
#define XVIMAGE_YV12 {.id = FOURCC_YV12}
#define XVIMAGE_NV12 {.id = FOURCC_NV12}
typedef struct {
    int flags, min_value, max_value;
    char *name;
} XF86AttributeRec, *XF86AttributePtr;
#define VIDEO_OVERLAID_IMAGES 0x00000004
typedef struct {
    unsigned int type;
    int flags;
    const char *name;
    int nEncodings;
    XF86VideoEncodingPtr pEncodings;
    int nFormats;
    XF86VideoFormatPtr pFormats;
    int nPorts;
    DevUnion *pPortPrivates;
    int nAttributes;
    XF86AttributePtr pAttributes;
    int nImages;
    XF86ImagePtr pImages;
    void (*StopVideo)(ScrnInfoPtr, void *, Bool);
    int (*SetPortAttribute)(ScrnInfoPtr, Atom, INT32, void *);
    int (*GetPortAttribute)(ScrnInfoPtr, Atom, INT32 *, void *);
    void (*QueryBestSize)(ScrnInfoPtr, Bool, short, short, short, short, unsigned int *,
                          unsigned int *, void *);
    int (*PutImage)(ScrnInfoPtr, short, short, short, short, short, short, short, short, int,
                    unsigned char *, short, short, Bool, RegionPtr, void *, DrawablePtr);
    int (*ReputImage)(ScrnInfoPtr, short, short, short, short, short, short, short, short,
                      RegionPtr, void *, DrawablePtr);
    int (*QueryImageAttributes)(ScrnInfoPtr, int, unsigned short *, unsigned short *, int *, int *);
} XF86VideoAdaptorRec, *XF86VideoAdaptorPtr;
Bool xf86XVScreenInit(ScreenPtr screen, XF86VideoAdaptorPtr *adaptors, int num);
void xf86XVFillKeyHelperDrawable(DrawablePtr drawable, CARD32 key, RegionPtr clip);

#endif

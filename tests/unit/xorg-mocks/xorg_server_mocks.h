// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for the X server SDK headers the DDX's EXA and DRI2 layers include (xorg-server.h,
 * xf86.h, list.h, mipointer.h, exa.h, fb.h, fbrop.h, gcstruct.h, misyncstr.h, servermd.h; dri2.h
 * on top): the types and fields poulsback_exa.c and poulsback_dri2.c use (and the screen records
 * poulsback_drv.c fills, xorg_drv_mocks.h), X's values for its constants, and declarations of the
 * server functions they call, which a test defines. */
#ifndef XORG_SERVER_MOCKS_H
#define XORG_SERVER_MOCKS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define COMPOSITE 1

typedef int Bool;
#define TRUE 1
#define FALSE 0
typedef unsigned long Pixel;
#define min(a, b) (((a) < (b)) ? (a) : (b))
#define max(a, b) (((a) > (b)) ? (a) : (b))

typedef enum { X_INFO = 7, X_WARNING = 6, X_ERROR = 5 } MessageType;
void xf86Msg(MessageType type, const char *format, ...);

struct xorg_list {
    struct xorg_list *next, *prev;
};
static inline void xorg_list_init(struct xorg_list *list)
{
    list->next = list->prev = list;
}
static inline void xorg_list_add(struct xorg_list *entry, struct xorg_list *head)
{
    entry->next = head->next;
    entry->prev = head;
    head->next->prev = entry;
    head->next = entry;
}
#define xorg_list_entry(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define xorg_list_for_each_entry(pos, head, member)                                                \
    for (pos = xorg_list_entry((head)->next, __typeof__(*pos), member); &pos->member != (head);    \
         pos = xorg_list_entry(pos->member.next, __typeof__(*pos), member))
#define xorg_list_for_each_entry_safe(pos, tmp, head, member)                                      \
    for (pos = xorg_list_entry((head)->next, __typeof__(*pos), member),                            \
        tmp = xorg_list_entry(pos->member.next, __typeof__(*pos), member);                         \
         &pos->member != (head);                                                                   \
         pos = tmp, tmp = xorg_list_entry(pos->member.next, __typeof__(*pos), member))
static inline void xorg_list_del(struct xorg_list *entry)
{
    entry->next->prev = entry->prev;
    entry->prev->next = entry->next;
    xorg_list_init(entry);
}

typedef struct _Screen *ScreenPtr;
typedef struct _Pixmap *PixmapPtr;
typedef struct _Window *WindowPtr;
typedef struct _GC *GCPtr;
typedef struct _Client *ClientPtr;
typedef struct _ScrnInfoRec *ScrnInfoPtr;
typedef struct _miPointerSpriteFuncRec *miPointerSpriteFuncPtr;
typedef struct {
    int offset;
} DevScreenPrivateKeyRec;

typedef struct {
    short x1, y1, x2, y2;
} BoxRec, *BoxPtr;
/* A region of COUNT boxes RECTS when COUNT is set, else of its extents (as a suite's mocks say). */
typedef struct {
    BoxRec extents;
    BoxPtr rects;
    int count;
} RegionRec, *RegionPtr;
BoxPtr RegionRects(RegionPtr region);
BoxPtr RegionExtents(RegionPtr region);
int RegionNumRects(RegionPtr region);

typedef struct {
    short x, y;
} DDXPointRec, *DDXPointPtr;
typedef struct {
    short x, y;
    unsigned short width, height;
} xRectangle;
typedef struct {
    short x1, y1, x2, y2;
} xSegment;

#define DRAWABLE_WINDOW 0
#define DRAWABLE_PIXMAP 1
typedef struct _Drawable {
    unsigned char type, depth, bitsPerPixel;
    short x, y;
    unsigned short width, height;
    ScreenPtr pScreen;
} DrawableRec, *DrawablePtr;

typedef struct _Pixmap {
    DrawableRec drawable;
    int refcnt;
    int devKind;
    union {
        void *ptr;
    } devPrivate;
    short screen_x, screen_y;
    void *exa_driver_priv; /* exaGetPixmapDriverPrivate's answer */
} PixmapRec;

typedef struct _Window {
    DrawableRec drawable;
    struct _Window *parent;
    unsigned redirectDraw : 2; /* COMPOSITE: RedirectDrawNone, Automatic or Manual */
} WindowRec;
#define RedirectDrawNone 0

typedef struct _GCOps {
    RegionPtr (*CopyArea)(DrawablePtr, DrawablePtr, GCPtr, int, int, int, int, int, int);
    RegionPtr (*CopyPlane)(DrawablePtr, DrawablePtr, GCPtr, int, int, int, int, int, int,
                           unsigned long);
    void (*PolyPoint)(DrawablePtr, GCPtr, int, int, DDXPointPtr);
    void (*Polylines)(DrawablePtr, GCPtr, int, int, DDXPointPtr);
    void (*PolySegment)(DrawablePtr, GCPtr, int, xSegment *);
    void (*PolyFillRect)(DrawablePtr, GCPtr, int, xRectangle *);
} GCOps;

#define FillSolid 0
#define FillTiled 1
#define FillStippled 2
#define FillOpaqueStippled 3
#define GXclear 0x0
#define GXand 0x1
#define GXcopy 0x3
#define GXxor 0x6
#define GXcopyInverted 0xc
#define GXset 0xf
#define LSBFirst 0
#define BITMAP_BIT_ORDER LSBFirst

typedef struct _GC {
    ScreenPtr pScreen;
    unsigned int alu : 4;
    unsigned int fillStyle : 2;
    unsigned short lineWidth;
    unsigned long planemask, fgPixel, bgPixel;
    PixmapPtr stipple;
    DDXPointRec patOrg;
    GCOps *ops;
} GCRec;

GCPtr GetScratchGC(unsigned depth, ScreenPtr screen);
void FreeScratchGC(GCPtr gc);
void ValidateGC(DrawablePtr drawable, GCPtr gc);

typedef Bool (*CloseScreenProcPtr)(ScreenPtr);
typedef Bool (*CreateScreenResourcesProcPtr)(ScreenPtr);
typedef void (*ScreenBlockHandlerProcPtr)(ScreenPtr, void *);
typedef Bool (*CreateGCProcPtr)(GCPtr);
typedef void (*CopyWindowProcPtr)(WindowPtr, DDXPointRec, RegionPtr);

typedef struct _Screen {
    WindowPtr root;
    PixmapPtr (*GetWindowPixmap)(WindowPtr);
    PixmapPtr (*GetScreenPixmap)(ScreenPtr);
    PixmapPtr (*CreatePixmap)(ScreenPtr, int, int, int, unsigned);
    Bool (*DestroyPixmap)(PixmapPtr);
    Bool (*ModifyPixmapHeader)(PixmapPtr, int, int, int, int, int, void *);
    CreateGCProcPtr CreateGC;
    ScreenBlockHandlerProcPtr BlockHandler;
    CreateScreenResourcesProcPtr CreateScreenResources;
    CopyWindowProcPtr CopyWindow;
    CloseScreenProcPtr CloseScreen;
    Bool (*SaveScreen)(ScreenPtr, int);
    struct _Visual *visuals;
    int numVisuals;
    void *devPrivates;
    unsigned long blackPixel;
} ScreenRec;

typedef struct _XF86OptionRec *XF86OptionPtr;
typedef uint32_t CARD32;
typedef struct {
    CARD32 red, green, blue;
} rgb;
typedef struct {
    float red, green, blue;
} Gamma;
typedef struct _DisplayModeRec *DisplayModePtr;
/* The configuration's Monitor and Display subsections and Screen section: their option lists, which
 * xf86CollectOptions merges, and what xf86SetDepthBpp matches a Display by. */
typedef struct {
    XF86OptionPtr options;
} MonRec, *MonPtr;
typedef struct {
    int virtualX, virtualY, depth, fbbpp;
    XF86OptionPtr options;
} DispRec, *DispPtr;
typedef struct {
    MonPtr monitor;
    int numdisplays;
    DispPtr *displays;
    XF86OptionPtr options;
} confScreenRec, *confScreenPtr;
typedef struct _ScrnInfoRec {
    int driverVersion;
    char *driverName, *name;
    int scrnIndex;
    void *driverPrivate;
    Bool vtSema;
    void (*EnableDisableFBAccess)(ScrnInfoPtr, Bool);
    XF86OptionPtr options;
    /* xf86CollectOptions dereferences monitor, confScreen and display */
    MonPtr monitor;
    confScreenPtr confScreen;
    DispPtr display;
    int *entityList;
    int depth, bitsPerPixel, rgbBits, defaultVisual;
    rgb offset, mask;
    int virtualX, virtualY, displayWidth, xDpi, yDpi, adjustFlags;
    ScreenPtr pScreen;
    Bool progClock, preferClone;
    DisplayModePtr modes, currentMode;
    Bool (*PreInit)(ScrnInfoPtr, int);
    Bool (*ScreenInit)(ScreenPtr, int, char **);
    Bool (*EnterVT)(ScrnInfoPtr);
    void (*LeaveVT)(ScrnInfoPtr);
    void (*FreeScreen)(ScrnInfoPtr);
    Bool (*SwitchMode)(ScrnInfoPtr, DisplayModePtr);
    void (*AdjustFrame)(ScrnInfoPtr, int, int);
} ScrnInfoRec;
ScrnInfoPtr xf86ScreenToScrn(ScreenPtr screen);
ScreenPtr xf86ScrnToScreen(ScrnInfoPtr scrn);
void xf86CollectOptions(ScrnInfoPtr scrn, XF86OptionPtr extra);
const char *xf86FindOptionValue(XF86OptionPtr options, const char *name);
XF86OptionPtr xf86AddNewOption(XF86OptionPtr head, const char *name, const char *value);

typedef void *CallbackListPtr;
typedef void (*CallbackProcPtr)(CallbackListPtr *, void *, void *);
extern CallbackListPtr FlushCallback;
Bool AddCallback(CallbackListPtr *list, CallbackProcPtr callback, void *data);
Bool DeleteCallback(CallbackListPtr *list, CallbackProcPtr callback, void *data);
Bool QueueWorkProc(Bool (*function)(ClientPtr, void *), ClientPtr client, void *closure);
Bool miModifyPixmapHeader(PixmapPtr pixmap, int width, int height, int depth, int bpp, int devKind,
                          void *data);

/* exa.h */
#define EXA_VERSION_MAJOR 2
#define EXA_VERSION_MINOR 6
#define EXA_OFFSCREEN_PIXMAPS (1 << 0)
#define EXA_HANDLES_PIXMAPS (1 << 3)
#define EXA_SUPPORTS_PREPARE_AUX (1 << 4)
#define EXA_PREPARE_DEST 0
#define EXA_PREPARE_SRC 1
#define EXA_PREPARE_MASK 2
#define EXA_PREPARE_AUX_DEST 3
#define CREATE_PIXMAP_USAGE_GLYPH_PICTURE 3
#define EXA_PM_IS_SOLID(drawable, pm)                                                              \
    (((pm) & ((1UL << (drawable)->depth) - 1)) == ((1UL << (drawable)->depth) - 1))
struct _Picture;
typedef struct _ExaDriver {
    int exa_major, exa_minor, flags, pixmapOffsetAlign, pixmapPitchAlign, maxX, maxY;
    void *(*CreatePixmap2)(ScreenPtr, int, int, int, int, int, int *);
    void (*DestroyPixmap)(ScreenPtr, void *);
    Bool (*ModifyPixmapHeader)(PixmapPtr, int, int, int, int, int, void *);
    Bool (*PixmapIsOffscreen)(PixmapPtr);
    Bool (*PrepareAccess)(PixmapPtr, int);
    Bool (*PrepareSolid)(PixmapPtr, int, Pixel, Pixel);
    void (*Solid)(PixmapPtr, int, int, int, int);
    void (*DoneSolid)(PixmapPtr);
    Bool (*DownloadFromScreen)(PixmapPtr, int, int, int, int, char *, int);
    Bool (*UploadToScreen)(PixmapPtr, int, int, int, int, char *, int);
    Bool (*PrepareCopy)(PixmapPtr, PixmapPtr, int, int, int, Pixel);
    void (*Copy)(PixmapPtr, int, int, int, int, int, int);
    void (*DoneCopy)(PixmapPtr);
    Bool (*CheckComposite)(int, struct _Picture *, struct _Picture *, struct _Picture *);
    Bool (*PrepareComposite)(int, struct _Picture *, struct _Picture *, struct _Picture *,
                             PixmapPtr, PixmapPtr, PixmapPtr);
    void (*Composite)(PixmapPtr, int, int, int, int, int, int, int, int);
    void (*DoneComposite)(PixmapPtr);
    int (*MarkSync)(ScreenPtr);
    void (*WaitMarker)(ScreenPtr, int);
} ExaDriverRec, *ExaDriverPtr;
ExaDriverPtr exaDriverAlloc(void);
Bool exaDriverInit(ScreenPtr screen, ExaDriverPtr driver);
void *exaGetPixmapDriverPrivate(PixmapPtr pixmap);

/* misync.h and misyncstr.h */
typedef struct _SyncFence SyncFence;
typedef void (*SyncScreenCreateFenceFunc)(ScreenPtr screen, SyncFence *fence, Bool triggered);
typedef struct _syncScreenFuncs {
    SyncScreenCreateFenceFunc CreateFence;
} SyncScreenFuncsRec, *SyncScreenFuncsPtr;
typedef void (*SyncFenceSetTriggeredFunc)(SyncFence *fence);
struct _SyncFence {
    ScreenPtr pScreen;
    struct {
        SyncFenceSetTriggeredFunc SetTriggered;
    } funcs;
};
SyncScreenFuncsPtr miSyncGetScreenFuncs(ScreenPtr screen);

/* fb.h and fbrop.h */
typedef uint32_t FbBits;
typedef int FbStride;
#define FB_SHIFT 5
#define FB_MASK ((1 << FB_SHIFT) - 1)
#define FB_ALLONES ((FbBits) - 1)
/* A fill as (target & and) ^ xor. The four bits of ALU are its results for source and target 1 1,
 * 1 0, 0 1 and 0 0. */
#define fbXor(alu, fg, pm) ((((alu) & 2 ? (fg) : 0u) | ((alu) & 8 ? ~(fg) : 0u)) & (pm))
#define fbAnd(alu, fg, pm)                                                                         \
    (fbXor(alu, fg, pm) ^ ((((alu) & 1 ? (fg) : 0u) | ((alu) & 4 ? ~(fg) : 0u)) & (pm)) ^ ~(pm))
int pixman_fill(uint32_t *bits, int stride, int bpp, int x, int y, int width, int height,
                uint32_t pixel);
void fbSolid(FbBits *dst, FbStride dstStride, int dstX, int bpp, int width, int height, FbBits and,
             FbBits xor);
void fbBlt(FbBits *src, FbStride srcStride, int srcX, FbBits *dst, FbStride dstStride, int dstX,
           int width, int height, int alu, FbBits pm, int bpp, Bool reverse, Bool upsidedown);
RegionPtr fbGetCompositeClip(GCPtr gc);
void fbPolyFillRect(DrawablePtr drawable, GCPtr gc, int n, xRectangle *rects);
void fbPolyPoint(DrawablePtr drawable, GCPtr gc, int mode, int n, DDXPointPtr points);
void fbPolyLine(DrawablePtr drawable, GCPtr gc, int mode, int n, DDXPointPtr points);
void fbPolySegment(DrawablePtr drawable, GCPtr gc, int n, xSegment *segments);

#endif

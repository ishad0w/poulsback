// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for the X server SDK headers poulsback_drv.c and poulsback_display.c add to the EXA
 * and DRI2 ones (xf86_OSproc.h, xf86platformBus.h, xf86Crtc.h, xf86Modes.h, dri3.h, micmap.h,
 * misyncshm.h, present.h; xf86Cursor.h, xf86DDC.h, xf86RandR12.h, xf86cmap.h, cursorstr.h,
 * inputstr.h, mipointrst.h, damage.h): the types, fields and constants they use and declarations of the
 * server functions they call, which a test defines. Values are X's where the driver passes them on. */
#ifndef XORG_DRV_MOCKS_H
#define XORG_DRV_MOCKS_H

#include "xorg_server_mocks.h"
#include <stddef.h>
#include <stdlib.h> /* the server headers bring it */

#define _X_EXPORT
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif
typedef uint8_t CARD8;
typedef uint16_t CARD16;
typedef uint64_t CARD64;
#define Success 0
#define BadAlloc 11
#define DirectColor 5
#define DynamicClass 1

void xf86DrvMsg(int scrnIndex, MessageType type, const char *format, ...);

/* os.h's notify fds */
#define X_NOTIFY_READ 1
typedef void (*NotifyFdProcPtr)(int fd, int ready, void *data);
Bool SetNotifyFd(int fd, NotifyFdProcPtr notify, int mask, void *data);
void RemoveNotifyFd(int fd);
void input_lock(void);
void input_unlock(void);
void *xnfcalloc(size_t count, size_t size);
void *xnfalloc(size_t size);
char *xnfstrdup(const char *s);
uint32_t GetTimeInMillis(void);

/* Options */
typedef enum { OPTV_NONE = 0, OPTV_STRING = 3 } OptionValueType;
typedef union {
    unsigned long num;
    const char *str;
} ValueUnion;
typedef struct {
    int token;
    const char *name;
    OptionValueType type;
    ValueUnion value;
    Bool found;
} OptionInfoRec;

/* Entities on the platform bus */
#define ODEV_ATTRIB_PATH 1
#define ODEV_ATTRIB_DRIVER 4
#define ODEV_ATTRIB_FD 6
#define XF86_PDEV_SERVER_FD 0x01
struct xf86_platform_device {
    int flags;
};
typedef struct {
    struct {
        union {
            struct xf86_platform_device *plat;
        } id;
    } location;
} EntityInfoRec, *EntityInfoPtr;
EntityInfoPtr xf86GetEntityInfo(int entity);
const char *xf86_get_platform_device_attrib(struct xf86_platform_device *dev, int attrib);
int xf86_get_platform_device_int_attrib(struct xf86_platform_device *dev, int attrib, int def);

/* PreInit's screen setup */
#define PROBE_DETECT 0x01
#define Support32bppFb 0x08
Bool xf86SetDepthBpp(ScrnInfoPtr scrn, int depth, int bpp, int fbbpp, int flags);
void xf86PrintDepthBpp(ScrnInfoPtr scrn);
Bool xf86SetWeight(ScrnInfoPtr scrn, rgb weight, rgb mask);
Bool xf86SetDefaultVisual(ScrnInfoPtr scrn, int visual);
Bool xf86SetGamma(ScrnInfoPtr scrn, Gamma gamma);
void xf86SetDpi(ScrnInfoPtr scrn, int x, int y);
void *xf86LoadSubModule(ScrnInfoPtr scrn, const char *name);

/* ScreenInit and the rest of the screen's life */
typedef struct _Visual {
    int class;
    int offsetRed, offsetGreen, offsetBlue;
    unsigned long redMask, greenMask, blueMask;
} VisualRec, *VisualPtr;
typedef void *RRProviderPtr;
void miClearVisualTypes(void);
Bool miSetVisualTypes(int depth, int visuals, int bitsPerRGB, int preferredVis);
int miGetDefaultVisualMask(int depth);
Bool miSetPixmapDepths(void);
Bool fbScreenInit(ScreenPtr screen, void *base, int x, int y, int dpix, int dpiy, int width,
                  int bpp);
Bool fbPictureInit(ScreenPtr screen, void *formats, int count);
void xf86SetBlackWhitePixels(ScreenPtr screen);
void xf86SetBackingStore(ScreenPtr screen);
void xf86SetSilkenMouse(ScreenPtr screen);
void *xf86GetPointerScreenFuncs(void);
void miDCInitialize(ScreenPtr screen, void *funcs);
Bool miCreateDefColormap(ScreenPtr screen);
Bool xf86SaveScreen(ScreenPtr screen, int mode);
Bool miSyncShmScreenInit(ScreenPtr screen);
Bool xf86SetDesiredModes(ScrnInfoPtr scrn);
void xf86_hide_cursors(ScrnInfoPtr scrn);

/* Modes, CRTCs and outputs (xf86Modes.h, xf86Crtc.h, xf86RandR12.h) */
typedef enum { MODE_OK = 0, MODE_MEM = 4, MODE_BAD = -2 } ModeStatus;
#define M_T_PREFERRED 0x08
#define M_T_DRIVER 0x40
typedef struct _DisplayModeRec {
    struct _DisplayModeRec *prev, *next;
    char *name;
    ModeStatus status;
    int type, Clock, HDisplay, HSyncStart, HSyncEnd, HTotal, HSkew;
    int VDisplay, VSyncStart, VSyncEnd, VTotal, VScan, Flags;
} DisplayModeRec;
void xf86SetModeCrtc(DisplayModePtr mode, int adjustFlags);
DisplayModePtr xf86ModesAdd(DisplayModePtr modes, DisplayModePtr add);
typedef unsigned short Rotation;
typedef enum { XF86DriverTransformNone = 0, XF86DriverTransformOutput = 1 } xf86DriverTransforms;
#define RR_Rotate_0 1
#define RR_Rotate_180 4
typedef struct _xf86Crtc xf86CrtcRec, *xf86CrtcPtr;
/* RandR's CRTC record: its devPrivate is the xf86 CRTC. */
typedef struct _RRCrtc {
    void *devPrivate;
} RRCrtcRec, *RRCrtcPtr;
typedef struct _xf86Output xf86OutputRec, *xf86OutputPtr;
typedef struct {
    void (*dpms)(xf86CrtcPtr, int);
    Bool (*set_mode_major)(xf86CrtcPtr, DisplayModePtr, Rotation, int, int);
    void (*set_cursor_position)(xf86CrtcPtr, int, int);
    Bool (*show_cursor_check)(xf86CrtcPtr);
    void (*hide_cursor)(xf86CrtcPtr);
    Bool (*load_cursor_argb_check)(xf86CrtcPtr, CARD32 *);
    void (*gamma_set)(xf86CrtcPtr, CARD16 *, CARD16 *, CARD16 *, int);
    void *(*shadow_allocate)(xf86CrtcPtr, int, int);
    PixmapPtr (*shadow_create)(xf86CrtcPtr, void *, int, int);
    void (*shadow_destroy)(xf86CrtcPtr, PixmapPtr, void *);
    void (*destroy)(xf86CrtcPtr);
} xf86CrtcFuncsRec;
struct _xf86Crtc {
    ScrnInfoPtr scrn;
    const xf86CrtcFuncsRec *funcs;
    Bool enabled, active;
    xf86DriverTransforms driverIsPerformingTransform;
    DisplayModeRec mode, desiredMode;
    Rotation rotation;
    int x, y, desiredX, desiredY;
    PixmapPtr rotatedPixmap;
    void *rotatedData;
    Bool transformPresent;
    CARD16 *gamma_red, *gamma_green, *gamma_blue;
    int gamma_size;
    void *driver_private;
    RRCrtcPtr randr_crtc;
};
typedef enum {
    XF86OutputStatusConnected,
    XF86OutputStatusDisconnected,
    XF86OutputStatusUnknown
} xf86OutputStatus;
/* RandR's output properties (randrstr.h, dix.h's atoms, X.h, Xatom.h's XA_ATOM comes from the
 * system header): an output property's value as a request sets it. */
typedef CARD32 Atom;
typedef int32_t INT32;
#define PropModeReplace 0
typedef struct _RROutput *RROutputPtr;
typedef struct {
    Atom type;
    short format;
    long size;
    void *data;
} RRPropertyValueRec, *RRPropertyValuePtr;
Atom MakeAtom(const char *name, unsigned len, Bool create);
int RRConfigureOutputProperty(RROutputPtr output, Atom property, Bool pending, Bool range,
                              Bool immutable, int num_values, const INT32 *values);
int RRChangeOutputProperty(RROutputPtr output, Atom property, Atom type, int format, int mode,
                           unsigned long len, const void *value, Bool sendevent, Bool pending);
typedef struct {
    void (*create_resources)(xf86OutputPtr);
    Bool (*set_property)(xf86OutputPtr, Atom, RRPropertyValuePtr);
    Bool (*get_property)(xf86OutputPtr, Atom);
    void (*dpms)(xf86OutputPtr, int);
    int (*mode_valid)(xf86OutputPtr, DisplayModePtr);
    xf86OutputStatus (*detect)(xf86OutputPtr);
    DisplayModePtr (*get_modes)(xf86OutputPtr);
    void (*destroy)(xf86OutputPtr);
} xf86OutputFuncsRec;
struct _xf86Output {
    ScrnInfoPtr scrn;
    const xf86OutputFuncsRec *funcs;
    xf86CrtcPtr crtc;
    uint32_t possible_crtcs;
    int mm_width, mm_height;
    Bool interlaceAllowed, doubleScanAllowed;
    void *driver_private;
    xf86OutputStatus status; /* its last probe's */
    RROutputPtr randr_output;
};
typedef struct {
    Bool (*resize)(ScrnInfoPtr, int, int);
} xf86CrtcConfigFuncsRec;
typedef struct {
    int num_output;
    xf86OutputPtr *output;
    int num_crtc;
    xf86CrtcPtr *crtc;
    void *options;
    int compat_output;
} xf86CrtcConfigRec, *xf86CrtcConfigPtr;
xf86CrtcConfigPtr XF86_CRTC_CONFIG_PTR(ScrnInfoPtr scrn);
void xf86CrtcConfigInit(ScrnInfoPtr scrn, const xf86CrtcConfigFuncsRec *funcs);
void xf86CrtcSetSizeRange(ScrnInfoPtr scrn, int minWidth, int minHeight, int maxWidth,
                          int maxHeight);
xf86CrtcPtr xf86CrtcCreate(ScrnInfoPtr scrn, const xf86CrtcFuncsRec *funcs);
xf86OutputPtr xf86OutputCreate(ScrnInfoPtr scrn, const xf86OutputFuncsRec *funcs, const char *name);
Bool xf86CrtcRotate(xf86CrtcPtr crtc);
xf86OutputPtr xf86CompatOutput(ScrnInfoPtr scrn);
Bool xf86SetSingleMode(ScrnInfoPtr scrn, DisplayModePtr desired, Rotation rotation);
Bool xf86CrtcScreenInit(ScreenPtr screen);
Bool xf86InitialConfiguration(ScrnInfoPtr scrn, Bool canGrow);
void xf86ProbeOutputModes(ScrnInfoPtr scrn, int maxX, int maxY);
void xf86CrtcSetScreenSubpixelOrder(ScreenPtr screen);
Bool xf86RandR12SetRotations(ScreenPtr screen, Rotation rotations);
Bool RRGetInfo(ScreenPtr screen, Bool force_query);
void RRTellChanged(ScreenPtr screen);
Bool xf86RandR12SetTransformSupport(ScreenPtr screen, Bool support);
void xf86DPMSSet(ScrnInfoPtr scrn, int mode, int flags);
Bool xf86DPMSInit(ScreenPtr screen, void (*set)(ScrnInfoPtr, int, int), int flags);
#define MONITOR_EDID_COMPLETE_RAWDATA 0x01
typedef struct {
    int flags;
} xf86Monitor, *xf86MonPtr;
xf86MonPtr xf86InterpretEDID(int scrnIndex, unsigned char *block);
void xf86OutputSetEDID(xf86OutputPtr output, xf86MonPtr edid);

/* The cursor and its sprite (xf86Cursor.h, cursorstr.h, inputstr.h, mipointrst.h, xf86cmap.h) */
#define HARDWARE_CURSOR_SOURCE_MASK_INTERLEAVE_64 0x00000800
#define HARDWARE_CURSOR_UPDATE_UNHIDDEN 0x00004000
#define HARDWARE_CURSOR_ARGB 0x00008000
Bool xf86_cursors_init(ScreenPtr screen, int max_width, int max_height, int flags);
void xf86_cursors_fini(ScreenPtr screen);
typedef struct {
    unsigned short width, height, xhot, yhot;
} CursorBits;
typedef struct {
    CursorBits *bits;
} CursorRec, *CursorPtr;
typedef struct {
    void *devPrivates;
} DeviceIntRec, *DeviceIntPtr;
typedef struct _miPointerSpriteFuncRec {
    Bool (*RealizeCursor)(DeviceIntPtr, ScreenPtr, CursorPtr);
    Bool (*UnrealizeCursor)(DeviceIntPtr, ScreenPtr, CursorPtr);
    void (*SetCursor)(DeviceIntPtr, ScreenPtr, CursorPtr, int, int);
    void (*MoveCursor)(DeviceIntPtr, ScreenPtr, int, int);
    Bool (*DeviceCursorInitialize)(DeviceIntPtr, ScreenPtr);
    void (*DeviceCursorCleanup)(DeviceIntPtr, ScreenPtr);
} miPointerSpriteFuncRec;
typedef struct {
    miPointerSpriteFuncPtr spriteFuncs;
} miPointerScreenRec, *miPointerScreenPtr;
extern void *miPointerScreenKey;
#define PRIVATE_DEVICE 4
void *dixLookupPrivate(void **privates, void *key);
void *dixLookupScreenPrivate(void **privates, DevScreenPrivateKeyRec *key, ScreenPtr screen);
Bool dixRegisterScreenPrivateKey(DevScreenPrivateKeyRec *key, ScreenPtr screen, int type,
                                 unsigned size);
#define CMAP_PALETTED_TRUECOLOR 0x0010
#define CMAP_RELOAD_ON_MODE_SWITCH 0x0020
Bool xf86HandleColormaps(ScreenPtr screen, int maxColors, int sigRGBbits, void *loadPalette,
                         void *setOverscan, unsigned int flags);

typedef struct {
    uint32_t version;
    PixmapPtr (*pixmap_from_fd)(ScreenPtr, int, CARD16, CARD16, CARD16, CARD8, CARD8);
    int (*fd_from_pixmap)(ScreenPtr, PixmapPtr, CARD16 *, CARD32 *);
    int (*open_client)(ClientPtr, ScreenPtr, RRProviderPtr, int *);
    PixmapPtr (*pixmap_from_fds)(ScreenPtr, CARD8, const int *, CARD16, CARD16, const CARD32 *,
                                 const CARD32 *, CARD8, CARD8, CARD64);
    int (*fds_from_pixmap)(ScreenPtr, PixmapPtr, int *, uint32_t *, uint32_t *, uint64_t *);
    int (*get_formats)(ScreenPtr, CARD32 *, CARD32 **);
    int (*get_modifiers)(ScreenPtr, uint32_t, uint32_t *, uint64_t **);
    int (*get_drawable_modifiers)(DrawablePtr, uint32_t, uint32_t *, uint64_t **);
} dri3_screen_info_rec;
Bool dri3_screen_init(ScreenPtr screen, const dri3_screen_info_rec *info);

/* The screen's damage (damage.h) */
typedef enum { DamageReportNone = 4 } DamageReportLevel;
typedef struct _damage *DamagePtr;
DamagePtr DamageCreate(void (*report)(DamagePtr, RegionPtr, void *),
                       void (*destroy)(DamagePtr, void *), DamageReportLevel level, Bool internal,
                       ScreenPtr screen, void *closure);
void DamageRegister(DrawablePtr drawable, DamagePtr damage);
void DamageUnregister(DamagePtr damage);
void DamageDestroy(DamagePtr damage);
RegionPtr DamageRegion(DamagePtr damage);
void DamageEmpty(DamagePtr damage);

/* The driver's registration */
typedef enum { GET_REQUIRED_HW_INTERFACES = 10, SUPPORTS_SERVER_FDS = 12 } xorgDriverFuncOp;
typedef CARD32 xorgHWFlags;
#define PCI_MATCH_ANY (~0U)
struct pci_id_match {
    uint32_t vendor_id, device_id, subvendor_id, subdevice_id, device_class, device_class_mask;
    intptr_t match_data;
};
#define PLATFORM_PROBE_GPU_SCREEN 1
typedef struct _DriverRec {
    int driverVersion;
    const char *driverName;
    void (*Identify)(int);
    const OptionInfoRec *(*AvailableOptions)(int, int);
    Bool (*driverFunc)(ScrnInfoPtr, xorgDriverFuncOp, void *);
    const struct pci_id_match *supported_devices;
    Bool (*platformProbe)(struct _DriverRec *, int, int, struct xf86_platform_device *, intptr_t);
} DriverRec, *DriverPtr;
ScrnInfoPtr xf86AllocateScreen(DriverPtr drv, int flags);
void xf86AddEntityToScreen(ScrnInfoPtr scrn, int entity);
#define HaveDriverFuncs 1
#define LDR_ONCEONLY 9
void xf86AddDriver(DriverPtr driver, void *module, int flags);

#define MODULEVENDORSTRING "test"
#define MODINFOSTRING1 0xef23fdc5
#define MODINFOSTRING2 0x10dc023a
#define XORG_VERSION_CURRENT 0
#define ABI_CLASS_VIDEODRV "X.Org Video Driver"
#define ABI_VIDEODRV_VERSION 0
#define MOD_CLASS_VIDEODRV "X.Org Video Driver"
typedef struct {
    const char *modname, *vendor;
    CARD32 _modinfo1_, _modinfo2_, xf86version;
    CARD8 majorversion, minorversion;
    CARD16 patchlevel;
    const char *abiclass;
    CARD32 abiversion;
    const char *moduleclass;
    CARD32 checksum[4];
} XF86ModuleVersionInfo;
typedef struct {
    XF86ModuleVersionInfo *vers;
    void *(*setup)(void *, void *, int *, int *);
    void (*teardown)(void *);
} XF86ModuleData;

#endif

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_DRV_H
#define POULSBACK_DRV_H

#include "server/compat.h"
#include "list.h"
#include "mipointer.h"
#include "poulsback_bo_cache.h"
#include "poulsback_handles.h"
#include "sgx535_use_encode.h"
#include <errno.h>
#include <stdint.h>
#include <sys/types.h>
#include <xf86drmMode.h>

#define POULSBACK_NAME "poulsback"
#define POULSBACK_CURSOR_SIZE 64
/* The kernel maps a typed framebuffer id into one pipe only (-EXDEV on another), so X makes one id
 * per pipe, indexed by the CRTC's pipe. */
#define POULSBACK_PIPES 2

/* 0 is never one of them. */
static inline Bool poulsback_fb_is(const uint32_t *fb, uint32_t id)
{
    for (int i = 0; id && i < POULSBACK_PIPES; i++)
        if (fb[i] == id)
            return TRUE;
    return FALSE;
}

static inline Bool poulsback_fb_any(const uint32_t *fb)
{
    for (int i = 0; i < POULSBACK_PIPES; i++)
        if (fb[i])
            return TRUE;
    return FALSE;
}

/* EXA's driver private: a pixmap's storage, either system memory (sys) or a BO in X's file with a
 * persistent CPU mapping (docs/internals/xorg.md#pixmap-storage). fd is the BO's dma-buf, whose
 * fences a CPU access waits for: held by a DRI3 import and an exported BO for good, by X's own BO
 * only while a GPU job of X's names it. pending: such a job is not known to be done; queued: X's
 * open 2D job names the BO. */
struct poulsback_pixmap {
    void *sys;
    void *map;
    size_t size;
    int fd;
    uint32_t handle, flags, bo_class;
    uint64_t gpu_va;
    /* One per pipe, made at the first flip there; in pb->scanouts while any lasts. */
    uint32_t fb[POULSBACK_PIPES];
    struct xorg_list scanout;
    Bool fb_refused, front, shared, pending, queued;
    /* X's own pixmap, in scanout memory for flips until poulsback_exa_demote_scanout. */
    Bool promoted;
    /* Pixels of a client's buffer (a DRI3 import) reached it, last at client_ms. Only a pixmap
     * marked within POULSBACK_CLIENT_PIXELS_MS is promoted, so a desktop without GL clients keeps
     * its root buffers WB. */
    Bool client_pixels;
    uint32_t client_ms;
    /* Its GEM handle is in pb->handles. */
    Bool listed;
    /* A VA surface's NV12 framebuffer for the overlay plane (0: none), the width, height, pitch and
     * chroma offset it was made for, and its place in the overlay adaptor's list. */
    uint32_t overlay_fb, overlay_layout[4];
    struct xorg_list overlay;
    /* Bumped by every write X makes: a staged GetImage copy of an older generation is stale. */
    uint32_t generation;
    /* A solid fill not drawn yet: every pixel of fill_area reads as fill_pixel until
     * poulsback_exa_settle. Never on a BO that a job names, a client can reach or a CRTC can
     * show. */
    Bool fill_pending;
    uint32_t fill_pixel;
    BoxRec fill_area;
    /* Every pixel's alpha is 0xff while generation is opaque_generation. */
    Bool opaque;
    uint32_t opaque_generation;
};

/* Whether ERR refuses a pixmap's scanout BO or framebuffer for good. ENOSPC and ENOMEM pass as BOs
 * retire, so a later flip check asks again. */
static inline Bool poulsback_scanout_refusal(int err)
{
    return err != ENOSPC && err != ENOMEM;
}

/* A SCANOUT BO (WC, 2D class) with its CPU map. */
struct poulsback_front {
    uint32_t fb[POULSBACK_PIPES], handle, pitch;
    uint64_t gpu_va;
    void *map;
    size_t size;
};

/* A front of an extended CRTC's mode size and the pixmap over it that the screen's damage is copied
 * into, made once the screen has its own. At CloseScreen the pixmap's record can no longer be
 * looked up, so priv holds it. */
struct poulsback_shadow {
    struct poulsback_front front;
    /* The screen position is the one whose pixels the shadow holds. */
    int width, height, x, y;
    PixmapPtr pixmap;
    struct poulsback_pixmap *priv;
};

/* EXA's copies that the driver takes. */
enum poulsback_copies {
    POULSBACK_COPIES_EQUAL,    /* between equal depths */
    POULSBACK_COPIES_NONE,     /* none: EXA composites instead */
    POULSBACK_COPIES_NARROWER, /* and from depth 32 into 24: the composite is a copy */
};

struct poulsback {
    /* server_fd: the server opened the card node (under logind or seatd) and closes it. */
    int fd;
    Bool server_fd;
    char *card_node, *render_node;
    /* kept: a front a resize replaced while a CRTC still showed it. */
    int width, height;
    struct poulsback_front front, kept;
    struct poulsback_handles handles;
    struct poulsback_bo_cache bo_cache;
    /* Pixmaps with a KMS framebuffer. Those left at CloseScreen stay in it without one too, until
     * their BOs go there. */
    struct xorg_list scanouts;
    /* The screen's, while a CRTC is extended. */
    struct _damage *damage;
    /* The one output X's initial configuration may use when the outputs cannot show one screen in
     * clone. */
    void *initial_output;
    /* card: the device number the kernel's uevents name. */
    int uevent_fd;
    Bool uevents;
    dev_t card;
    unsigned long hotplugs;
    /* X's software cursor: the wrapped sprite functions and how many devices show one now. */
    miPointerSpriteFuncPtr sprite_funcs;
    DevScreenPrivateKeyRec sprite_key;
    int sprites_visible;
    /* The one flip group in flight, one flip per CRTC that shows the screen
     * (docs/internals/xorg.md#flip-sequence). pending and back have one bit per pipe; a pipe in
     * back flips to its home framebuffer at its event. The events carry serial << 1 | pipe. orphan:
     * a client's pixmap that a partly refused flip left on a pipe, referenced until no CRTC of the
     * group shows one of orphan_fb. next, held: the pixmaps of Present's flip in flight and of its
     * last one done, referenced beside Present, which drops its own at CloseScreen when the event
     * that replaces the pixmap was never read. */
    struct xorg_list vblanks;
    uint32_t vblank_serial;
    struct {
        void *ref, *crtc[POULSBACK_PIPES]; /* xf86CrtcPtr */
        uint64_t event_id, ust, msc;
        uint32_t serial, fb[POULSBACK_PIPES], orphan_fb[POULSBACK_PIPES];
        unsigned int pending, back;
        Bool notify, ref_done, unflip;
        PixmapPtr orphan, next, held;
    } flip;
    unsigned long flips, unflips, flips_refused;
    /* check_flip calls, and the first failing reason of each */
    unsigned long flip_checks, flip_rej[16];
    uint64_t addfb_logged; /* bit errno & 63: that AddFB refusal is logged */
    void *exa;
    struct poulsback_render *render;
    struct poulsback_video *video;
    /* context is made at the first 2D job; context_syncobj takes its job snapshot
     * (poulsback_exa_jobs_failed). */
    uint32_t context, context_syncobj;
    Bool accel;
    enum sgx_use_core core; /* the GPU's: Render's programs are for it */
    /* The GPU has a 2D core. Without one the 3D core copies and fills (poulsback_exa_flush). */
    Bool twod;
    /* SUBMIT_2D takes turned copies and Overs (POULSBACK_BO_FEATURE_2D_TURN, _2D_OVER);
     * never without a 2D core. */
    Bool twod_turn, twod_over;
    /* The GPU's loss (lost) outlives a generation: 2D stays off, and a regeneration keeps the
     * fronts for the next one (keep_front), since the lost device refuses a new BO_CREATE. */
    Bool lost, keep_front;
    /* CloseScreen has begun: X has freed EXA's privates, so no pixmap of X's can be destroyed. */
    Bool closing;
    /* errno of the last refused mode set. After the GPU's loss, anything but EBUSY on the way back
     * to the front is a display failure, and X stops (poulsback_present.c). */
    int mode_error;
    CloseScreenProcPtr close_screen;
    CreateScreenResourcesProcPtr create_screen_resources;
    ScreenBlockHandlerProcPtr block_handler;
    CreateGCProcPtr create_gc;
    CopyWindowProcPtr copy_window;
    void (*fb_trapezoids)(void);
    void (*fb_triangles)(void);
    /* What PrepareCopy admits: more or less while EXA runs a composite (poulsback_render.c). */
    enum poulsback_copies copies;
};

/* X's own legacy framebuffer, for a CRTC whose console framebuffer X's typed ones cannot replace: a
 * gma500 dumb buffer, never drawn. */
struct poulsback_carrier {
    uint32_t handle, fb;
    int width, height;
};

/* An xf86 CRTC's driver_private. index is the pipe; initial_* is what the CRTC showed before X;
 * front is the framebuffer X's last mode set showed and shown the current one (0: not known, as on
 * another VT); off is DPMS; msc extends the kernel's 32-bit vblank sequence. */
struct poulsback_crtc {
    uint32_t id, index, initial_fb, front, shown;
    int initial_width, initial_height;
    uint32_t initial_pitch;
    drmModeModeInfo initial_mode;
    /* console_xrgb: the console's framebuffer is 32-bit (gma500's fbdev uses 16 bits when 32 do not
     * fit stolen memory). home: the legacy framebuffer X's typed ones replace here, the console's
     * or the carrier's. */
    Bool console_xrgb;
    struct poulsback_carrier carrier;
    uint32_t home;
    /* Read at PreInit, put back when X leaves. */
    uint16_t console_gamma[3][256];
    int console_gamma_size;
    Bool off, cursor_up, msc_valid;
    int cursor_x, cursor_y;
    /* The CRTC's 64 x 64 ARGB image, a gma500 dumb buffer of its own: X turns the image per CRTC.
     * Poulsbo copies it at SetCursor; Oak Trail scans the buffer itself. */
    uint32_t cursor_handle;
    uint32_t *cursor;
    uint32_t msc_last;
    uint64_t msc;
    /* The primary plane, when the kernel can turn it by 180 degrees (Oak Trail's pipe A,
     * HW-GMA600-009); else 0. */
    uint32_t plane, rotation_prop;
    /* RandR's 180-degree rotation without the plane's turn: the shadow the CRTC shows, which the
     * server redraws from the screen. Present does not flip then. */
    struct poulsback_front rotated;
    /* The shadow's pixmap record, for CloseScreen. */
    struct poulsback_pixmap *shadow;
    /* The shadow while extended (at an offset, or in another size than the screen's). Present does
     * not flip then. */
    struct poulsback_shadow ext;
    /* Extended at 0,0 where alias_admitted: framebuffers of the mode's size over the screen's
     * front, shown in place of a shadow. The BO is the front's. */
    struct poulsback_front alias;
    /* RandR turned the CRTC off and X did so in the kernel: it is turned off again if the console's
     * restore lights it. */
    Bool turned_off;
};

static inline struct poulsback *pb_of(ScrnInfoPtr scrn)
{
    return scrn->driverPrivate;
}

/* poulsback_display.c */
Bool poulsback_display_pre_init(ScrnInfoPtr scrn, struct poulsback *pb);
Bool poulsback_display_screen_init(ScreenPtr screen, struct poulsback *pb);
/* Before the front goes: each CRTC back to what it showed before X. */
void poulsback_display_close_screen(ScreenPtr screen, struct poulsback *pb);
/* What each CRTC shows is not known from here on. */
void poulsback_display_leave_vt(ScrnInfoPtr scrn);
/* After X's mode sets: turns the CRTCs RandR has off off again in the kernel. */
void poulsback_display_enter_vt(ScrnInfoPtr scrn);
/* VidMode's mode switch: MODE on every enabled CRTC, which it leaves unrotated. The screen keeps its size, so a
 * smaller mode extends the CRTC. */
Bool poulsback_display_switch_mode(ScrnInfoPtr scrn, DisplayModePtr mode);
/* VidMode's viewport, on the compat output's CRTC. */
void poulsback_display_adjust_frame(ScrnInfoPtr scrn, int x, int y);
void poulsback_display_restore_console_gamma(ScrnInfoPtr scrn);
/* The framebuffer CRTC (xf86CrtcPtr) shows with nothing flipped: the front's, its alias's or its
 * shadow's. */
uint32_t poulsback_display_home_fb(void *crtc);
/* Before X sleeps and before its 2D job is submitted: the screen's damage into the extended CRTCs'
 * shadows. */
void poulsback_display_copy_extended(ScreenPtr screen);

/* A row the 2D core, Render and Mesa's linear layout all take. */
uint32_t poulsback_front_pitch(int width);
/* Makes no framebuffer; leaves nothing on failure. */
Bool poulsback_front_create(struct poulsback *pb, int width, int height,
                            struct poulsback_front *front);
/* The front's framebuffer for PIPE, made if it has none. */
Bool poulsback_front_add_fb(struct poulsback *pb, int width, int height,
                            struct poulsback_front *front, uint32_t pipe);
void poulsback_front_release(struct poulsback *pb, struct poulsback_front *front);

/* The framebuffer of PIXMAP for CRTC's (xf86CrtcPtr) pipe, made at the first flip there; 0 when the
 * CRTC cannot show it. May move X's own pixmap into or out of scanout memory. */
uint32_t poulsback_pixmap_scanout(void *crtc, PixmapPtr pixmap);

/* A mapped 2D-class BO of at least SIZE bytes for one of X's own pixmaps, from BO_CREATE FLAGS
 * (NO_WAIT is not kept in priv->flags). A WB one may come from the BO cache. */
Bool poulsback_pixmap_create_bo(struct poulsback *pb, struct poulsback_pixmap *priv, size_t size,
                                uint32_t flags);

/* Its framebuffers, dma-buf and handle reference go too. */
void poulsback_pixmap_release_bo(struct poulsback *pb, struct poulsback_pixmap *priv);

/* A destroyed pixmap's BO, into the BO cache or released. */
void poulsback_pixmap_recycle_bo(struct poulsback *pb, struct poulsback_pixmap *priv);

/* poulsback_exa.c. Init comes after fbScreenInit and fbPictureInit; close_screen submits the open
 * job; free runs after the screen's CloseScreen. */
Bool poulsback_exa_init(ScreenPtr screen, struct poulsback *pb);
/* After miSyncShmScreenInit, once a server generation: no fence triggers before the open job is
 * submitted. */
void poulsback_exa_sync_init(ScreenPtr screen);
/* Submits X's open 2D job. Present calls it before a copied pixmap is idle. */
void poulsback_exa_flush(struct poulsback *pb);
/* Moves X's own WB pixmap to scanout memory; the caller has checked that its geometry is the
 * front's. FALSE leaves it as it was. */
Bool poulsback_exa_promote_scanout(struct poulsback *pb, PixmapPtr pixmap);
/* How long a client's pixels keep a pixmap promoted. */
#define POULSBACK_CLIENT_PIXELS_MS 2000u
uint32_t poulsback_exa_now_ms(void);
void poulsback_exa_pass_client_pixels(PixmapPtr src, PixmapPtr dst, uint32_t now);
Bool poulsback_exa_client_pixels(const struct poulsback_pixmap *priv, uint32_t now);
Bool poulsback_exa_demote_scanout(struct poulsback *pb, PixmapPtr pixmap, uint32_t now);
/* The screen pixmap over pb's front, at the screen's size. */
Bool poulsback_exa_set_front(ScreenPtr screen, struct poulsback *pb);
/* A pixmap over a front's BO, which stays the front's. */
Bool poulsback_exa_wrap_front(ScreenPtr screen, PixmapPtr pixmap,
                              const struct poulsback_front *front, int width, int height);
void poulsback_exa_free_wrapped(ScreenPtr screen, struct poulsback_pixmap *priv);
void poulsback_exa_close_screen(ScreenPtr screen, struct poulsback *pb);
void poulsback_exa_free(struct poulsback *pb);
/* CPU access for one fb call inside a GPU operation. The caller restores the returned hidden
 * pointer after it. */
void *poulsback_exa_cpu_access(PixmapPtr pixmap, Bool write);
void *poulsback_exa_expose(PixmapPtr pixmap);
/* Draws the pixmap's postponed fill: before anything reads the BO, writes a part of it or hands it
 * out. drop_fill forgets the fill instead: the caller is about to write every pixel and reads
 * none. */
void poulsback_exa_settle(PixmapPtr pixmap);
void poulsback_exa_drop_fill(PixmapPtr pixmap);
/* The same except inside BOX (pixmap coordinates), every pixel of which the caller is about to
 * write, reading none. */
void poulsback_exa_settle_outside(PixmapPtr pixmap, const BoxRec *box);
/* Draws the whole of DST on the CPU from SRC's columns from SX, its row 0 from SRC's row TOP and
 * the next ones below it, or above it when FLIPPED. SET_ALPHA makes every pixel opaque. FALSE,
 * nothing done, when the CPU should not copy between the two or the copy is too small to gain. */
Bool poulsback_exa_copy_whole(PixmapPtr src, PixmapPtr dst, int sx, int top, Bool flipped,
                              Bool set_alpha);
Bool poulsback_exa_opaque(PixmapPtr pixmap);
/* Draws REGION (DST's coordinates) from SRC's pixels DX, DY to the left and above. FALSE as
 * poulsback_exa_copy_whole. */
Bool poulsback_exa_copy_region(PixmapPtr src, PixmapPtr dst, RegionPtr region, int dx, int dy);
/* After the GPU's loss: 2D off, and the desktop repaints. */
void poulsback_exa_lost(struct poulsback *, int error);
/* Gives PRIV's BO the dma-buf its CPU accesses wait on, before a GPU job of X's names it. 0, or an
 * errno, and then the job must not be submitted. */
int poulsback_exa_export(struct poulsback *pb, struct poulsback_pixmap *priv);
/* No job of X's is left on PRIV's BO: X's own BO gives back its dma-buf. */
void poulsback_exa_idle(struct poulsback_pixmap *priv);
/* TRUE after a failed job of X's 2D context; poulsback_exa_lost has run then. */
Bool poulsback_exa_jobs_failed(struct poulsback *pb);
/* Through PRIV or another pixmap of the same GEM handle. */
Bool poulsback_exa_queued(const struct poulsback_pixmap *priv);
/* Whether X's 2D jobs copy to and from PIXMAP, and one such copy, submitted at once outside EXA's
 * operations. FALSE, nothing done, where they cannot. */
Bool poulsback_exa_copies(PixmapPtr pixmap);
Bool poulsback_exa_copy(struct poulsback *pb, PixmapPtr src, PixmapPtr dst, int sx, int sy, int dx,
                        int dy, int w, int h);
/* Whether SRC and DST have two different BOs that the 2D core copies between, as an Over and a turned
 * copy need. The kernel's features and the formats are the caller's to check. */
Bool poulsback_exa_transfers(const struct poulsback *pb, PixmapPtr src, PixmapPtr dst);
/* Such an operation (KIND and turn FLAGS as SUBMIT_2D's) onto BOX from SRC's (SX, SY), in X's open
 * job, in strips of rows that the kernel takes. */
void poulsback_exa_transfer(struct poulsback *pb, PixmapPtr src, PixmapPtr dst, uint32_t kind,
                            uint32_t flags, const BoxRec *box, int sx, int sy);

/* poulsback_dri2.c. PreInit names the GLX vendor library in the screen's options. */
void poulsback_dri2_pre_init(ScrnInfoPtr scrn);
Bool poulsback_dri2_screen_init(ScreenPtr screen, struct poulsback *pb);

/* poulsback_present.c */
Bool poulsback_present_screen_init(ScreenPtr screen, struct poulsback *pb);
void poulsback_present_close_screen(struct poulsback *pb);
/* Before a mode set: waits for the flip group in flight. FALSE: an event did not come. */
Bool poulsback_present_settle(struct poulsback *pb);
/* After a mode set or a CRTC turned off: an unflip completes once every enabled CRTC shows the
 * front. */
void poulsback_present_display_change(struct poulsback *pb);

#endif

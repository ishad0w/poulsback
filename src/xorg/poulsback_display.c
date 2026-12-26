// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/*
 * Parts follow xf86-video-modesetting's drmmode_display.c, which carries:
 *
 * Copyright © 2007 Red Hat, Inc.
 * Copyright © 2019 NVIDIA CORPORATION
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/* The KMS display: xf86Crtc/RandR 1.2 over the legacy KMS ioctls
 * (docs/internals/xorg.md#randr-and-kms-ownership).
 *
 * No request names an unlit CRTC but GetCrtc and a SetCrtc with a mode: a disabled pipe's registers
 * hang the machine (HW-DISP-001). A typed framebuffer (X's fronts, shadows and flipped pixmaps)
 * replaces a legacy one in the pipe's mode, so a new mode goes through that legacy framebuffer
 * (crtc_home, set_mode). */
#include "poulsback_display.h"
#include "poulsback_video.h"
#include "../../include/uapi/poulsback/poulsback_bo_uapi.h"
#include "../../include/uapi/poulsback/poulsback_exec_uapi.h"
#include "cursorstr.h"
#include "damage.h"
#include "dix.h"
#include "exa.h"
#include "gcstruct.h"
#include "inputstr.h"
#include "mipointrst.h"
#include "xf86Crtc.h"
#include "xf86Cursor.h"
#include "xf86DDC.h"
#include "xf86Modes.h"
#include "xf86RandR12.h"
#include "xf86cmap.h"
#include <X11/Xatom.h>
#include <X11/extensions/dpmsconst.h>
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* Whether a front (the screen's, or a CRTC's shadow) can be a 2D surface in one SCANOUT BO. */
static Bool front_fits(int width, int height)
{
    return width <= (int)POULSBACK_2D_MAX_WIDTH_32BPP && height <= (int)POULSBACK_2D_MAX_DIM &&
           (uint64_t)poulsback_front_pitch(width) * (uint32_t)height <=
               POULSBACK_BO_SCANOUT_MAX_BYTES;
}

struct output_private {
    uint32_t id, dpms;
    drmModeConnectorPtr connector;
    drmModePropertyBlobPtr edid;
    /* The kernel's "scaling mode" property (0: none offered) and the values the output offers. */
    uint32_t scaling;
    Atom scaling_atom;
    int scaling_count;
    Atom scaling_names[4];
    uint64_t scaling_values[4];
};

static const char *const output_names[] = {
    "None", "VGA", "DVI-I", "DVI-D",  "DVI-A", "Composite", "SVIDEO",  "LVDS", "Component",
    "DIN",  "DP",  "HDMI",  "HDMI-B", "TV",    "eDP",       "Virtual", "DSI",  "DPI",
};

static void mode_from_kernel(ScrnInfoPtr scrn, const drmModeModeInfo *k, DisplayModePtr m)
{
    memset(m, 0, sizeof(*m));
    m->status = MODE_OK;
    m->Clock = (int)k->clock;
    m->HDisplay = k->hdisplay;
    m->HSyncStart = k->hsync_start;
    m->HSyncEnd = k->hsync_end;
    m->HTotal = k->htotal;
    m->HSkew = k->hskew;
    m->VDisplay = k->vdisplay;
    m->VSyncStart = k->vsync_start;
    m->VSyncEnd = k->vsync_end;
    m->VTotal = k->vtotal;
    m->VScan = k->vscan;
    m->Flags = (int)k->flags;
    m->name = strdup(k->name);
    if (k->type & DRM_MODE_TYPE_DRIVER)
        m->type = M_T_DRIVER;
    if (k->type & DRM_MODE_TYPE_PREFERRED)
        m->type |= M_T_PREFERRED;
    xf86SetModeCrtc(m, scrn->adjustFlags);
}

/* As the kernel's drm_mode_equal compares: a set_config with equal ones keeps the pipe's mode. The
 * memcmp covers clock to vscan, which are packed. */
static Bool same_timings(const drmModeModeInfo *a, const drmModeModeInfo *b)
{
    return !memcmp(a, b, offsetof(drmModeModeInfo, vrefresh)) && a->flags == b->flags;
}

static void mode_to_kernel(const DisplayModeRec *m, drmModeModeInfo *k)
{
    memset(k, 0, sizeof(*k));
    k->clock = (uint32_t)m->Clock;
    k->hdisplay = (uint16_t)m->HDisplay;
    k->hsync_start = (uint16_t)m->HSyncStart;
    k->hsync_end = (uint16_t)m->HSyncEnd;
    k->htotal = (uint16_t)m->HTotal;
    k->hskew = (uint16_t)m->HSkew;
    k->vdisplay = (uint16_t)m->VDisplay;
    k->vsync_start = (uint16_t)m->VSyncStart;
    k->vsync_end = (uint16_t)m->VSyncEnd;
    k->vtotal = (uint16_t)m->VTotal;
    k->vscan = (uint16_t)m->VScan;
    k->flags = (uint32_t)m->Flags;
    if (m->name)
        strncpy(k->name, m->name, DRM_DISPLAY_MODE_LEN - 1);
}

/* While the outputs are off the ramp waits in crtc->gamma_*, for output_dpms. */
static void crtc_gamma_set(xf86CrtcPtr crtc, CARD16 *red, CARD16 *green, CARD16 *blue, int size)
{
    struct poulsback_crtc *c = crtc->driver_private;
    if (!c->off)
        drmModeCrtcSetGamma(pb_of(crtc->scrn)->fd, c->id, (uint32_t)size, red, green, blue);
}

/* The connectors of the outputs on CRTC, at most 8. */
static int crtc_connectors(xf86CrtcPtr crtc, uint32_t *connectors)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    int n = 0;
    for (int i = 0; i < config->num_output && n < 8; i++)
        if (config->output[i]->crtc == crtc)
            connectors[n++] = ((struct output_private *)config->output[i]->driver_private)->id;
    return n;
}

/* The connectors the kernel routes to C, at most 8, without a probe. */
static int kernel_connectors(struct poulsback *pb, const struct poulsback_crtc *c,
                             uint32_t *connectors)
{
    drmModeResPtr res = drmModeGetResources(pb->fd);
    int n = 0;
    for (int i = 0; res && i < res->count_connectors && n < 8; i++) {
        drmModeConnectorPtr k = drmModeGetConnectorCurrent(pb->fd, res->connectors[i]);
        drmModeEncoderPtr e = k && k->encoder_id ? drmModeGetEncoder(pb->fd, k->encoder_id) : NULL;
        if (e && e->crtc_id == c->id)
            connectors[n++] = k->connector_id;
        drmModeFreeEncoder(e);
        drmModeFreeConnector(k);
    }
    drmModeFreeResources(res);
    return n;
}

#ifndef DRM_MODE_ROTATE_180
#define DRM_MODE_ROTATE_0 (1 << 0)
#define DRM_MODE_ROTATE_180 (1 << 2)
#endif

/* The plane's rotation as the kernel holds it now: the console's restore turns it upright behind
 * X's back (drm_client_modeset.c). */
static uint64_t plane_rotation(struct poulsback *pb, const struct poulsback_crtc *c)
{
    drmModeObjectPropertiesPtr props =
        drmModeObjectGetProperties(pb->fd, c->plane, DRM_MODE_OBJECT_PLANE);
    uint64_t rotation = DRM_MODE_ROTATE_0;
    for (uint32_t i = 0; props && i < props->count_props; i++)
        if (props->props[i] == c->rotation_prop)
            rotation = props->prop_values[i];
    drmModeFreeObjectProperties(props);
    return rotation;
}

/* 20 ms, whole although X's SIGALRM and SIGUSR1 cut a sleep short; errno stays the caller's. */
static void retry_pause(void)
{
    const int err = errno;
    struct timespec left = {.tv_sec = 0, .tv_nsec = 20 * 1000 * 1000};
    while (nanosleep(&left, &left) && errno == EINTR)
        ;
    errno = err;
}

/* Turns C's plane by 180 degrees (ON) or upright; FALSE with errno. The kernel turns typed
 * framebuffers only, so the plane goes upright before the console's is shown (set_crtc). EBUSY is a
 * flip still running, which ends within a frame or two. */
static Bool plane_turn(struct poulsback *pb, const struct poulsback_crtc *c, Bool on)
{
    uint64_t want = on ? DRM_MODE_ROTATE_180 : DRM_MODE_ROTATE_0;
    int ret = 0;
    if (!c->rotation_prop) {
        errno = EINVAL;
        return !on;
    }
    for (int tries = 0; tries < 5 && plane_rotation(pb, c) != want; tries++) {
        ret = drmModeObjectSetProperty(pb->fd, c->plane, DRM_MODE_OBJECT_PLANE, c->rotation_prop,
                                       want);
        if (!ret || errno != EBUSY)
            break;
        retry_pause();
    }
    return !ret;
}

/* SetCrtc (FB 0: the CRTC off). EBUSY is a flip or a typed owner's retirement still running: both
 * end within a frame or two. */
static int set_crtc(struct poulsback *pb, const struct poulsback_crtc *c, uint32_t fb,
                    uint32_t *connectors, int n, drmModeModeInfo *mode)
{
    int ret = -1;
    if (fb && (fb == c->initial_fb || fb == c->carrier.fb) && !plane_turn(pb, c, FALSE))
        return -1;
    for (int tries = 0; tries < 15; tries++) {
        ret = drmModeSetCrtc(pb->fd, c->id, fb, 0, 0, connectors, n, mode);
        if (!ret || errno != EBUSY || tries == 14)
            break;
        retry_pause();
    }
    return ret;
}

/* Whether a CRTC may still show one of FRONT's framebuffers, through its alias too. */
static Bool front_shown(ScrnInfoPtr scrn, const struct poulsback_front *front)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    for (int i = 0; i < config->num_crtc; i++) {
        const struct poulsback_crtc *c = config->crtc[i]->driver_private;
        if (poulsback_fb_is(front->fb, c->shown) || poulsback_fb_is(front->fb, c->front) ||
            (c->alias.handle == front->handle &&
             (poulsback_fb_is(c->alias.fb, c->shown) || poulsback_fb_is(c->alias.fb, c->front))))
            return TRUE;
    }
    return FALSE;
}

static void remove_fb(struct poulsback *pb, uint32_t *fb)
{
    if (*fb)
        drmModeRmFB(pb->fd, *fb);
    *fb = 0;
}

/* The BO stays the front's. */
static void alias_release(struct poulsback *pb, struct poulsback_front *alias)
{
    for (uint32_t pipe = 0; pipe < POULSBACK_PIPES; pipe++)
        remove_fb(pb, &alias->fb[pipe]);
    *alias = (struct poulsback_front){0};
}

/* Removes every framebuffer X made for PIPE: the pipe's owner finishes, as a legacy mode change
 * needs, only with no typed image mapped (docs/internals/kernel/display.md). The other pipe's stay,
 * so its CRTC keeps its image. The next mode set and flip make them again. A pixmap still listed at
 * CloseScreen stays listed for the release of its BO. */
static void drop_scanouts(ScrnInfoPtr scrn, uint32_t pipe)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_pixmap *priv, *next;
    xorg_list_for_each_entry_safe(priv, next, &pb->scanouts, scanout)
    {
        remove_fb(pb, &priv->fb[pipe]);
        if (!pb->closing && !poulsback_fb_any(priv->fb))
            xorg_list_del(&priv->scanout);
    }
    remove_fb(pb, &pb->front.fb[pipe]);
    remove_fb(pb, &pb->kept.fb[pipe]);
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr crtc = config->crtc[i];
        struct poulsback_crtc *c = crtc->driver_private;
        if (c->index != pipe)
            continue;
        if (!crtc->rotatedData && !crtc->rotatedPixmap)
            poulsback_front_release(pb, &c->rotated);
        else
            remove_fb(pb, &c->rotated.fb[pipe]);
        remove_fb(pb, &c->ext.front.fb[pipe]);
        remove_fb(pb, &c->alias.fb[pipe]);
        c->front = c->shown = 0;
    }
    if (pb->kept.handle && !front_shown(scrn, &pb->kept))
        poulsback_front_release(pb, &pb->kept);
}

static void carrier_release(struct poulsback *pb, struct poulsback_carrier *x)
{
    struct drm_mode_destroy_dumb destroy = {.handle = x->handle};
    if (x->fb)
        drmModeRmFB(pb->fd, x->fb);
    if (x->handle)
        drmIoctl(pb->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    *x = (struct poulsback_carrier){0};
}

/* Whether the console's framebuffer can be C's legacy one in a mode of WIDTH x HEIGHT. */
static Bool console_home(const struct poulsback_crtc *c, int width, int height)
{
    return c->initial_fb && c->console_xrgb && width <= c->initial_width &&
           height <= c->initial_height;
}

/* The legacy framebuffer C shows mode K on, which X's typed framebuffers replace: the console's
 * when it is 32-bit XRGB and covers K, else X's carrier, made into *MADE when C has none that
 * large. FALSE with errno. */
static Bool crtc_home(ScrnInfoPtr scrn, const struct poulsback_crtc *c, const drmModeModeInfo *k,
                      uint32_t *home, struct poulsback_carrier *made)
{
    struct poulsback *pb = pb_of(scrn);
    struct drm_mode_create_dumb create = {.width = k->hdisplay, .height = k->vdisplay, .bpp = 32};
    if (console_home(c, k->hdisplay, k->vdisplay)) {
        *home = c->initial_fb;
        return TRUE;
    }
    if (c->carrier.fb && k->hdisplay <= c->carrier.width && k->vdisplay <= c->carrier.height) {
        *home = c->carrier.fb;
        return TRUE;
    }
    if (drmIoctl(pb->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create))
        return FALSE;
    made->handle = create.handle;
    made->width = k->hdisplay;
    made->height = k->vdisplay;
    if (drmModeAddFB(pb->fd, k->hdisplay, k->vdisplay, 24, 32, create.pitch, create.handle,
                     &made->fb)) {
        int error = errno;
        carrier_release(pb, made);
        errno = error;
        return FALSE;
    }
    xf86DrvMsg(scrn->scrnIndex, X_INFO,
               "CRTC %u: own %ux%u legacy framebuffer (the console's is %s)\n", c->id, k->hdisplay,
               k->vdisplay, c->console_xrgb ? "smaller" : "not 32-bit");
    *home = made->fb;
    return TRUE;
}

/* C in mode K. A typed framebuffer keeps the pipe's mode, so a new mode goes back to the old legacy
 * framebuffer in the old mode, drops X's typed framebuffers of this pipe, then shows the new legacy
 * one in K. The legacy framebuffer is set again even when it is shown already: on a pipe the
 * console blanked the kernel refuses a first typed show (EOPNOTSUPP,
 * docs/internals/kernel/display.md#refused-transitions). *console: the legacy framebuffer is on C
 * now. After the GPU loss a new mode is refused (EBUSY), since the kernel would map no image of X's
 * again. FALSE with errno; a refused K leaves the legacy framebuffer shown. */
static Bool set_mode(ScrnInfoPtr scrn, struct poulsback_crtc *c, uint32_t *connectors, int n,
                     drmModeModeInfo *k, Bool *console)
{
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_carrier made = {0}, old = c->carrier;
    drmModeCrtcPtr now;
    uint32_t home;
    Bool ok, same, typed;
    if (!crtc_home(scrn, c, k, &home, &made))
        return FALSE;
    now = drmModeGetCrtc(pb->fd, c->id);
    if (!now) {
        carrier_release(pb, &made);
        return FALSE;
    }
    typed = now->buffer_id && now->buffer_id != c->initial_fb && now->buffer_id != c->carrier.fb;
    same = now->mode_valid && same_timings(&now->mode, k) &&
           (typed ? c->home == home : now->buffer_id == home);
    *console = !same || !typed;
    if (!same && !pb->accel) {
        drmModeFreeCrtc(now);
        carrier_release(pb, &made);
        errno = EBUSY;
        return FALSE;
    }
    ok = same || !typed || !now->mode_valid ||
         !set_crtc(pb, c, c->home ? c->home : c->initial_fb, connectors, n, &now->mode);
    drmModeFreeCrtc(now);
    if (ok && !same)
        drop_scanouts(scrn, c->index);
    if (made.fb)
        c->carrier = made;
    ok = ok && (!*console || !set_crtc(pb, c, home, connectors, n, k));
    if (ok && *console)
        c->home = home;
    if (made.fb) {
        c->carrier = ok ? made : old;
        carrier_release(pb, ok ? &old : &made);
    }
    return ok;
}

/* Turns off a CRTC RandR has off but something lit meanwhile (the console's restore over a VT
 * switch). One the kernel shows unlit is not named again (HW-DISP-001). */
static void crtc_off_again(ScrnInfoPtr scrn, const struct poulsback_crtc *c)
{
    struct poulsback *pb = pb_of(scrn);
    drmModeCrtcPtr now = drmModeGetCrtc(pb->fd, c->id);
    if (now && now->mode_valid && now->buffer_id && set_crtc(pb, c, 0, NULL, 0, NULL))
        xf86DrvMsg(scrn->scrnIndex, X_WARNING, "CRTC %u off again: %s\n", c->id, strerror(errno));
    drmModeFreeCrtc(now);
}

/* Acts only on a CRTC RandR turns off (DPMS is per output: output_dpms). The kernel refuses to turn
 * a CRTC off under a typed framebuffer, so the CRTC goes back to its legacy one first, once a flip
 * in flight has ended. The kernel's console restore lights it again when X leaves the VT or
 * exits. */
static void crtc_dpms(xf86CrtcPtr crtc, int mode)
{
    ScrnInfoPtr scrn = crtc->scrn;
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_crtc *c = crtc->driver_private;
    uint32_t connectors[8];
    drmModeCrtcPtr now;
    int n;
    if (mode != DPMSModeOff || crtc->enabled)
        return;
    poulsback_video_display_change(pb);
    if (c->front && scrn->vtSema) {
        n = kernel_connectors(pb, c, connectors);
        now = n && poulsback_present_settle(pb) ? drmModeGetCrtc(pb->fd, c->id) : NULL;
        if (now && now->mode_valid &&
            !set_crtc(pb, c, c->home ? c->home : c->initial_fb, connectors, n, &now->mode)) {
            drop_scanouts(scrn, c->index);
            if (set_crtc(pb, c, 0, NULL, 0, NULL))
                xf86DrvMsg(scrn->scrnIndex, X_WARNING,
                           "CRTC %u off: its legacy framebuffer stays: %s\n", c->id,
                           strerror(errno));
            else
                c->home = 0, c->turned_off = TRUE;
        } else {
            xf86DrvMsg(scrn->scrnIndex, X_WARNING, "CRTC %u off: its front stays: %s\n", c->id,
                       now ? strerror(errno) : "no output, or a flip did not end");
        }
        drmModeFreeCrtc(now);
    } else if (c->turned_off && scrn->vtSema)
        crtc_off_again(scrn, c);
    if (!c->front && c->ext.front.handle)
        poulsback_shadow_release(scrn, &c->ext);
    if (!c->front && c->alias.handle)
        alias_release(pb, &c->alias);
    poulsback_present_display_change(pb);
}

void poulsback_display_enter_vt(ScrnInfoPtr scrn)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    for (int i = 0; scrn->vtSema && i < config->num_crtc; i++) {
        const struct poulsback_crtc *c = config->crtc[i]->driver_private;
        if (!config->crtc[i]->enabled && c->turned_off)
            crtc_off_again(scrn, c);
    }
}

/* FRONT (the screen's, or C's shadow or alias), of K's size, on C in mode K. Its framebuffer is
 * made again if a mode change dropped it. */
static Bool show_front(ScrnInfoPtr scrn, struct poulsback_crtc *c, struct poulsback_front *front,
                       uint32_t *connectors, int n, drmModeModeInfo *k)
{
    struct poulsback *pb = pb_of(scrn);
    Bool console, ok = set_mode(scrn, c, connectors, n, k, &console);
    int error = errno;
    if (!front->fb[c->index] &&
        !poulsback_front_add_fb(pb, k->hdisplay, k->vdisplay, front, c->index)) {
        error = errno;
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "front framebuffer: %s\n", strerror(error));
        errno = error;
        return FALSE;
    }
    errno = error;
    return ok && !set_crtc(pb, c, front->fb[c->index], connectors, n, k);
}

/* xf86CrtcRotate, which draws a new shadow. The drawing can lie in X's open 2D job, and the CRTC shows
 * the shadow next. */
static Bool rotate(struct poulsback *pb, xf86CrtcPtr crtc)
{
    if (!xf86CrtcRotate(crtc))
        return FALSE;
    if (crtc->rotatedData)
        poulsback_exa_flush(pb);
    return TRUE;
}

uint32_t poulsback_display_home_fb(void *crtc)
{
    xf86CrtcPtr x = crtc;
    struct poulsback_crtc *c = x->driver_private;
    return x->rotatedData        ? c->rotated.fb[c->index]
           : c->ext.front.handle ? c->ext.front.fb[c->index]
           : c->alias.handle     ? c->alias.fb[c->index]
                                 : pb_of(x->scrn)->front.fb[c->index];
}

/* Whether extended CRTC C at 0,0 can show the front's top left itself: the kernel takes a typed
 * framebuffer whose pitch is the legacy framebuffer's or the mode's row aligned to 128 bytes. */
static Bool alias_admitted(const struct poulsback *pb, const struct poulsback_crtc *c, int width,
                           int height)
{
    return pb->front.pitch == poulsback_front_pitch(width) ||
           (console_home(c, width, height) && c->initial_pitch == pb->front.pitch);
}

static Bool crtc_set_mode_major(xf86CrtcPtr crtc, DisplayModePtr mode, Rotation rotation, int x,
                                int y)
{
    ScrnInfoPtr scrn = crtc->scrn;
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_crtc *c = crtc->driver_private;
    DisplayModeRec saved_mode = crtc->mode;
    int saved_x = crtc->x, saved_y = crtc->y, n;
    Rotation saved_rotation = crtc->rotation;
    xf86DriverTransforms saved_transform = crtc->driverIsPerformingTransform;
    const Bool extended = x || y || mode->HDisplay != pb->width || mode->VDisplay != pb->height;
    const Bool aliased = extended && !x && !y && rotation == RR_Rotate_0 &&
                         alias_admitted(pb, c, mode->HDisplay, mode->VDisplay);
    struct poulsback_shadow next = {0}, old = {0}, *shadow = NULL;
    struct poulsback_front alias = {0}, old_alias;
    uint32_t connectors[8];
    drmModeModeInfo k;
    Bool turn, ok;
    if ((rotation != RR_Rotate_0 && (rotation != RR_Rotate_180 || extended)) || !pb->front.handle)
        return FALSE;
    /* Before the CRTC's record changes: the kernel would refuse a flip of the old mode. */
    if (!poulsback_present_settle(pb)) {
        pb->mode_error = EBUSY;
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "SetCrtc %u (%s): a flip did not end\n", c->id,
                   mode->name);
        return FALSE;
    }
    poulsback_video_display_change(pb);
    n = crtc_connectors(crtc, connectors);
    /* xf86CrtcRotate and the server's cursor code read these. A turned plane shows the front
     * itself; it turns after the front is shown and goes upright before the next one, so the
     * console's framebuffer never shows turned. */
    crtc->mode = *mode;
    crtc->x = x;
    crtc->y = y;
    crtc->rotation = rotation;
    turn = rotation == RR_Rotate_180 && c->rotation_prop;
    crtc->driverIsPerformingTransform = turn ? XF86DriverTransformOutput : XF86DriverTransformNone;
    mode_to_kernel(mode, &k);
    if (aliased) {
        alias.handle = pb->front.handle;
        alias.pitch = pb->front.pitch;
    } else if (n && extended) {
        shadow = poulsback_shadow_for(crtc, &next);
    }
    ok = n && (!extended || aliased || shadow) && (turn || plane_turn(pb, c, FALSE)) &&
         rotate(pb, crtc) &&
         show_front(scrn, c,
                    shadow              ? &shadow->front
                    : aliased           ? &alias
                    : crtc->rotatedData ? &c->rotated
                                        : &pb->front,
                    connectors, n, &k) &&
         (!turn || plane_turn(pb, c, TRUE));
    if (!ok && turn && n) {
        xf86DrvMsg(scrn->scrnIndex, X_WARNING, "plane %u turn: %s; the shadow instead\n", c->plane,
                   strerror(errno));
        c->rotation_prop = 0;
        crtc->driverIsPerformingTransform = XF86DriverTransformNone;
        ok = rotate(pb, crtc) && show_front(scrn, c, &c->rotated, connectors, n, &k);
    }
    if (!ok) {
        pb->mode_error = n ? errno : ENODEV;
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "SetCrtc %u (%s): %s\n", c->id, mode->name,
                   n ? strerror(pb->mode_error) : "no output");
        /* The CRTC may still show its old shadow or alias. */
        if (shadow == &next)
            poulsback_shadow_release(scrn, &next);
        alias_release(pb, &alias);
        crtc->mode = saved_mode;
        crtc->x = saved_x;
        crtc->y = saved_y;
        crtc->rotation = saved_rotation;
        crtc->driverIsPerformingTransform = saved_transform;
        return FALSE;
    }
    crtc_gamma_set(crtc, crtc->gamma_red, crtc->gamma_green, crtc->gamma_blue, crtc->gamma_size);
    crtc->active = TRUE;
    c->turned_off = FALSE;
    if (shadow == &next || (!shadow && c->ext.front.handle)) {
        old = c->ext;
        c->ext = next;
    }
    old_alias = c->alias;
    c->alias = alias;
    c->shown = c->front = poulsback_display_home_fb(crtc);
    if (old.front.handle)
        poulsback_shadow_release(scrn, &old);
    alias_release(pb, &old_alias);
    if (pb->kept.handle && !front_shown(scrn, &pb->kept))
        poulsback_front_release(pb, &pb->kept);
    if (c->rotated.handle && !crtc->rotatedData && !crtc->rotatedPixmap &&
        !front_shown(scrn, &c->rotated))
        poulsback_front_release(pb, &c->rotated);
    if (scrn->pScreen)
        xf86CrtcSetScreenSubpixelOrder(scrn->pScreen);
    /* A mode set leaves the outputs on, as modesetting's does. */
    for (int i = 0; i < config->num_output; i++)
        if (config->output[i]->crtc == crtc)
            config->output[i]->funcs->dpms(config->output[i], DPMSModeOn);
    poulsback_present_display_change(pb);
    return TRUE;
}

Bool poulsback_display_switch_mode(ScrnInfoPtr scrn, DisplayModePtr mode)
{
    return xf86SetSingleMode(scrn, mode, RR_Rotate_0);
}

void poulsback_display_adjust_frame(ScrnInfoPtr scrn, int x, int y)
{
    xf86OutputPtr output = xf86CompatOutput(scrn);
    xf86CrtcPtr crtc = output ? output->crtc : NULL;
    if (crtc && crtc->enabled && (crtc->x != x || crtc->y != y))
        crtc_set_mode_major(crtc, &crtc->mode, crtc->rotation, x, y);
}

static void crtc_set_cursor_position(xf86CrtcPtr crtc, int x, int y)
{
    struct poulsback_crtc *c = crtc->driver_private;
    c->cursor_x = x;
    c->cursor_y = y;
    if (!c->off)
        drmModeMoveCursor(pb_of(crtc->scrn)->fd, c->id, x, y);
}

/* FALSE makes the server use the software cursor. */
static Bool set_cursor(xf86CrtcPtr crtc)
{
    static Bool reported;
    struct poulsback *pb = pb_of(crtc->scrn);
    struct poulsback_crtc *c = crtc->driver_private;
    int ret = drmModeSetCursor(pb->fd, c->id, c->cursor_handle, POULSBACK_CURSOR_SIZE,
                               POULSBACK_CURSOR_SIZE);
    if (ret && !reported) {
        reported = TRUE;
        xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING,
                   "hardware cursor refused (%s): software cursor\n", strerror(-ret));
    }
    return !ret;
}

static Bool crtc_show_cursor_check(xf86CrtcPtr crtc)
{
    struct poulsback_crtc *c = crtc->driver_private;
    c->cursor_up = TRUE;
    return c->off || set_cursor(crtc);
}

static void crtc_hide_cursor(xf86CrtcPtr crtc)
{
    struct poulsback_crtc *c = crtc->driver_private;
    c->cursor_up = FALSE;
    if (!c->off)
        drmModeSetCursor(pb_of(crtc->scrn)->fd, c->id, 0, POULSBACK_CURSOR_SIZE,
                         POULSBACK_CURSOR_SIZE);
}

/* IMAGE is turned for this CRTC already. It is kept while the cursor is hidden or DPMS is off. */
static Bool crtc_load_cursor_argb_check(xf86CrtcPtr crtc, CARD32 *image)
{
    struct poulsback_crtc *c = crtc->driver_private;
    if (!c->cursor)
        return FALSE;
    memcpy(c->cursor, image, POULSBACK_CURSOR_SIZE * POULSBACK_CURSOR_SIZE * 4);
    return !c->cursor_up || c->off || set_cursor(crtc);
}

/* X's software cursor. These wrap misprite's functions under xf86's cursor layer, so they see a
 * cursor only when it is drawn in software: into the front, which a flipped pixmap replaces on
 * screen, so Present flips only while no device shows one. */
struct sprite_private {
    CursorPtr cursor;
    Bool visible;
};

static struct sprite_private *sprite_of(DeviceIntPtr dev, ScreenPtr screen)
{
    return dixLookupScreenPrivate(&dev->devPrivates, &pb_of(xf86ScreenToScrn(screen))->sprite_key,
                                  screen);
}

static void sprite_update(struct sprite_private *s, ScreenPtr screen, int x, int y)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    Bool was = s->visible;
    if (s->cursor) {
        x -= s->cursor->bits->xhot;
        y -= s->cursor->bits->yhot;
        s->visible = x < scrn->virtualX && y < scrn->virtualY && x + s->cursor->bits->width > 0 &&
                     y + s->cursor->bits->height > 0;
    } else {
        s->visible = FALSE;
    }
    pb_of(scrn)->sprites_visible += s->visible - was;
}

static void sprite_set_cursor(DeviceIntPtr dev, ScreenPtr screen, CursorPtr cursor, int x, int y)
{
    struct sprite_private *s = sprite_of(dev, screen);
    s->cursor = cursor;
    sprite_update(s, screen, x, y);
    pb_of(xf86ScreenToScrn(screen))->sprite_funcs->SetCursor(dev, screen, cursor, x, y);
}

static void sprite_move_cursor(DeviceIntPtr dev, ScreenPtr screen, int x, int y)
{
    sprite_update(sprite_of(dev, screen), screen, x, y);
    pb_of(xf86ScreenToScrn(screen))->sprite_funcs->MoveCursor(dev, screen, x, y);
}

static Bool sprite_realize_cursor(DeviceIntPtr dev, ScreenPtr screen, CursorPtr cursor)
{
    return pb_of(xf86ScreenToScrn(screen))->sprite_funcs->RealizeCursor(dev, screen, cursor);
}

static Bool sprite_unrealize_cursor(DeviceIntPtr dev, ScreenPtr screen, CursorPtr cursor)
{
    return pb_of(xf86ScreenToScrn(screen))->sprite_funcs->UnrealizeCursor(dev, screen, cursor);
}

static Bool sprite_device_cursor_initialize(DeviceIntPtr dev, ScreenPtr screen)
{
    return pb_of(xf86ScreenToScrn(screen))->sprite_funcs->DeviceCursorInitialize(dev, screen);
}

static void sprite_device_cursor_cleanup(DeviceIntPtr dev, ScreenPtr screen)
{
    struct sprite_private *s = sprite_of(dev, screen);
    s->cursor = NULL;
    sprite_update(s, screen, 0, 0);
    pb_of(xf86ScreenToScrn(screen))->sprite_funcs->DeviceCursorCleanup(dev, screen);
}

static miPointerSpriteFuncRec sprite_funcs = {
    .RealizeCursor = sprite_realize_cursor,
    .UnrealizeCursor = sprite_unrealize_cursor,
    .SetCursor = sprite_set_cursor,
    .MoveCursor = sprite_move_cursor,
    .DeviceCursorInitialize = sprite_device_cursor_initialize,
    .DeviceCursorCleanup = sprite_device_cursor_cleanup,
};

/* The shadow of RandR's 180-degree rotation. One a failed crtc_shadow_destroy left is reused at the
 * screen's size, else replaced, unless a CRTC still shows it (EBUSY). */
static void *crtc_shadow_allocate(xf86CrtcPtr crtc, int width, int height)
{
    struct poulsback *pb = pb_of(crtc->scrn);
    struct poulsback_crtc *c = crtc->driver_private;
    if (width != pb->width || height != pb->height) {
        errno = EINVAL;
    } else if (c->rotated.handle && c->rotated.pitch == pb->front.pitch &&
               c->rotated.size == pb->front.size) {
        return &c->rotated;
    } else if (c->rotated.handle && front_shown(crtc->scrn, &c->rotated)) {
        errno = EBUSY;
    } else {
        poulsback_front_release(pb, &c->rotated);
        if (poulsback_front_create(pb, width, height, &c->rotated))
            return &c->rotated;
    }
    xf86DrvMsg(crtc->scrn->scrnIndex, X_ERROR, "rotation shadow %dx%d: %s\n", width, height,
               strerror(errno));
    return NULL;
}

static PixmapPtr crtc_shadow_create(xf86CrtcPtr crtc, void *data, int width, int height)
{
    if (!data)
        data = crtc_shadow_allocate(crtc, width, height);
    if (!data)
        return NULL;
    return poulsback_shadow_pixmap(crtc, data, width, height,
                                   &((struct poulsback_crtc *)crtc->driver_private)->shadow);
}

/* The kernel refuses to turn a CRTC off under a typed framebuffer, which RmFB of the shown shadow
 * would ask, so a CRTC that shows it goes to the front first. If that fails, the shadow stays until
 * a mode set or CloseScreen no longer shows it. RandR also calls this as the screen closes, on XLibre
 * before the driver's CloseScreen: X has then freed EXA's privates, so the driver's record is freed
 * without EXA and the pixmap's header stays. The root window tells: X makes this pixmap only while
 * there is one, and destroys the root before it closes a screen. */
static void crtc_shadow_destroy(xf86CrtcPtr crtc, PixmapPtr pixmap, void *data)
{
    ScrnInfoPtr scrn = crtc->scrn;
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_crtc *c = crtc->driver_private;
    const uint32_t pipe = c->index;
    drmModeCrtcPtr now =
        (data || pixmap) && c->rotated.fb[pipe] ? drmModeGetCrtc(pb->fd, c->id) : NULL;
    Bool released = TRUE;
    if (pixmap && pixmap->drawable.pScreen->root)
        dixDestroyPixmap(pixmap, 0);
    else if (pixmap)
        poulsback_exa_free_wrapped(pixmap->drawable.pScreen, c->shadow);
    c->shadow = NULL;
    if (now && now->buffer_id == c->rotated.fb[pipe]) {
        uint32_t connectors[8];
        int n = kernel_connectors(pb, c, connectors);
        released = n && now->mode_valid &&
                   (pb->front.fb[pipe] ||
                    poulsback_front_add_fb(pb, pb->width, pb->height, &pb->front, pipe)) &&
                   !set_crtc(pb, c, pb->front.fb[pipe], connectors, n, &now->mode);
        if (released) {
            c->shown = c->front = pb->front.fb[pipe];
        } else {
            xf86DrvMsg(scrn->scrnIndex, X_WARNING, "SetCrtc %u back to the front: %s\n", c->id,
                       strerror(errno));
        }
    }
    drmModeFreeCrtc(now);
    if ((data || pixmap) && released)
        poulsback_front_release(pb, &c->rotated);
}

static void crtc_destroy(xf86CrtcPtr crtc)
{
    free(crtc->driver_private);
    crtc->driver_private = NULL;
}

static const xf86CrtcFuncsRec crtc_funcs = {
    .dpms = crtc_dpms,
    .set_mode_major = crtc_set_mode_major,
    .set_cursor_position = crtc_set_cursor_position,
    .show_cursor_check = crtc_show_cursor_check,
    .hide_cursor = crtc_hide_cursor,
    .load_cursor_argb_check = crtc_load_cursor_argb_check,
    .gamma_set = crtc_gamma_set,
    .shadow_allocate = crtc_shadow_allocate,
    .shadow_create = crtc_shadow_create,
    .shadow_destroy = crtc_shadow_destroy,
    .destroy = crtc_destroy,
};

static xf86OutputStatus output_detect(xf86OutputPtr output)
{
    struct output_private *o = output->driver_private;
    struct poulsback *pb = pb_of(output->scrn);
    /* The fallback initial configuration sees one output only (poulsback_display_pre_init). */
    if (pb->initial_output && pb->initial_output != output)
        return XF86OutputStatusDisconnected;
    drmModeFreeConnector(o->connector);
    o->connector = drmModeGetConnector(pb_of(output->scrn)->fd, o->id);
    if (!o->connector)
        return XF86OutputStatusDisconnected;
    switch (o->connector->connection) {
    case DRM_MODE_CONNECTED:
        return XF86OutputStatusConnected;
    case DRM_MODE_DISCONNECTED:
        return XF86OutputStatusDisconnected;
    default:
        return XF86OutputStatusUnknown;
    }
}

/* Only modes the connector lists. Which framebuffer covers the mode does not matter: X's carrier
 * takes any size a front can have (crtc_home). */
static int output_mode_valid(xf86OutputPtr output, DisplayModePtr mode)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(output->scrn);
    struct output_private *o = output->driver_private;
    drmModeModeInfo k;
    Bool listed = FALSE;
    mode_to_kernel(mode, &k);
    for (int i = 0; o->connector && i < o->connector->count_modes && !listed; i++)
        listed = same_timings(&o->connector->modes[i], &k);
    if (!listed)
        return MODE_BAD;
    if (!front_fits(mode->HDisplay, mode->VDisplay))
        return MODE_MEM;
    for (int i = 0; i < config->num_crtc; i++)
        if (output->possible_crtcs & (1u << i))
            return MODE_OK;
    return MODE_BAD;
}

/* The id of the connector's property NAME (0: none), its value in *VALUE. */
static uint32_t connector_property(int fd, drmModeConnectorPtr k, const char *name, uint64_t *value)
{
    uint32_t id = 0;
    for (int i = 0; i < k->count_props && !id; i++) {
        drmModePropertyPtr p = drmModeGetProperty(fd, k->props[i]);
        if (p && !strcmp(p->name, name)) {
            id = p->prop_id;
            *value = k->prop_values[i];
        }
        drmModeFreeProperty(p);
    }
    return id;
}

static drmModePropertyBlobPtr edid_blob(int fd, drmModeConnectorPtr k)
{
    uint64_t blob = 0;
    return connector_property(fd, k, "EDID", &blob) && blob
               ? drmModeGetPropertyBlob(fd, (uint32_t)blob)
               : NULL;
}

static DisplayModePtr output_get_modes(xf86OutputPtr output)
{
    struct output_private *o = output->driver_private;
    DisplayModePtr modes = NULL;
    xf86MonPtr monitor = NULL;
    if (!o->connector)
        return NULL;
    /* xf86InterpretEDID keeps a pointer into the blob, so the blob lives until the next call. */
    drmModeFreePropertyBlob(o->edid);
    o->edid = edid_blob(pb_of(output->scrn)->fd, o->connector);
    if (o->edid && o->edid->length >= 128) {
        monitor = xf86InterpretEDID(output->scrn->scrnIndex, o->edid->data);
        if (monitor && o->edid->length > 128)
            monitor->flags |= MONITOR_EDID_COMPLETE_RAWDATA;
    }
    xf86OutputSetEDID(output, monitor);
    for (int i = 0; i < o->connector->count_modes; i++) {
        DisplayModePtr m = xnfalloc(sizeof(*m));
        mode_from_kernel(output->scrn, &o->connector->modes[i], m);
        modes = xf86ModesAdd(modes, m);
    }
    return modes;
}

/* Whether the kernel routes connector ID to a CRTC now, without a probe. */
static Bool connector_routed(int fd, uint32_t id)
{
    drmModeConnectorPtr k = drmModeGetConnectorCurrent(fd, id);
    const Bool routed = k && k->encoder_id;
    drmModeFreeConnector(k);
    return routed;
}

static void output_dpms(xf86OutputPtr output, int mode)
{
    struct output_private *o = output->driver_private;
    xf86CrtcPtr crtc = output->crtc;
    struct poulsback_crtc *c = crtc ? crtc->driver_private : NULL;
    int fd = pb_of(output->scrn)->fd;
    /* The kernel's routing, not o->connector's: a monitor plugged in and lit since the last probe
     * still has no encoder there. */
    if (!o->dpms || (!crtc && !connector_routed(fd, o->id)))
        return;
    if (c && mode != DPMSModeOn) {
        input_lock();
        c->off = TRUE;
        input_unlock();
        poulsback_video_display_change(pb_of(output->scrn));
    }
    drmModeConnectorSetProperty(fd, o->id, o->dpms, (uint64_t)mode);
    if (c && mode == DPMSModeOn && c->off) {
        /* The input thread moves the cursor under input_lock, so no move is lost between the
         * position read here and c->off. */
        input_lock();
        c->off = FALSE;
        crtc_gamma_set(crtc, crtc->gamma_red, crtc->gamma_green, crtc->gamma_blue,
                       crtc->gamma_size);
        if (c->cursor_up && set_cursor(crtc))
            drmModeMoveCursor(fd, c->id, c->cursor_x, c->cursor_y);
        input_unlock();
    }
}

static void output_destroy(xf86OutputPtr output)
{
    struct output_private *o = output->driver_private;
    drmModeFreePropertyBlob(o->edid);
    drmModeFreeConnector(o->connector);
    free(o);
    output->driver_private = NULL;
}

/* The connector's "scaling mode" property (0: none) and its value now, without a probe. */
static uint32_t scaling_now(int fd, uint32_t id, uint64_t *value)
{
    drmModeConnectorPtr k = drmModeGetConnectorCurrent(fd, id);
    const uint32_t prop = k ? connector_property(fd, k, "scaling mode", value) : 0;
    drmModeFreeConnector(k);
    return prop;
}

/* The name the output offers for the kernel's VALUE (0: none). */
static Atom scaling_name(const struct output_private *o, uint64_t value)
{
    for (int i = 0; i < o->scaling_count; i++)
        if (o->scaling_values[i] == value)
            return o->scaling_names[i];
    return 0;
}

/* Our kernel does not list "None"; another one may, and refuse it when set, so the output never
 * offers it. A current value the output does not offer leaves the property out. */
static void output_create_resources(xf86OutputPtr output)
{
    struct output_private *o = output->driver_private;
    const int fd = pb_of(output->scrn)->fd;
    uint64_t value = 0;
    const uint32_t prop = scaling_now(fd, o->id, &value);
    drmModePropertyPtr p = prop ? drmModeGetProperty(fd, prop) : NULL;
    INT32 names[ARRAY_SIZE(o->scaling_names)];
    Atom now;
    o->scaling = 0;
    o->scaling_count = 0;
    for (int i = 0; p && (p->flags & DRM_MODE_PROP_ENUM) && i < p->count_enums &&
                    o->scaling_count < (int)ARRAY_SIZE(o->scaling_names);
         i++) {
        if (p->enums[i].value == DRM_MODE_SCALE_NONE)
            continue;
        o->scaling_values[o->scaling_count] = p->enums[i].value;
        o->scaling_names[o->scaling_count] =
            MakeAtom(p->enums[i].name, (unsigned)strlen(p->enums[i].name), TRUE);
        names[o->scaling_count] = (INT32)o->scaling_names[o->scaling_count];
        o->scaling_count++;
    }
    drmModeFreeProperty(p);
    now = scaling_name(o, value);
    if (!now)
        return;
    o->scaling_atom = MakeAtom("scaling mode", strlen("scaling mode"), TRUE);
    if (RRConfigureOutputProperty(output->randr_output, o->scaling_atom, FALSE, FALSE, FALSE,
                                  o->scaling_count, names) ||
        RRChangeOutputProperty(output->randr_output, o->scaling_atom, XA_ATOM, 32, PropModeReplace,
                               1, &now, FALSE, FALSE))
        xf86DrvMsg(output->scrn->scrnIndex, X_WARNING, "connector %u: no scaling mode property\n",
                   o->id);
    else
        o->scaling = prop;
}

/* FALSE is RandR's BadValue. */
static Bool output_set_property(xf86OutputPtr output, Atom property, RRPropertyValuePtr value)
{
    struct output_private *o = output->driver_private;
    if (!o->scaling || property != o->scaling_atom)
        return TRUE;
    if (value->type != XA_ATOM || value->format != 32 || value->size != 1)
        return FALSE;
    for (int i = 0; i < o->scaling_count; i++)
        if (o->scaling_names[i] == *(const CARD32 *)value->data)
            return !drmModeConnectorSetProperty(pb_of(output->scrn)->fd, o->id, o->scaling,
                                                o->scaling_values[i]);
    return FALSE;
}

/* Read from the kernel: another client can set it too. */
static Bool output_get_property(xf86OutputPtr output, Atom property)
{
    struct output_private *o = output->driver_private;
    uint64_t value = 0;
    Atom now;
    if (!o->scaling || property != o->scaling_atom)
        return TRUE;
    if (scaling_now(pb_of(output->scrn)->fd, o->id, &value) != o->scaling ||
        !(now = scaling_name(o, value)))
        return FALSE;
    return RRChangeOutputProperty(output->randr_output, property, XA_ATOM, 32, PropModeReplace, 1,
                                  &now, FALSE, FALSE) == Success;
}

static const xf86OutputFuncsRec output_funcs = {
    .create_resources = output_create_resources,
    .set_property = output_set_property,
    .get_property = output_get_property,
    .dpms = output_dpms,
    .mode_valid = output_mode_valid,
    .detect = output_detect,
    .get_modes = output_get_modes,
    .destroy = output_destroy,
};

/* xrandr sets again only CRTCs whose own configuration changes, so each enabled CRTC is set again
 * here, on the new front or on its shadow. A rotated CRTC the new size would make extended is
 * refused: its mode set would fail and leave it on the old front. One older front is kept while a
 * CRTC still shows it (one whose mode set failed, or on another VT until EnterVT). X's open 2D job,
 * which may name the old front, is submitted first. */
static Bool config_resize(ScrnInfoPtr scrn, int width, int height)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    ScreenPtr screen = xf86ScrnToScreen(scrn);
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_front old = pb->front, front;
    const int old_width = pb->width, old_height = pb->height;
    const char *refused = NULL;
    if (width == pb->width && height == pb->height)
        return TRUE;
    if (!front_fits(width, height))
        refused = "its front would be over 16 MiB";
    for (int i = 0; i < config->num_crtc && !refused; i++)
        if (config->crtc[i]->enabled &&
            (config->crtc[i]->x + config->crtc[i]->mode.HDisplay > width ||
             config->crtc[i]->y + config->crtc[i]->mode.VDisplay > height))
            refused = "a CRTC is on outside the screen";
    for (int i = 0; i < config->num_crtc && !refused; i++)
        if (config->crtc[i]->enabled && config->crtc[i]->rotation != RR_Rotate_0 &&
            (config->crtc[i]->x || config->crtc[i]->y || config->crtc[i]->mode.HDisplay != width ||
             config->crtc[i]->mode.VDisplay != height))
            refused = "a rotated CRTC would be extended";
    if (!refused && !poulsback_present_settle(pb))
        refused = "a flip did not end";
    /* Only one older front is kept. On the VT a failed resize could leave a second one shown; off
     * it no CRTC is set, so only a front shown now stays shown. */
    if (!refused && front_shown(scrn, &pb->kept) && (scrn->vtSema || front_shown(scrn, &old)))
        refused = "a CRTC still shows an older front";
    if (refused) {
        xf86DrvMsg(scrn->scrnIndex, X_WARNING, "resize to %dx%d refused: %s\n", width, height,
                   refused);
        return FALSE;
    }
    poulsback_exa_flush(pb);
    if (!poulsback_front_create(pb, width, height, &front)) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "resize to %dx%d: scanout buffer failed: %s\n", width,
                   height, strerror(errno));
        return FALSE;
    }
    pb->front = front;
    pb->width = width;
    pb->height = height;
    if (!poulsback_exa_set_front(screen, pb)) {
        pb->front = old;
        pb->width = old_width;
        pb->height = old_height;
        poulsback_front_release(pb, &front);
        return FALSE;
    }
    scrn->virtualX = width;
    scrn->virtualY = height;
    scrn->displayWidth = (int)(front.pitch / 4);
    /* When the kernel refuses a CRTC the resize is undone: the CRTCs set before it go back to the
     * old front, and RandR's request fails. */
    int failed = -1;
    for (int i = 0; scrn->vtSema && i < config->num_crtc && failed < 0; i++) {
        xf86CrtcPtr crtc = config->crtc[i];
        if (crtc->enabled &&
            !crtc_set_mode_major(crtc, &crtc->mode, crtc->rotation, crtc->x, crtc->y))
            failed = i;
    }
    struct poulsback_front *gone = &old, made;
    Bool resized = failed < 0;
    if (failed >= 0) {
        xf86DrvMsg(scrn->scrnIndex, X_WARNING, "resize to %dx%d undone: a CRTC was not set again\n",
                   width, height);
        made = pb->front; /* with the framebuffers the mode sets made */
        pb->front = old;
        pb->width = old_width;
        pb->height = old_height;
        if (poulsback_exa_set_front(screen, pb)) {
            scrn->virtualX = old_width;
            scrn->virtualY = old_height;
            scrn->displayWidth = (int)(old.pitch / 4);
            for (int i = 0; i < failed; i++) {
                xf86CrtcPtr crtc = config->crtc[i];
                if (crtc->enabled)
                    crtc_set_mode_major(crtc, &crtc->mode, crtc->rotation, crtc->x, crtc->y);
            }
            gone = &made;
        } else {
            /* The screen's pixmap still maps the new front, so the resize stands. */
            xf86DrvMsg(scrn->scrnIndex, X_ERROR,
                       "resize to %dx%d: the old front not restored, the new one stays\n", width,
                       height);
            pb->front = made;
            pb->width = width;
            pb->height = height;
            resized = TRUE;
        }
    }
    if (front_shown(scrn, gone)) {
        poulsback_front_release(pb, &pb->kept);
        pb->kept = *gone;
    } else {
        poulsback_front_release(pb, gone);
    }
    return resized;
}

/* C's primary plane and its rotation property, when that offers the 180-degree turn (Oak Trail's
 * pipe A, HW-GMA600-009). */
static void find_turn(struct poulsback *pb, struct poulsback_crtc *c)
{
    drmModePlaneResPtr planes = drmModeGetPlaneResources(pb->fd);
    for (uint32_t i = 0; planes && i < planes->count_planes && !c->rotation_prop; i++) {
        drmModePlanePtr p = drmModeGetPlane(pb->fd, planes->planes[i]);
        drmModeObjectPropertiesPtr props =
            p && (p->possible_crtcs & (1u << c->index))
                ? drmModeObjectGetProperties(pb->fd, p->plane_id, DRM_MODE_OBJECT_PLANE)
                : NULL;
        uint32_t rotation = 0;
        Bool primary = FALSE;
        for (uint32_t j = 0; props && j < props->count_props; j++) {
            drmModePropertyPtr q = drmModeGetProperty(pb->fd, props->props[j]);
            /* "type" 1 is DRM_PLANE_TYPE_PRIMARY. A bitmask's enum values are bit numbers: 2 is the
             * 180-degree turn. */
            if (q && !strcmp(q->name, "type"))
                primary = props->prop_values[j] == 1;
            for (int e = 0; q && !strcmp(q->name, "rotation") &&
                            (q->flags & DRM_MODE_PROP_BITMASK) && e < q->count_enums;
                 e++)
                if (q->enums[e].value == 2)
                    rotation = q->prop_id;
            drmModeFreeProperty(q);
        }
        if (primary && rotation) {
            c->plane = p->plane_id;
            c->rotation_prop = rotation;
        }
        drmModeFreeObjectProperties(props);
        drmModeFreePlane(p);
    }
    drmModeFreePlaneResources(planes);
}

static const xf86CrtcConfigFuncsRec config_funcs = {.resize = config_resize};

/* The screen sizes an initial configuration starts from; it only grows them. */
struct initial_virtual {
    int x, y, display_x, display_y;
    Bool saved;
};

/* Before each initial configuration: the sizes as PreInit had them, and no option array, since a
 * configuration leaves its own behind. */
static void initial_reset(ScrnInfoPtr scrn, struct initial_virtual *v)
{
    if (!v->saved) {
        *v = (struct initial_virtual){scrn->virtualX, scrn->virtualY, scrn->display->virtualX,
                                      scrn->display->virtualY, TRUE};
    }
    scrn->virtualX = v->x;
    scrn->virtualY = v->y;
    scrn->display->virtualX = v->display_x;
    scrn->display->virtualY = v->display_y;
    free(XF86_CRTC_CONFIG_PTR(scrn)->options);
    XF86_CRTC_CONFIG_PTR(scrn)->options = NULL;
}

/* Whether the initial configuration lit a CRTC and, for CLONE, whether the lit ones show one
 * screen. xf86InitialConfiguration can return TRUE with nothing lit. */
static Bool initial_lit(xf86CrtcConfigPtr config, Bool clone)
{
    xf86CrtcPtr first = NULL;
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr crtc = config->crtc[i];
        if (!crtc->enabled)
            continue;
        if (clone && (crtc->desiredX || crtc->desiredY))
            return FALSE;
        if (!first)
            first = crtc;
        else if (clone && (crtc->desiredMode.HDisplay != first->desiredMode.HDisplay ||
                           crtc->desiredMode.VDisplay != first->desiredMode.VDisplay))
            return FALSE;
    }
    return first != NULL;
}

Bool poulsback_display_pre_init(ScrnInfoPtr scrn, struct poulsback *pb)
{
    drmModeResPtr res = drmModeGetResources(pb->fd);
    drmModeConnectorPtr connectors[8];
    uint32_t masks[8], used = 0;
    int n = 0, crtc_index[32], crtcs = 0;
    struct initial_virtual virtual = {0};
    Bool ok = FALSE;
    if (!res)
        return FALSE;
    drmSetClientCap(pb->fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    xf86CrtcConfigInit(scrn, &config_funcs);
    /* Disconnected connectors too: a monitor may come later. */
    for (int i = 0; i < res->count_connectors && n < 8; i++) {
        drmModeConnectorPtr k = drmModeGetConnector(pb->fd, res->connectors[i]);
        uint32_t mask = 0;
        if (!k)
            continue;
        for (int e = 0; e < k->count_encoders; e++) {
            drmModeEncoderPtr enc = drmModeGetEncoder(pb->fd, k->encoders[e]);
            if (enc)
                mask |= enc->possible_crtcs;
            drmModeFreeEncoder(enc);
        }
        mask &= (1u << res->count_crtcs) - 1;
        connectors[n] = k;
        masks[n++] = mask;
        used |= mask;
    }
    /* No gamma read of a CRTC the console left unlit (HW-DISP-001). */
    for (int j = 0; j < res->count_crtcs && j < 32; j++) {
        struct poulsback_crtc *c;
        xf86CrtcPtr crtc;
        crtc_index[j] = -1;
        if (!(used & (1u << j)) || j >= POULSBACK_PIPES)
            continue;
        crtc = xf86CrtcCreate(scrn, &crtc_funcs);
        c = calloc(1, sizeof(*c));
        if (!crtc || !c) {
            free(c);
            goto out;
        }
        c->id = res->crtcs[j];
        c->index = (uint32_t)j;
        find_turn(pb, c);
        {
            drmModeCrtcPtr k = drmModeGetCrtc(pb->fd, c->id);
            drmModeFBPtr fb =
                k && k->buffer_id && k->mode_valid ? drmModeGetFB(pb->fd, k->buffer_id) : NULL;
            if (fb) {
                c->initial_fb = k->buffer_id;
                c->initial_mode = k->mode;
                c->initial_width = (int)fb->width;
                c->initial_height = (int)fb->height;
                c->initial_pitch = fb->pitch;
                c->console_xrgb = fb->bpp == 32 && fb->depth == 24 && !(fb->pitch & 63) &&
                                  fb->pitch >= fb->width * 4;
                /* GETFB opens a GEM handle on this fd for a master; the framebuffer's id keeps the
                 * image without it. */
                if (fb->handle) {
                    struct drm_gem_close close_bo = {.handle = fb->handle};
                    drmIoctl(pb->fd, DRM_IOCTL_GEM_CLOSE, &close_bo);
                }
            }
            drmModeFreeFB(fb);
            if (k && k->mode_valid && k->gamma_size == (int)ARRAY_SIZE(c->console_gamma[0]) &&
                !drmModeCrtcGetGamma(pb->fd, c->id, (uint32_t)k->gamma_size, c->console_gamma[0],
                                     c->console_gamma[1], c->console_gamma[2]))
                c->console_gamma_size = k->gamma_size;
            drmModeFreeCrtc(k);
        }
        crtc->driver_private = c;
        crtc_index[j] = crtcs++;
    }
    for (int i = 0; i < n; i++) {
        drmModeConnectorPtr k = connectors[i];
        struct output_private *o = calloc(1, sizeof(*o));
        char name[32];
        xf86OutputPtr output;
        if (k->connector_type < ARRAY_SIZE(output_names))
            snprintf(name, sizeof(name), "%s-%u", output_names[k->connector_type],
                     k->connector_type_id);
        else
            snprintf(name, sizeof(name), "Unknown%u-%u", k->connector_type, k->connector_type_id);
        output = o ? xf86OutputCreate(scrn, &output_funcs, name) : NULL;
        if (!output) {
            free(o);
            goto out;
        }
        o->id = k->connector_id;
        o->dpms = connector_property(pb->fd, k, "DPMS", &(uint64_t){0});
        o->connector = k;
        connectors[i] = NULL;
        output->driver_private = o;
        output->mm_width = (int)k->mmWidth;
        output->mm_height = (int)k->mmHeight;
        output->interlaceAllowed = output->doubleScanAllowed = FALSE;
        for (int j = 0; j < res->count_crtcs && j < 32; j++)
            if ((masks[i] & (1u << j)) && crtc_index[j] >= 0)
                output->possible_crtcs |= 1u << crtc_index[j];
        xf86DrvMsg(scrn->scrnIndex, X_INFO, "output %s: connector %u, %s\n", name, o->id,
                   k->connection == DRM_MODE_CONNECTED ? "connected" : "not connected");
    }
    if (!n || !crtcs) {
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "no output a CRTC can drive\n");
        goto out;
    }
    /* config_resize refuses a front over 16 MiB, which no range can say. With every output off
     * xrandr sizes the screen to the minimum, which the server refuses below modesetting's
     * 320x200. */
    xf86CrtcSetSizeRange(scrn, max(res->min_width, 320), max(res->min_height, 200),
                         (int)min(res->max_width, POULSBACK_2D_MAX_WIDTH_32BPP),
                         (int)min(res->max_height, POULSBACK_2D_MAX_DIM));
    /* Every connected output in clone. Where their modes have no common size, the first output in
     * the kernel's connector order that has a mode X can show, alone; the others keep what the
     * console shows until RandR asks for them. */
    initial_reset(scrn, &virtual);
    scrn->preferClone = TRUE;
    ok = xf86InitialConfiguration(scrn, TRUE) && initial_lit(XF86_CRTC_CONFIG_PTR(scrn), TRUE);
    if (!ok)
        xf86DrvMsg(scrn->scrnIndex, X_INFO, "outputs not in clone: the first output alone\n");
    const Bool alone = !ok;
    for (int i = 0; !ok && i < XF86_CRTC_CONFIG_PTR(scrn)->num_output; i++) {
        initial_reset(scrn, &virtual);
        pb->initial_output = XF86_CRTC_CONFIG_PTR(scrn)->output[i];
        ok = xf86InitialConfiguration(scrn, TRUE) && initial_lit(XF86_CRTC_CONFIG_PTR(scrn), FALSE);
    }
    pb->initial_output = NULL;
    /* That configuration saw the other outputs disconnected, and RandR's first answers come from
     * the last probe. */
    if (alone)
        xf86ProbeOutputModes(scrn, 0, 0);
    if (!ok)
        xf86DrvMsg(scrn->scrnIndex, X_ERROR, "no output has a mode X can show\n");
out:
    for (int i = 0; i < n; i++)
        drmModeFreeConnector(connectors[i]);
    drmModeFreeResources(res);
    return ok;
}

void poulsback_display_restore_console_gamma(ScrnInfoPtr scrn)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    for (int i = 0; i < config->num_crtc; i++) {
        struct poulsback_crtc *c = config->crtc[i]->driver_private;
        if (c->console_gamma_size)
            drmModeCrtcSetGamma(pb_of(scrn)->fd, c->id, (uint32_t)c->console_gamma_size,
                                c->console_gamma[0], c->console_gamma[1], c->console_gamma[2]);
    }
}

/* C's cursor buffer, mapped. FALSE leaves what was made for cursor_release. */
static Bool cursor_create(struct poulsback *pb, struct poulsback_crtc *c)
{
    struct drm_mode_create_dumb create = {
        .width = POULSBACK_CURSOR_SIZE, .height = POULSBACK_CURSOR_SIZE, .bpp = 32};
    struct drm_mode_map_dumb map = {0};
    void *cursor = MAP_FAILED;
    if (!drmIoctl(pb->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create)) {
        c->cursor_handle = map.handle = create.handle;
        if (!drmIoctl(pb->fd, DRM_IOCTL_MODE_MAP_DUMB, &map))
            cursor = mmap(NULL, create.size, PROT_READ | PROT_WRITE, MAP_SHARED, pb->fd,
                          (off_t)map.offset);
    }
    c->cursor = cursor != MAP_FAILED ? cursor : NULL;
    return c->cursor != NULL;
}

static void cursor_release(struct poulsback *pb, struct poulsback_crtc *c)
{
    struct drm_mode_destroy_dumb destroy = {.handle = c->cursor_handle};
    if (c->cursor)
        munmap(c->cursor, POULSBACK_CURSOR_SIZE * POULSBACK_CURSOR_SIZE * 4);
    if (c->cursor_handle)
        drmIoctl(pb->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
    c->cursor = NULL;
    c->cursor_handle = 0;
}

/* The sprite functions are wrapped before xf86_cursors_init puts its cursor layer above them. */
Bool poulsback_display_screen_init(ScreenPtr screen, struct poulsback *pb)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    miPointerScreenPtr mipointer = dixLookupPrivate(&screen->devPrivates, miPointerScreenKey);
    Bool cursors = TRUE;
    if (!dixRegisterScreenPrivateKey(&pb->sprite_key, screen, PRIVATE_DEVICE,
                                     sizeof(struct sprite_private)))
        return FALSE;
    pb->sprites_visible = 0;
    pb->sprite_funcs = mipointer->spriteFuncs;
    mipointer->spriteFuncs = &sprite_funcs;
    /* The server has one cursor for all CRTCs: the hardware cursor needs every buffer. */
    for (int i = 0; i < config->num_crtc; i++)
        cursors &= cursor_create(pb, config->crtc[i]->driver_private);
    if (cursors) {
        if (!xf86_cursors_init(screen, POULSBACK_CURSOR_SIZE, POULSBACK_CURSOR_SIZE,
                               HARDWARE_CURSOR_SOURCE_MASK_INTERLEAVE_64 |
                                   HARDWARE_CURSOR_UPDATE_UNHIDDEN | HARDWARE_CURSOR_ARGB))
            xf86DrvMsg(scrn->scrnIndex, X_WARNING, "hardware cursor setup failed\n");
    } else {
        xf86DrvMsg(scrn->scrnIndex, X_WARNING, "no cursor buffer: %s\n", strerror(errno));
        for (int i = 0; i < config->num_crtc; i++)
            cursor_release(pb, config->crtc[i]->driver_private);
    }
    /* A cursor first set while vtSema is FALSE would stay a software cursor. */
    scrn->vtSema = TRUE;
    /* Without a LoadPalette, xf86 loads each colour map through crtc_gamma_set. */
    if (!xf86CrtcScreenInit(screen))
        return FALSE;
    /* The shadow functions make xf86 offer every rotation, reflection and transform; the shadow
     * covers 180 degrees only. */
    xf86RandR12SetRotations(screen, RR_Rotate_0 | RR_Rotate_180);
    xf86RandR12SetTransformSupport(screen, FALSE);
    if (!xf86HandleColormaps(screen, 256, 8, NULL, NULL,
                             CMAP_PALETTED_TRUECOLOR | CMAP_RELOAD_ON_MODE_SWITCH) ||
        !xf86DPMSInit(screen, xf86DPMSSet, 0))
        return FALSE;
    poulsback_hotplug_start(scrn, pb);
    return TRUE;
}

/* Each CRTC back to what the console showed. The kernel takes a typed framebuffer back only to the
 * legacy one it replaced, in the pipe's mode, so pass 0 puts each typed front back to its CRTC's
 * own legacy framebuffer. Pass 1 gives each CRTC the console's framebuffer and mode, or turns off
 * one the console left unlit; between them X's typed framebuffers go when a CRTC changes, so that
 * the pipe's owner finishes. The kernel's routing names the connectors, since a CRTC whose output X
 * switched off by DPMS still shows its typed front. */
static void console_back(ScrnInfoPtr scrn)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    struct poulsback *pb = pb_of(scrn);
    Bool change = FALSE;
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t pipe = 0; pass && change && pipe < POULSBACK_PIPES; pipe++)
            drop_scanouts(scrn, pipe);
        for (int i = 0; i < config->num_crtc; i++) {
            struct poulsback_crtc *c = config->crtc[i]->driver_private;
            uint32_t connectors[8];
            int n = c->initial_fb || c->home ? kernel_connectors(pb, c, connectors) : 0;
            drmModeCrtcPtr now = n ? drmModeGetCrtc(pb->fd, c->id) : NULL;
            Bool lit = now && now->mode_valid && now->buffer_id;
            Bool typed = lit && now->buffer_id != c->initial_fb && now->buffer_id != c->carrier.fb;
            uint32_t back = c->home ? c->home : c->initial_fb;
            /* What the CRTC shows after pass 0. */
            Bool console = lit && (typed && back ? back : now->buffer_id) == c->initial_fb &&
                           same_timings(&now->mode, &c->initial_mode);
            int ret = 0;
            if (!pass && typed && back)
                ret = set_crtc(pb, c, back, connectors, n, &now->mode);
            if (!pass && lit)
                change = change || !console;
            if (pass && lit && !console)
                ret = c->initial_fb
                          ? set_crtc(pb, c, c->initial_fb, connectors, n, &c->initial_mode)
                          : set_crtc(pb, c, 0, NULL, 0, NULL);
            if (ret)
                xf86DrvMsg(scrn->scrnIndex, X_WARNING,
                           "SetCrtc %u back to the console (step %d, framebuffer %u to %u): %s\n",
                           c->id, pass, now->buffer_id, pass ? c->initial_fb : back,
                           strerror(errno));
            if (pass)
                c->home = 0;
            drmModeFreeCrtc(now);
        }
    }
}

/* X gives the CRTCs back itself: the console's restore can replace a typed front only in the pipe's
 * mode and by the legacy framebuffer it replaced, which may be X's carrier. After the GPU loss X's
 * fronts stay, since the kernel would map no image again. */
void poulsback_display_leave_vt(ScrnInfoPtr scrn)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    if (pb_of(scrn)->accel)
        console_back(scrn);
    for (int i = 0; i < config->num_crtc; i++)
        ((struct poulsback_crtc *)config->crtc[i]->driver_private)->shown = 0;
}

void poulsback_display_close_screen(ScreenPtr screen, struct poulsback *pb)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    miPointerScreenPtr mipointer = dixLookupPrivate(&screen->devPrivates, miPointerScreenKey);
    /* On another VT the console has its framebuffers already. */
    poulsback_hotplug_stop(scrn, pb);
    if (!pb->keep_front && scrn->vtSema)
        console_back(scrn);
    poulsback_damage_end(pb);
    for (int i = 0; i < config->num_crtc; i++) {
        struct poulsback_crtc *c = config->crtc[i]->driver_private;
        /* The next generation makes another pixmap over the shadow. */
        if (pb->keep_front) {
            if (c->ext.pixmap)
                poulsback_exa_free_wrapped(screen, c->ext.priv);
            c->ext.pixmap = NULL;
            c->ext.priv = NULL;
            continue;
        }
        poulsback_shadow_release(scrn, &c->ext);
        alias_release(pb, &c->alias);
        c->front = c->shown = 0;
        if (!config->crtc[i]->rotatedData && !config->crtc[i]->rotatedPixmap)
            poulsback_front_release(pb, &c->rotated);
        /* RmFB of a carrier still shown would be refused: it goes with X's file, once the pipe's
         * last image has retired. */
        if (c->carrier.fb) {
            drmModeCrtcPtr now = drmModeGetCrtc(pb->fd, c->id);
            Bool shown = now && now->buffer_id == c->carrier.fb;
            drmModeFreeCrtc(now);
            if (!shown)
                carrier_release(pb, &c->carrier);
        }
    }
    if (scrn->vtSema)
        poulsback_display_restore_console_gamma(scrn);
    xf86_hide_cursors(scrn);
    xf86_cursors_fini(screen);
    if (mipointer->spriteFuncs == &sprite_funcs)
        mipointer->spriteFuncs = pb->sprite_funcs;
    for (int i = 0; i < config->num_crtc; i++)
        cursor_release(pb, config->crtc[i]->driver_private);
}

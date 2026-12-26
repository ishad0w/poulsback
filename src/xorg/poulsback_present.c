// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Present on the kernel's vblank events, with page flips of fullscreen windows
 * (docs/internals/xorg.md#present-and-display-release). A vblank record is found by the serial its
 * event carries, so an event of an aborted record or a closed screen finds none. */
#include "poulsback_drv.h"
#include "dix.h"
#include "present.h"
#include "xf86Crtc.h"
#include <X11/extensions/dpmsconst.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xf86drm.h>

struct vblank {
    struct xorg_list link;
    xf86CrtcPtr crtc;
    uint64_t event_id;
    uint32_t serial;
    Bool aborted;
};

static unsigned int crtc_bits(const struct poulsback_crtc *c)
{
    return c->index == 1 ? DRM_VBLANK_SECONDARY
                         : (c->index << DRM_VBLANK_HIGH_CRTC_SHIFT) & DRM_VBLANK_HIGH_CRTC_MASK;
}

/* SEQUENCE extended to 64 bits. One older than the last seen (an event behind a query) does not
 * advance it. */
static uint64_t msc_of(struct poulsback_crtc *c, uint32_t sequence)
{
    int32_t delta = (int32_t)(sequence - c->msc_last);
    uint64_t msc = c->msc_valid ? c->msc + (uint64_t)(int64_t)delta : sequence;
    if (!c->msc_valid || delta > 0) {
        c->msc = msc;
        c->msc_last = sequence;
        c->msc_valid = TRUE;
    }
    return msc;
}

/* Present then executes the request at once. Said once. */
static void refused(xf86CrtcPtr crtc, const char *what, int err)
{
    static Bool reported;
    if (!reported) {
        reported = TRUE;
        xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING, "vblank %s on CRTC %u refused: %s\n", what,
                   ((struct poulsback_crtc *)crtc->driver_private)->id, strerror(err));
    }
}

static uint64_t ust_of(unsigned long sec, unsigned long usec)
{
    return (uint64_t)sec * 1000000u + usec;
}

/* The enabled CRTC that shows most of the window. NULL puts the window on Present's own clock. */
static RRCrtcPtr get_crtc(WindowPtr window)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(xf86ScreenToScrn(window->drawable.pScreen));
    RRCrtcPtr best = NULL;
    int64_t best_area = -1;
    int wx = window->drawable.x, wy = window->drawable.y;
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr crtc = config->crtc[i];
        int64_t w, h;
        if (!crtc->enabled)
            continue;
        w = min(wx + window->drawable.width, crtc->x + crtc->mode.HDisplay) - max(wx, crtc->x);
        h = min(wy + window->drawable.height, crtc->y + crtc->mode.VDisplay) - max(wy, crtc->y);
        if (w < 0 || h < 0)
            w = h = 0;
        if (w * h > best_area) {
            best_area = w * h;
            best = crtc->randr_crtc;
        }
    }
    return best;
}

static int get_ust_msc(RRCrtcPtr rrcrtc, uint64_t *ust, uint64_t *msc)
{
    xf86CrtcPtr crtc = rrcrtc->devPrivate;
    struct poulsback_crtc *c = crtc->driver_private;
    drmVBlank v = {.request = {.type = DRM_VBLANK_RELATIVE | crtc_bits(c), .sequence = 0}};
    if (!crtc->enabled)
        return BadMatch;
    if (drmWaitVBlank(pb_of(crtc->scrn)->fd, &v)) {
        refused(crtc, "query", errno);
        return BadMatch;
    }
    *ust = ust_of(v.reply.tval_sec, v.reply.tval_usec);
    *msc = msc_of(c, v.reply.sequence);
    return Success;
}

/* Not a Bool: Present reads an X status. Success (0) means queued; after anything else
 * Present executes the request at once. */
static Bool queue_vblank(RRCrtcPtr rrcrtc, uint64_t event_id, uint64_t msc)
{
    xf86CrtcPtr crtc = rrcrtc->devPrivate;
    struct poulsback *pb = pb_of(crtc->scrn);
    struct vblank *v = calloc(1, sizeof(*v));
    drmVBlank request = {.request = {.type = DRM_VBLANK_ABSOLUTE | DRM_VBLANK_EVENT |
                                             crtc_bits(crtc->driver_private),
                                     .sequence = (uint32_t)msc}};
    if (!v || !crtc->enabled)
        goto refused;
    v->crtc = crtc;
    v->event_id = event_id;
    v->serial = ++pb->vblank_serial ? pb->vblank_serial : ++pb->vblank_serial;
    request.request.signal = v->serial;
    if (drmWaitVBlank(pb->fd, &request)) {
        refused(crtc, "event", errno);
        goto refused;
    }
    xorg_list_add(&v->link, &pb->vblanks);
    return Success;
refused:
    free(v);
    return BadAlloc;
}

static void abort_vblank(RRCrtcPtr rrcrtc, uint64_t event_id, uint64_t msc)
{
    xf86CrtcPtr crtc = rrcrtc->devPrivate;
    struct poulsback *pb = pb_of(crtc->scrn);
    struct vblank *v;
    (void)msc;
    xorg_list_for_each_entry(v, &pb->vblanks, link) if (v->event_id == event_id) v->aborted = TRUE;
}

/* After each Present copy, before its pixmap is idle to the client. */
static void flush(WindowPtr window)
{
    poulsback_exa_flush(pb_of(xf86ScreenToScrn(window->drawable.pScreen)));
}

_Static_assert(POULSBACK_PIPES == 2, "a page flip event names its pipe in one bit");

/* 31 bits, since the events carry serial << 1 | pipe; never 0. */
static uint32_t group_serial(struct poulsback *pb)
{
    uint32_t serial;
    do
        serial = ++pb->vblank_serial & 0x7fffffffu;
    while (!serial);
    return serial;
}

/* A flip group for Present's EVENT_ID, timed by REF's event (NULL: none). X's open 2D job goes
 * first: until it is submitted its BOs carry no fence of it, and the kernel reads a BO's fences at
 * the flip's ioctl. */
static void group_start(struct poulsback *pb, xf86CrtcPtr ref, uint64_t event_id)
{
    poulsback_exa_flush(pb);
    pb->flip.ref = ref;
    pb->flip.event_id = event_id;
    pb->flip.serial = group_serial(pb);
    pb->flip.back = 0;
    pb->flip.notify = pb->flip.ref_done = pb->flip.unflip = FALSE;
}

static Bool flip_pipe(struct poulsback *pb, xf86CrtcPtr crtc, uint32_t fb)
{
    struct poulsback_crtc *c = crtc->driver_private;
    if (!fb || drmModePageFlip(pb->fd, c->id, fb, DRM_MODE_PAGE_FLIP_EVENT,
                               (void *)(uintptr_t)((pb->flip.serial << 1) | c->index))) {
        if (!pb->flips_refused++)
            xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING, "page flip on CRTC %u refused: %s\n",
                       c->id, fb ? strerror(errno) : "no framebuffer");
        return FALSE;
    }
    pb->flip.crtc[c->index] = crtc;
    pb->flip.fb[c->index] = fb;
    pb->flip.pending |= 1u << c->index;
    return TRUE;
}

static Bool orphan_shown(struct poulsback *pb)
{
    xf86CrtcConfigPtr config =
        XF86_CRTC_CONFIG_PTR(xf86ScreenToScrn(pb->flip.orphan->drawable.pScreen));
    for (int i = 0; i < config->num_crtc; i++)
        if (poulsback_fb_is(pb->flip.orphan_fb,
                            ((struct poulsback_crtc *)config->crtc[i]->driver_private)->shown))
            return TRUE;
    return FALSE;
}

static void orphan_drop(struct poulsback *pb)
{
    if (pb->flip.orphan && !orphan_shown(pb)) {
        PixmapPtr orphan = pb->flip.orphan;
        pb->flip.orphan = NULL;
        dixDestroyPixmap(orphan, 0);
    }
}

static Bool all_home(struct poulsback *pb)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(((xf86CrtcPtr)pb->flip.ref)->scrn);
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr crtc = config->crtc[i];
        if (crtc->enabled && ((struct poulsback_crtc *)crtc->driver_private)->shown !=
                                 poulsback_display_home_fb(crtc))
            return FALSE;
    }
    return TRUE;
}

/* Present's flip or unflip EVENT_ID is done, and the pixmap it replaced loses the driver's
 * reference before Present drops its own in the notification, so the last drop stays the server's.
 * The notification can flip or unflip again. */
static void flip_done(struct poulsback *pb, uint64_t event_id, uint64_t ust, uint64_t msc)
{
    PixmapPtr replaced = pb->flip.held;
    pb->flip.held = pb->flip.next;
    pb->flip.next = NULL;
    if (replaced)
        dixDestroyPixmap(replaced, 0);
    present_event_notify(event_id, ust, msc);
}

/* No pipe of the group is pending. An unflip's event waits while a CRTC still shows the client's
 * buffer, because its flip home and its mode set were both refused
 * (poulsback_present_display_change). */
static void group_end(struct poulsback *pb)
{
    orphan_drop(pb);
    if (pb->flip.notify && (!pb->flip.unflip || all_home(pb))) {
        xf86CrtcPtr ref = pb->flip.ref;
        uint64_t ust = pb->flip.ust, msc = pb->flip.msc;
        pb->flip.notify = FALSE;
        if (!pb->flip.ref_done) {
            ust = msc = 0;
            get_ust_msc(ref->randr_crtc, &ust, &msc);
        }
        flip_done(pb, pb->flip.event_id, ust, msc);
    }
}

/* A held orphan's CRTCs flip home in a group nobody awaits. */
static void orphan_home(struct poulsback *pb, xf86CrtcConfigPtr config)
{
    group_start(pb, NULL, 0);
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr crtc = config->crtc[i];
        if (crtc->enabled &&
            poulsback_fb_is(pb->flip.orphan_fb,
                            ((struct poulsback_crtc *)crtc->driver_private)->shown))
            flip_pipe(pb, crtc, poulsback_display_home_fb(crtc));
    }
    if (!pb->flip.pending)
        group_end(pb);
}

/* Every enabled CRTC must be able to show the pixmap: one shown extended, through a rotation shadow
 * or on a legacy framebuffer after a refused mode set cannot. A software cursor is drawn into the
 * front only. An async flip is taken too: the base store latches at a vblank anyway, and a copy
 * would read a WC buffer (docs/internals/mesa/index.md). */
static Bool check_flip(RRCrtcPtr rrcrtc, WindowPtr window, PixmapPtr pixmap, Bool sync_flip)
{
    xf86CrtcPtr crtc = rrcrtc ? rrcrtc->devPrivate : NULL;
    xf86CrtcConfigPtr config;
    struct poulsback *pb;
    (void)window;
    (void)sync_flip;
    if (!crtc) {
        /* no pb here: count on the screen's driver */
        pb = pb_of(xf86ScreenToScrn(pixmap->drawable.pScreen));
        pb->flip_checks++;
        pb->flip_rej[0]++;
        return FALSE;
    }
    pb = pb_of(crtc->scrn);
    pb->flip_checks++;
    if (!crtc->scrn->vtSema)
        return pb->flip_rej[1]++, FALSE;
    if (pb->sprites_visible)
        return pb->flip_rej[2]++, FALSE;
    if (!crtc->enabled)
        return pb->flip_rej[3]++, FALSE;
    config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr x = config->crtc[i];
        if (!x->enabled)
            continue;
        if (!((struct poulsback_crtc *)x->driver_private)->front)
            return pb->flip_rej[3]++, FALSE;
        /* DPMS off stops the HDMI pipe, which then refuses the flip: an orphan and a copy each
         * frame. */
        if (((struct poulsback_crtc *)x->driver_private)->off)
            return pb->flip_rej[15]++, FALSE;
        if (x->rotatedData)
            return pb->flip_rej[4]++, FALSE;
        if (((struct poulsback_crtc *)x->driver_private)->ext.front.handle || x->x || x->y ||
            x->mode.HDisplay != pb->width || x->mode.VDisplay != pb->height)
            return pb->flip_rej[5]++, FALSE;
        if (!poulsback_pixmap_scanout(x, pixmap))
            return FALSE;
    }
    return TRUE;
}

/* X does not wait for the client's GPU writes: the kernel's commit work does. Every pipe's
 * framebuffer is made before the first page flip, so a refusal there flips nothing. When a pipe
 * refuses after another took the flip, those that took it flip home at their events (back, orphan)
 * and Present copies. A flip is refused while a group is pending or an orphan is held. */
static Bool flip(RRCrtcPtr rrcrtc, uint64_t event_id, uint64_t target_msc, PixmapPtr pixmap,
                 Bool sync_flip)
{
    xf86CrtcPtr crtc = rrcrtc->devPrivate;
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    struct poulsback *pb = pb_of(crtc->scrn);
    uint32_t fb[POULSBACK_PIPES] = {0};
    (void)target_msc;
    (void)sync_flip;
    if (pb->flip.pending || pb->flip.orphan || pb->flip.notify) {
        if (!pb->flip.pending && !pb->flip.notify)
            orphan_home(pb, config);
        if (!pb->flips_refused++)
            xf86DrvMsg(crtc->scrn->scrnIndex, X_WARNING, "page flip refused: one in flight\n");
        return FALSE;
    }
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr x = config->crtc[i];
        const uint32_t pipe = ((struct poulsback_crtc *)x->driver_private)->index;
        if (x->enabled && !(fb[pipe] = poulsback_pixmap_scanout(x, pixmap)))
            return pb->flips_refused++, FALSE;
    }
    group_start(pb, crtc, event_id);
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr x = config->crtc[i];
        if (!x->enabled ||
            flip_pipe(pb, x, fb[((struct poulsback_crtc *)x->driver_private)->index]))
            continue;
        if (pb->flip.pending) {
            pb->flip.back = pb->flip.pending;
            memcpy(pb->flip.orphan_fb, fb, sizeof(fb));
            pb->flip.orphan = pixmap;
            pixmap->refcnt++;
        }
        return FALSE;
    }
    if (!pb->flip.pending)
        return FALSE;
    pb->flip.notify = TRUE;
    pb->flip.next = pixmap;
    pixmap->refcnt++;
    pb->flips++;
    return TRUE;
}

/* CRTC's flip home was refused: a mode set puts the front there, with DPMS as it was. After the
 * GPU's loss, a front refused for any reason but EBUSY stops X, rather than serve a desktop nobody
 * sees. Refused otherwise, the CRTC still shows the client's buffer, and an unflip waits for a
 * later mode set. */
static void home_by_mode_set(struct poulsback *pb, xf86CrtcPtr crtc)
{
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(crtc->scrn);
    const Bool off = ((struct poulsback_crtc *)crtc->driver_private)->off;
    if (crtc->funcs->set_mode_major(crtc, &crtc->mode, crtc->rotation, crtc->x, crtc->y)) {
        for (int o = 0; off && o < config->num_output; o++)
            if (config->output[o]->crtc == crtc)
                config->output[o]->funcs->dpms(config->output[o], DPMSModeOff);
    } else if (!pb->accel && pb->mode_error != EBUSY) {
        FatalError("%s: the front cannot be shown after the GPU loss: %s\n", POULSBACK_NAME,
                   strerror(pb->mode_error));
    }
}

/* Back to the front, which Present has refreshed. The CRTCs that do not show it flip in one group,
 * and a pending orphan's group becomes the unflip's; with no pipe to flip the unflip completes
 * now. */
static void unflip(ScreenPtr screen, uint64_t event_id)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    struct poulsback *pb = pb_of(scrn);
    xf86CrtcPtr ref = NULL;
    uint64_t ust = 0, msc = 0;
    for (int i = 0; i < config->num_crtc && !ref; i++)
        if (config->crtc[i]->enabled)
            ref = config->crtc[i];
    pb->unflips++;
    /* Present unflips only with no flip of its own pending, so a pending group here is an orphan's
     * or a waiting unflip's. */
    if (ref && scrn->vtSema) {
        if (pb->flip.pending) {
            poulsback_exa_flush(pb);
            pb->flip.ref = ref;
            pb->flip.ref_done = FALSE;
            pb->flip.event_id = event_id;
        } else {
            group_start(pb, ref, event_id);
        }
        pb->flip.unflip = TRUE;
        for (int i = 0; i < config->num_crtc; i++) {
            xf86CrtcPtr crtc = config->crtc[i];
            struct poulsback_crtc *c = crtc->driver_private;
            const uint32_t home = poulsback_display_home_fb(crtc), bit = 1u << c->index;
            if (!crtc->enabled)
                continue;
            if (pb->flip.pending & bit) {
                if (pb->flip.fb[c->index] != home)
                    pb->flip.back |= bit;
                continue;
            }
            if (c->shown == home || flip_pipe(pb, crtc, home))
                continue;
            home_by_mode_set(pb, crtc);
        }
        if (pb->flip.pending || !all_home(pb)) {
            pb->flip.notify = TRUE;
            return;
        }
        pb->flip.unflip = FALSE;
    }
    if (!pb->flip.pending)
        orphan_drop(pb);
    for (int i = 0; i < config->num_crtc && !ref; i++)
        if (config->crtc[i]->enabled)
            ref = config->crtc[i];
    if (ref)
        get_ust_msc(ref->randr_crtc, &ust, &msc);
    flip_done(pb, event_id, ust, msc);
}

static present_screen_info_rec present_info = {
    .version = PRESENT_SCREEN_INFO_VERSION,
    .get_crtc = get_crtc,
    .get_ust_msc = get_ust_msc,
    .queue_vblank = queue_vblank,
    .abort_vblank = abort_vblank,
    .flush = flush,
    .capabilities = PresentCapabilityAsync,
    .check_flip = check_flip,
    .flip = flip,
    .unflip = unflip,
};

/* The screen drmHandleEvent serves, as its handlers take no context. A handler can run drm_readable
 * again (Present's notify, an unflip, its mode set's settle), so each call restores the one it
 * found. */
static struct poulsback *serving;

static void vblank_event(int fd, unsigned int sequence, unsigned int sec, unsigned int usec,
                         void *user_data)
{
    uint32_t serial = (uint32_t)(uintptr_t)user_data;
    struct vblank *v, *next;
    (void)fd;
    xorg_list_for_each_entry_safe(v, next, &serving->vblanks, link)
    {
        if (v->serial != serial)
            continue;
        xorg_list_del(&v->link);
        if (!v->aborted)
            present_event_notify(v->event_id, ust_of(sec, usec),
                                 msc_of(v->crtc->driver_private, sequence));
        free(v);
        return;
    }
}

/* The CRTC shows its flip's target now. A back pipe flips home, and the group ends with its last
 * pending pipe. */
static void flip_event(int fd, unsigned int sequence, unsigned int sec, unsigned int usec,
                       void *user_data)
{
    struct poulsback *pb = serving;
    const uint32_t data = (uint32_t)(uintptr_t)user_data, pipe = data & 1u, bit = 1u << pipe;
    xf86CrtcPtr crtc;
    struct poulsback_crtc *c;
    uint64_t msc;
    (void)fd;
    if (!(pb->flip.pending & bit) || data >> 1 != pb->flip.serial)
        return;
    crtc = pb->flip.crtc[pipe];
    c = crtc->driver_private;
    msc = msc_of(c, sequence);
    pb->flip.pending &= ~bit;
    c->shown = pb->flip.fb[pipe];
    if (crtc == pb->flip.ref) {
        pb->flip.ust = ust_of(sec, usec);
        pb->flip.msc = msc;
        pb->flip.ref_done = TRUE;
    }
    if (pb->flip.back & bit) {
        const uint32_t home = poulsback_display_home_fb(crtc);
        pb->flip.back &= ~bit;
        if (c->shown != home) {
            poulsback_exa_flush(pb);
            /* Off the VT, EnterVT's mode sets put the front back. */
            if (!flip_pipe(pb, crtc, home) && crtc->scrn->vtSema)
                home_by_mode_set(pb, crtc);
        }
    }
    if (!pb->flip.pending)
        group_end(pb);
}

static void drm_readable(int fd, int ready, void *data)
{
    drmEventContext context = {
        .version = 2, .vblank_handler = vblank_event, .page_flip_handler = flip_event};
    struct poulsback *outer = serving;
    (void)ready;
    serving = data;
    drmHandleEvent(fd, &context);
    serving = outer;
}

void poulsback_present_display_change(struct poulsback *pb)
{
    if (!pb->flip.pending && pb->flip.notify && pb->flip.unflip)
        group_end(pb);
}

Bool poulsback_present_screen_init(ScreenPtr screen, struct poulsback *pb)
{
    xorg_list_init(&pb->vblanks);
    return SetNotifyFd(pb->fd, drm_readable, X_NOTIFY_READ, pb) &&
           present_screen_init(screen, &present_info);
}

void poulsback_present_close_screen(struct poulsback *pb)
{
    struct vblank *v, *next;
    static const char *const reason[] = {
        "nocrtc",    "vtsema",    "cursor", "disabled", "rotated", "extended", "nobo",  "front",
        "noscanout", "fbrefused", "size",   "pitch",    "format",  "addfb",    "nogpu", "dpmsoff"};
    _Static_assert(sizeof(reason) / sizeof(reason[0]) ==
                       sizeof(pb->flip_rej) / sizeof(pb->flip_rej[0]),
                   "one name per flip rejection reason");
    char rejected[512];
    size_t used = 0;
    for (size_t i = 0; i < sizeof(reason) / sizeof(reason[0]) && used < sizeof(rejected); i++)
        used += (size_t)snprintf(rejected + used, sizeof(rejected) - used, " %s %lu", reason[i],
                                 pb->flip_rej[i]);
    xf86Msg(X_INFO,
            "%s: Present: %lu flips, %lu unflips, %lu flips refused, %lu check_flip calls, "
            "rejected:%s\n",
            POULSBACK_NAME, pb->flips, pb->unflips, pb->flips_refused, pb->flip_checks, rejected);
    RemoveNotifyFd(pb->fd);
    /* No group outlives its generation, or a later one's mode set would wait for it. Its pixmaps
     * cannot be destroyed here, since X has freed EXA's privates: CloseScreen releases their
     * BOs. */
    pb->flip.pending = pb->flip.back = 0;
    pb->flip.notify = pb->flip.unflip = FALSE;
    pb->flip.orphan = pb->flip.next = pb->flip.held = NULL;
    xorg_list_for_each_entry_safe(v, next, &pb->vblanks, link)
    {
        xorg_list_del(&v->link);
        free(v);
    }
}

/* Waits at most 100 ms for the flip group: a flip ends at the vblank after the client's GPU writes
 * to its buffer. On FALSE the callers change no CRTC. A deadline, since X's SIGALRM and SIGUSR1 cut
 * a poll short. */
Bool poulsback_present_settle(struct poulsback *pb)
{
    struct pollfd event = {.fd = pb->fd, .events = POLLIN};
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
        return !pb->flip.pending;
    const int64_t deadline = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000 + 100;
    while (pb->flip.pending && !clock_gettime(CLOCK_MONOTONIC, &now)) {
        const int64_t left = deadline - ((int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
        if (left <= 0)
            break;
        if (poll(&event, 1, (int)left) == 1)
            drm_readable(pb->fd, 0, pb);
    }
    return !pb->flip.pending;
}

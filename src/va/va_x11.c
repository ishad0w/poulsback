// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* vaPutSurface on an X11 display (docs/internals/video/va-driver.md#zero-copy-playback-on-x11).
 *
 * 3D path: the frame is drawn into the next of a drawable's PB_VA_PRESENT_RING BGRX buffers, which
 * have the size of the destination rectangle, and Present shows the buffer at the rectangle's
 * origin: a copy, or a flip for a screen-sized one. The BOs' implicit fences order the decode, the
 * draw and the server's read. A buffer is reused only after its IdleNotify, which also paces the
 * player.
 *
 * Overlay path, tried first: the surface's BO, imported once as a DRI3 pixmap, is put on the
 * overlay plane with the Xv private image PBS1 (include/poulsback/poulsback_pbs1.h, which also
 * gives the meaning of each refusal). A refused frame is drawn on the 3D path; a frame drawn into
 * the plane's window stops the plane first. A surface the plane showed is written again only after
 * the plane stopped reading it: the kernel's display wait, or a time bound after the image was
 * replaced. A writer whose wait ends without that gets VA_STATUS_ERROR_SURFACE_BUSY; a decode
 * target whose BO nothing shares gets a new BO instead. */

#include "../../include/poulsback/poulsback_pbs1.h"
#include "poulsback_va.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TARGET_DEPTH 24u

static uint32_t target_pitch(uint32_t width)
{
    return (width * 4u + 127u) & ~127u;
}

static void free_slot(struct pb_va_driver *drv, struct pb_va_present_slot *slot)
{
    if (slot->pixmap)
        drv->x11->free_pixmap(drv->x11->user, drv->x11_dpy, slot->pixmap);
    if (slot->bo.handle)
        drv->ops.bo_free(drv->ops.user, drv->drm_fd, &slot->bo);
    memset(slot, 0, sizeof(*slot));
}

/* POULSBACK_TRACE: this thread's vaPutSurface so far, the time of each part and which parts ran. */
static _Thread_local uint64_t put_part_ns[PB_VA_TIMES];
static _Thread_local uint32_t put_parts;

/* START 0: untraced. */
static void put_part(const struct pb_va_driver *drv, enum pb_va_time which, uint64_t start)
{
    if (!start)
        return;
    put_part_ns[which] += pb_va_time_start(drv) - start;
    put_parts |= 1u << which;
}

static bool overlay_transport(const struct pb_va_driver *drv)
{
    const struct pb_va_x11_ops *x = drv->x11;
    const struct pb_va_ops *o = &drv->ops;
    return x->xv_open && x->xv_grab && x->xv_put && x->xv_stop && x->xv_close && x->opaque &&
           x->viewable && o->bo_display_wait_supported && o->bo_display_wait && o->clock_ns &&
           o->sleep_until_ns;
}

/* The overlay ports the process holds. Two VA displays on one X Display are one X client, so the
 * server's grab cannot keep them apart, and a put to a second window would move the plane and leave
 * the first window's key bare. The port is grabbed while a display of the process shows or sends a
 * frame on it. GrabPort and UngrabPort run with the table unlocked and the entry busy. */
struct overlay_owner {
    void *dpy;       /* NULL: a free entry */
    uint32_t port;   /* the grabbed port */
    uint32_t window; /* the window it shows */
    uint32_t holders;
    bool busy;           /* its GrabPort or UngrabPort is on its way */
    uint64_t check_ns;   /* the next check that the window is still shown */
    uint64_t generation; /* new at each grab and takeover: older shares are void */
};
static struct overlay_owner overlay_owners[PB_VA_OVERLAY_DISPLAYS];
static uint64_t overlay_generation; /* the last one given; never reused */
static pthread_mutex_t overlay_owners_lock = PTHREAD_MUTEX_INITIALIZER;

static struct overlay_owner *owner_of(const struct pb_va_driver *drv)
{
    for (uint32_t i = 0; i < PB_VA_OVERLAY_DISPLAYS; i++)
        if (overlay_owners[i].dpy == drv->x11_dpy && overlay_owners[i].port == drv->overlay.port)
            return &overlay_owners[i];
    return NULL;
}

static void overlay_replaced(struct pb_va_driver *drv);

/* A takeover by another window voided this display's share: the plane is the other window's now, so
 * the state goes without XvStopVideo and UngrabPort. True when it did. */
static bool overlay_stale(struct pb_va_driver *drv)
{
    struct pb_va_overlay *o = &drv->overlay;
    if (!o->session)
        return false;
    pthread_mutex_lock(&overlay_owners_lock);
    const struct overlay_owner *e = owner_of(drv);
    const bool stale = !e || e->generation != o->generation;
    pthread_mutex_unlock(&overlay_owners_lock);
    if (stale) {
        o->session = false;
        o->plane_on = false;
        overlay_replaced(drv);
    }
    return stale;
}

/* Takes a share of the port for WINDOW: 0, or the reason for the 3D path. */
static int overlay_claim(struct pb_va_driver *drv, uint32_t window)
{
    struct pb_va_overlay *o = &drv->overlay;
    const uint64_t now = drv->ops.clock_ns(drv->ops.user);
    int why = 0;
    bool voided = false;
    (void)overlay_stale(drv);
    pthread_mutex_lock(&overlay_owners_lock);
    struct overlay_owner *e = owner_of(drv);
    if (e) {
        if (e->busy) /* the port changes hands */
            why = PB_VA_OVERLAY_GRABBED;
        else if (e->window != window)
            why = PB_VA_OVERLAY_OTHER_WINDOW;
        else if (!o->session || o->generation != e->generation) { /* none, or a voided one */
            voided = o->session; /* voided since overlay_stale: cleaned up below */
            e->holders++, o->session = true, o->generation = e->generation;
        }
        e = NULL;
    } else {
        for (uint32_t i = 0; !e && i < PB_VA_OVERLAY_DISPLAYS; i++)
            if (!overlay_owners[i].dpy)
                e = &overlay_owners[i];
        if (!e)
            why = PB_VA_OVERLAY_NO_PORT;
        else if (now < o->grab_retry_ns)
            why = PB_VA_OVERLAY_GRABBED, e = NULL;
        else
            *e = (struct overlay_owner){drv->x11_dpy,        o->port, window, 0u, true, 0u,
                                        ++overlay_generation};
    }
    pthread_mutex_unlock(&overlay_owners_lock);
    if (voided) {
        o->plane_on = false;
        overlay_replaced(drv);
    }
    if (!e)
        return why;
    const uint64_t asked = pb_va_time_start(drv);
    const int rc = drv->x11->xv_grab(drv->x11->user, drv->x11_dpy, o->port, true);
    put_part(drv, PB_VA_TIME_PUT_X, asked);
    pthread_mutex_lock(&overlay_owners_lock);
    if (rc) {
        memset(e, 0, sizeof(*e));
    } else {
        e->holders = 1u, e->busy = false;
        o->session = true;
        o->generation = e->generation;
    }
    pthread_mutex_unlock(&overlay_owners_lock);
    if (!rc)
        return 0;
    /* Another client's port, or no reply. */
    o->grab_retry_ns = now + PB_VA_OVERLAY_REGRAB_NS;
    return PB_VA_OVERLAY_GRABBED;
}

/* Gives this display's share back once the plane is off and no put is on its way; the last share
 * ungrabs the port. Another display may void the share at any time (its own drv->lock), so the
 * generation is checked in the section that counts the share down. */
static void overlay_unclaim(struct pb_va_driver *drv)
{
    struct pb_va_overlay *o = &drv->overlay;
    if (!o->session)
        return;
    pthread_mutex_lock(&overlay_owners_lock);
    struct overlay_owner *e = owner_of(drv);
    const bool live = e && e->generation == o->generation;
    const bool last = live && !--e->holders;
    if (live)
        o->session = false;
    if (last)
        e->busy = true;
    pthread_mutex_unlock(&overlay_owners_lock);
    if (!live)
        (void)overlay_stale(drv);
    if (!last)
        return;
    const uint64_t asked = pb_va_time_start(drv);
    drv->x11->xv_grab(drv->x11->user, drv->x11_dpy, o->port, false);
    put_part(drv, PB_VA_TIME_PUT_X, asked);
    pthread_mutex_lock(&overlay_owners_lock);
    memset(e, 0, sizeof(*e));
    pthread_mutex_unlock(&overlay_owners_lock);
}

/* Gives the port to WINDOW when the window that holds the plane is gone or hidden (asked at most
 * once a second). The table then names WINDOW with a new generation and no shares: old holders give
 * theirs up at their next step (overlay_stale). A shown window without new frames (a paused player)
 * keeps the plane. */
static bool overlay_takeover(struct pb_va_driver *drv, uint32_t window)
{
    const uint64_t now = drv->ops.clock_ns(drv->ops.user);
    pthread_mutex_lock(&overlay_owners_lock);
    struct overlay_owner *e = owner_of(drv);
    const bool check = e && e->holders && !e->busy && e->window != window && now >= e->check_ns;
    const uint32_t shown = check ? e->window : 0u;
    if (check)
        e->check_ns = now + PB_VA_OVERLAY_OWNER_CHECK_NS;
    pthread_mutex_unlock(&overlay_owners_lock);
    const uint64_t asked = pb_va_time_start(drv);
    const bool viewable = check && drv->x11->viewable(drv->x11->user, drv->x11_dpy, shown);
    put_part(drv, PB_VA_TIME_PUT_X, check ? asked : 0u);
    if (!check || viewable)
        return false;
    pthread_mutex_lock(&overlay_owners_lock);
    e = owner_of(drv);
    const bool taken = e && e->holders && !e->busy && e->window == shown;
    if (taken)
        e->window = window, e->holders = 0u, e->generation = ++overlay_generation;
    pthread_mutex_unlock(&overlay_owners_lock);
    return taken;
}

/* A frame for WINDOW would be refused before the put, so its decode need not finish first. */
static bool overlay_refused_now(struct pb_va_driver *drv, uint32_t window)
{
    const struct pb_va_overlay *o = &drv->overlay;
    const uint64_t now = drv->ops.clock_ns(drv->ops.user);
    if (!o->session && now < o->grab_retry_ns)
        return true;
    pthread_mutex_lock(&overlay_owners_lock);
    const struct overlay_owner *e = owner_of(drv);
    const bool other = e && e->holders && e->window != window && now < e->check_ns;
    pthread_mutex_unlock(&overlay_owners_lock);
    return other;
}

/* The plane reads the replaced image until the next vblank's load at the latest. A destroyed
 * surface's pixmap goes now. */
static void overlay_replaced(struct pb_va_driver *drv)
{
    struct pb_va_overlay *o = &drv->overlay;
    struct pb_va_surface *s = o->current ? pb_va_lookup_surface(drv, o->current) : NULL;
    if (s && s->overlay_shown)
        s->overlay_release_ns = drv->ops.clock_ns(drv->ops.user) + PB_VA_OVERLAY_TIMED_RELEASE_NS;
    o->current = 0;
    if (o->deferred_pixmap)
        drv->x11->free_pixmap(drv->x11->user, drv->x11_dpy, o->deferred_pixmap);
    o->deferred_pixmap = 0;
}

/* The plane is off, by a refusal or a stop. */
static void overlay_off(struct pb_va_driver *drv)
{
    drv->overlay.plane_on = false;
    overlay_replaced(drv);
    if (!drv->overlay.sending)
        overlay_unclaim(drv);
}

static void overlay_x_stop(struct pb_va_driver *drv)
{
    const uint64_t asked = pb_va_time_start(drv);
    drv->x11->xv_stop(drv->x11->user, drv->x11_dpy, drv->overlay.port, drv->overlay.drawable);
    put_part(drv, PB_VA_TIME_PUT_X, asked);
}

static void overlay_stop(struct pb_va_driver *drv)
{
    struct pb_va_overlay *o = &drv->overlay;
    if (overlay_stale(drv))
        return; /* another window's plane now */
    if (o->plane_on)
        overlay_x_stop(drv);
    overlay_off(drv);
}

/* Waits for another thread's put, with the lock dropped, so that this frame neither moves the plane
 * nor draws over the key under it. False at vaTerminate. */
static bool overlay_idle(struct pb_va_driver *drv)
{
    const uint64_t start = drv->overlay.sending ? pb_va_time_start(drv) : 0u;
    while (drv->overlay.sending && !drv->terminating) {
        pb_va_wait_pic_locked(drv);
    }
    put_part(drv, PB_VA_TIME_PUT_IDLE, start);
    return !drv->terminating;
}

static void overlay_queue_orphan_pixmap(struct pb_va_overlay *o, uint32_t pixmap)
{
    if (pixmap && o->orphan_pixmap_count < PB_VA_MAX_SURFACES)
        o->orphan_pixmaps[o->orphan_pixmap_count++] = pixmap;
}

static void overlay_drain_orphans(struct pb_va_driver *drv)
{
    struct pb_va_overlay *o = &drv->overlay;
    for (uint32_t i = 0; i < o->orphan_pixmap_count; i++)
        drv->x11->free_pixmap(drv->x11->user, drv->x11_dpy, o->orphan_pixmaps[i]);
    o->orphan_pixmap_count = 0;
}

static void overlay_close(struct pb_va_driver *drv)
{
    struct pb_va_overlay *o = &drv->overlay;
    overlay_stop(drv);
    overlay_drain_orphans(drv);
    if (o->port_state > 0)
        drv->x11->xv_close(drv->x11->user, drv->x11_dpy, o->gc);
    o->port_state = 0;
    o->drawable = 0;
}

static void close_ring(struct pb_va_driver *drv, struct pb_va_present_ring *ring)
{
    if (ring->drawable && ring->drawable == drv->overlay.drawable)
        overlay_stop(drv);
    for (uint32_t i = 0; i < PB_VA_PRESENT_RING; i++) {
        free_slot(drv, &ring->slot[i]);
        free_slot(drv, &ring->retired[i]);
    }
    if (ring->bob_bo.handle)
        drv->ops.bo_free(drv->ops.user, drv->drm_fd, &ring->bob_bo);
    if (ring->queue)
        drv->x11->unwatch(drv->x11->user, drv->x11_dpy, ring->drawable, ring->queue);
    memset(ring, 0, sizeof(*ring));
}

static void slot_idle(struct pb_va_driver *drv, struct pb_va_present_ring *ring, uint32_t pixmap)
{
    for (uint32_t i = 0; i < PB_VA_PRESENT_RING; i++)
        if (ring->slot[i].pixmap == pixmap)
            ring->slot[i].busy = false;
    for (uint32_t i = 0; i < ring->retired_count;) {
        if (ring->retired[i].pixmap == pixmap) {
            free_slot(drv, &ring->retired[i]);
            ring->retired[i] = ring->retired[--ring->retired_count];
            memset(&ring->retired[ring->retired_count], 0, sizeof(ring->retired[0]));
        } else {
            i++;
        }
    }
}

static bool pump(struct pb_va_driver *drv, struct pb_va_present_ring *ring, bool block)
{
    for (;;) {
        uint32_t pixmap = 0, width = 0, height = 0;
        const int ev = drv->x11->next_event(drv->x11->user, drv->x11_dpy, ring->queue, block,
                                            &pixmap, &width, &height);
        if (ev < 0)
            return false;
        if (ev == 0)
            return true;
        if (ev == 1)
            slot_idle(drv, ring, pixmap);
        else if (ev == 2) { /* the screen may have changed too: read both sizes again */
            ring->geometry_valid = false;
            ring->overlay_backoff = 0; /* the overlay may take the new placement */
            ring->overlay_opaque = 0;  /* read again */
        }
        block = false;
    }
}

/* Busy buffers wait on the retired list for their IdleNotify. */
static void retire(struct pb_va_driver *drv, struct pb_va_present_ring *ring)
{
    for (uint32_t i = 0; i < PB_VA_PRESENT_RING; i++) {
        struct pb_va_present_slot *slot = &ring->slot[i];
        if (slot->busy && ring->retired_count < PB_VA_PRESENT_RING)
            ring->retired[ring->retired_count++] = *slot;
        else
            free_slot(drv, slot);
        memset(slot, 0, sizeof(*slot));
    }
}

static struct pb_va_present_ring *find_ring(struct pb_va_driver *drv, uint32_t drawable)
{
    for (uint32_t i = 0; i < PB_VA_PRESENT_DRAWABLES; i++)
        if (drv->rings[i].in_use && drv->rings[i].drawable == drawable)
            return &drv->rings[i];
    return NULL;
}

/* Only for a DRAWABLE without a ring, and for a frame that is shown. */
static struct pb_va_present_ring *open_ring(struct pb_va_driver *drv, uint32_t drawable)
{
    struct pb_va_present_ring *free_ring = NULL;
    for (uint32_t i = 0; i < PB_VA_PRESENT_DRAWABLES && !free_ring; i++)
        if (!drv->rings[i].in_use)
            free_ring = &drv->rings[i];
    if (!free_ring) /* every ring is taken: the drawable's ID picks the one that goes */
        close_ring(drv, free_ring = &drv->rings[drawable % PB_VA_PRESENT_DRAWABLES]);
    free_ring->queue = drv->x11->watch(drv->x11->user, drv->x11_dpy, drawable);
    if (!free_ring->queue)
        return NULL;
    free_ring->in_use = true;
    free_ring->drawable = drawable;
    drv->present.rings++;
    return free_ring;
}

static bool slot_alloc(struct pb_va_driver *drv, struct pb_va_present_ring *ring,
                       struct pb_va_present_slot *slot)
{
    const uint64_t bytes = ((uint64_t)ring->pitch * ring->height + 4095u) & ~UINT64_C(4095);
    if (bytes > UINT32_MAX || !drv->ops.bo_alloc_target(drv->ops.user, drv->drm_fd, (uint32_t)bytes,
                                                        ring->scanout, &slot->bo))
        return false;
    const int fd = drv->ops.bo_export_dmabuf(drv->ops.user, drv->drm_fd, slot->bo.handle);
    const uint64_t asked = pb_va_time_start(drv);
    if (fd >= 0)
        slot->pixmap =
            drv->x11->pixmap_from_fd(drv->x11->user, drv->x11_dpy, ring->drawable, fd, ring->width,
                                     ring->height, ring->pitch, ring->depth);
    put_part(drv, PB_VA_TIME_PUT_X, fd >= 0 ? asked : 0u);
    if (!slot->pixmap) {
        free_slot(drv, slot);
        return false;
    }
    return true;
}

static bool covers(const struct pb_va_rect *clip, uint32_t n, uint32_t width, uint32_t height)
{
    for (uint32_t i = 0; i < n; i++)
        if (!clip[i].x && !clip[i].y && clip[i].width == width && clip[i].height == height)
            return true;
    return false;
}

static bool rect_ok(const struct pb_va_rect *r, uint32_t width, uint32_t height)
{
    return r->width && r->height && r->x >= 0 && r->y >= 0 && (uint64_t)r->x + r->width <= width &&
           (uint64_t)r->y + r->height <= height;
}

/* The scratch NV12 BO grows on demand. */
static VAStatus bob_field(struct pb_va_driver *drv, struct pb_va_present_ring *ring,
                          const struct pb_va_surface *surface, uint8_t field)
{
    if (ring->bob_bo.handle && ring->bob_bo.size < surface->bo.size)
        drv->ops.bo_free(drv->ops.user, drv->drm_fd, &ring->bob_bo);
    if (!ring->bob_bo.handle && !drv->ops.bo_alloc_target(drv->ops.user, drv->drm_fd,
                                                          surface->bo.size, false, &ring->bob_bo))
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    const struct pb_va_bob_surface surf = {surface->stride, surface->chroma_offset, surface->width,
                                           surface->height};
    const struct pb_va_bob_draw bob = {
        .src_handle = surface->bo.handle,
        .src_gpu_va = surface->bo.gpu_va,
        .dst_handle = ring->bob_bo.handle,
        .dst_gpu_va = ring->bob_bo.gpu_va,
        .dst_size = ring->bob_bo.size,
        .job = {.src = surf,
                .out = surf,
                .width = surface->width,
                .height = surface->height,
                .field = field},
    };
    const int rc = drv->ops.draw_bob(drv->ops.user, drv->drm_fd, &drv->draw_state, &bob);
    /* Only the next GPU draw reads the scratch, ordered by its reservation: no wait. */
    const int done = drv->ops.draw_bob_check(drv->ops.user, drv->draw_state, false);
    return (rc || done) ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
}

/* A framebuffer's size is even: the added row or column is the surface's own padding. */
static uint32_t even_up(uint32_t v)
{
    return (v + 1u) & ~1u;
}

/* The plane's source starts and sizes are even. */
static bool overlay_eligible(const struct pb_va_surface *s, const struct pb_va_rect *src,
                             unsigned int flags, uint32_t clip_count)
{
    return !(flags & (VA_TOP_FIELD | VA_BOTTOM_FIELD)) && !clip_count && !((uint32_t)src->x & 1u) &&
           !((uint32_t)src->y & 1u) && !(src->width & 1u) && !(src->height & 1u) &&
           even_up(s->width) <= s->aligned_width && even_up(s->height) <= s->aligned_height &&
           even_up(s->width) <= POULSBACK_PBS1_MAX_WIDTH &&
           even_up(s->height) <= POULSBACK_PBS1_MAX_HEIGHT;
}

/* 0 found; -1 none, probed again after PB_VA_OVERLAY_REPROBE_NS, or at once for another root. */
static int overlay_port(struct pb_va_driver *drv, uint32_t window, uint32_t root)
{
    struct pb_va_overlay *o = &drv->overlay;
    if (o->port_state && o->root != root)
        overlay_close(drv);
    if (o->port_state > 0)
        return 0;
    const uint64_t now = drv->ops.clock_ns(drv->ops.user);
    if (o->port_state < 0 && now < o->retry_ns)
        return -1;
    uint32_t port = 0, gc = 0;
    o->root = root;
    const uint64_t asked = pb_va_time_start(drv);
    const int failed = drv->x11->xv_open(drv->x11->user, drv->x11_dpy, window, root, &port, &gc);
    put_part(drv, PB_VA_TIME_PUT_X, asked);
    if (failed) {
        o->port_state = -1;
        o->retry_ns = now + PB_VA_OVERLAY_REPROBE_NS;
        return -1;
    }
    o->port_state = 1;
    o->port = port, o->gc = gc;
    return 0;
}

/* 0: not known, or due to be read again. */
static int overlay_opacity_known(const struct pb_va_driver *drv,
                                 const struct pb_va_present_ring *ring)
{
    return ring->overlay_opaque && drv->ops.clock_ns(drv->ops.user) < ring->opacity_check_ns
               ? ring->overlay_opaque
               : 0;
}

/* An opacity change sends no event we select, so the verdict holds for a second at most. */
static bool overlay_opaque(struct pb_va_driver *drv, struct pb_va_present_ring *ring)
{
    if (!overlay_opacity_known(drv, ring)) {
        const uint64_t asked = pb_va_time_start(drv);
        ring->overlay_opaque =
            drv->x11->opaque(drv->x11->user, drv->x11_dpy, ring->drawable) ? 1 : -1;
        put_part(drv, PB_VA_TIME_PUT_X, asked);
        ring->opacity_check_ns = drv->ops.clock_ns(drv->ops.user) + PB_VA_OVERLAY_OPACITY_CHECK_NS;
    }
    return ring->overlay_opaque > 0;
}

/* The surface's whole BO as a depth-24, 32-bpp container of the NV12 pitch; 0: refused. */
static uint32_t overlay_pixmap(struct pb_va_driver *drv, struct pb_va_surface *s, uint32_t window)
{
    if (s->overlay_pixmap || s->bo.size % s->stride)
        return s->overlay_pixmap;
    const int fd = drv->ops.bo_export_dmabuf(drv->ops.user, drv->drm_fd, s->bo.handle);
    if (fd < 0)
        return 0;
    const uint64_t asked = pb_va_time_start(drv);
    s->overlay_pixmap =
        drv->x11->pixmap_from_fd(drv->x11->user, drv->x11_dpy, window, fd, s->stride / 4u,
                                 s->bo.size / s->stride, s->stride, POULSBACK_PBS1_DEPTH);
    put_part(drv, PB_VA_TIME_PUT_X, asked);
    drv->overlay.counters.imports += s->overlay_pixmap != 0;
    return s->overlay_pixmap;
}

/* Drops DRV's lock for the round trip, as the X server may wait up to one refresh for the plane's
 * previous load. Meanwhile o->sending keeps other puts off the port, and the surface's destruction
 * keeps its pixmap. Returns the X error code; -1 when the connection failed. */
static int overlay_send(struct pb_va_driver *drv, const struct pb_va_surface *s, uint32_t window,
                        const struct pb_va_rect *src, const struct pb_va_rect *dst,
                        unsigned int flags)
{
    struct pb_va_overlay *o = &drv->overlay;
    const struct poulsback_pbs1 image = {
        .magic = POULSBACK_PBS1_FOURCC,
        .pixmap = s->overlay_pixmap,
        .pitch = s->stride,
        .chroma_offset = s->chroma_offset,
        .flags = (flags & VA_SRC_COLOR_MASK) == VA_SRC_BT709 ? POULSBACK_PBS1_BT709 : 0u,
    };
    const struct pb_va_rect crop = *src, at = *dst;
    const uint32_t port = o->port, gc = o->gc;
    const uint32_t width = even_up(s->width), height = even_up(s->height);
    o->sending = s->hdr.id;
    const uint64_t start = pb_va_time_start(drv);
    pb_va_unlock_for_wait(drv);
    const int err = drv->x11->xv_put(drv->x11->user, drv->x11_dpy, port, gc, window, &image, width,
                                     height, &crop, &at);
    pb_va_relock_after_wait(drv);
    put_part(drv, PB_VA_TIME_PUT_XV, start);
    o->sending = 0;
    pthread_cond_broadcast(&drv->pic_cond); /* the puts waiting in overlay_idle */
    return err;
}

/* Whether the overlay may take the frame, so that finishing its decode first is worth it. A window
 * last read as translucent is no candidate even when that verdict is due again: overlay_put reads
 * it, so such a window's put never waits for its decode here. */
static bool overlay_candidate(struct pb_va_driver *drv, const struct pb_va_surface *s,
                              uint32_t drawable, const struct pb_va_rect *src, uint32_t clip_count,
                              unsigned int flags)
{
    const struct pb_va_overlay *o = &drv->overlay;
    const struct pb_va_present_ring *ring = find_ring(drv, drawable);
    return drv->x11 && overlay_transport(drv) &&
           (o->port_state >= 0 || drv->ops.clock_ns(drv->ops.user) >= o->retry_ns) &&
           overlay_eligible(s, src, flags, clip_count) &&
           !(ring && (ring->overlay_never || ring->overlay_backoff || ring->overlay_opaque < 0)) &&
           !overlay_refused_now(drv, drawable);
}

/* The pixmap of a surface destroyed during the put stays only while the plane shows it. */
static void overlay_sent_pixmap(struct pb_va_driver *drv, uint32_t window, bool shown)
{
    struct pb_va_overlay *o = &drv->overlay;
    if (!o->sending_pixmap)
        return;
    if (shown && o->port_state > 0) {
        overlay_replaced(drv);
        o->deferred_pixmap = o->sending_pixmap;
        o->drawable = window;
        o->plane_on = true;
    } else {
        overlay_off(drv);
        drv->x11->free_pixmap(drv->x11->user, drv->x11_dpy, o->sending_pixmap);
    }
    o->sending_pixmap = 0;
}

/* 1: the plane took the frame. 0: it goes to the 3D path, counted by reason. -1: the surface, the
 * ring or the display went away while the lock was dropped. Looks *RING_IO and *SURFACE_IO up
 * again. */
static int overlay_put(struct pb_va_driver *drv, struct pb_va_present_ring **ring_io,
                       struct pb_va_surface **surface_io, const struct pb_va_rect *src,
                       const struct pb_va_rect *dst, uint32_t clip_count, unsigned int flags)
{
    struct pb_va_overlay *o = &drv->overlay;
    struct pb_va_overlay_counters *n = &o->counters;
    const uint32_t window = (*ring_io)->drawable;
    const VASurfaceID id = (*surface_io)->hdr.id;
    if (!overlay_transport(drv))
        return ++n->sgx[PB_VA_OVERLAY_NO_PORT], 0;
    if (o->sending) {
        const bool idle = overlay_idle(drv);
        *surface_io = pb_va_lookup_surface(drv, id);
        *ring_io = find_ring(drv, window);
        if (!idle || !*surface_io || !*ring_io)
            return -1;
    }
    struct pb_va_present_ring *ring = *ring_io;
    struct pb_va_surface *surface = *surface_io;
    if (!overlay_eligible(surface, src, flags, clip_count))
        return ++n->sgx[PB_VA_OVERLAY_INELIGIBLE], 0;
    if (ring->overlay_never)
        return ++n->sgx[PB_VA_OVERLAY_NEVER], 0;
    if (ring->overlay_backoff) {
        ring->overlay_backoff--;
        return ++n->sgx[PB_VA_OVERLAY_BACKOFF], 0;
    }
    if (overlay_port(drv, window, ring->root))
        return ++n->sgx[PB_VA_OVERLAY_NO_PORT], 0;
    if (!overlay_opaque(drv, ring))
        return ++n->sgx[PB_VA_OVERLAY_TRANSLUCENT], 0;
    int why = overlay_claim(drv, window);
    if (why == PB_VA_OVERLAY_OTHER_WINDOW && overlay_takeover(drv, window)) {
        if (o->session && o->plane_on && o->drawable != window) /* our own, on the hidden window */
            overlay_x_stop(drv);
        why = overlay_claim(drv, window);
    }
    if (why)
        return ++n->sgx[why], 0;
    if (surface->submitted || !overlay_pixmap(drv, surface, window)) {
        /* The decode did not finish in time, or the import was refused, which is for good. */
        ring->overlay_never |= !surface->submitted;
        if (!o->plane_on)
            overlay_unclaim(drv);
        return ++n->sgx[PB_VA_OVERLAY_FAILED], 0;
    }
    const int err = overlay_send(drv, surface, window, src, dst, flags);
    surface = pb_va_lookup_surface(drv, id);
    ring = find_ring(drv, window);
    *surface_io = surface;
    *ring_io = ring;
    const bool detached = o->sending_pixmap != 0;
    overlay_sent_pixmap(drv, window, err == POULSBACK_PBS1_SHOWN);
    if (err == POULSBACK_PBS1_SHOWN && (drv->terminating || !ring || o->port_state <= 0)) {
        /* The window or the display went away during the put. */
        o->plane_on = true;
        o->drawable = window;
        overlay_stop(drv);
        return -1;
    }
    if (err != POULSBACK_PBS1_SHOWN)
        overlay_off(drv); /* a refusal turned the plane off */
    if (drv->terminating || !surface || !ring)
        return -1; /* a surface destroyed meanwhile stays on the plane (its pixmap deferred) */
    if (err == POULSBACK_PBS1_SHOWN) {
        if (!o->release)
            o->release =
                drv->ops.bo_display_wait_supported(drv->ops.user, drv->drm_fd, surface->bo.handle)
                    ? 1
                    : -1;
        if (!detached) {
            if (o->current != id)
                overlay_replaced(drv);
            o->current = id;
            o->drawable = window;
            o->plane_on = true;
            surface->overlay_shown = true;
            surface->overlay_release_ns = 0;
        }
        retire(drv, ring); /* the 3D buffers go as they become idle */
        n->shown++;
        return 1;
    }
    if (err == POULSBACK_PBS1_NOT_NOW) {
        ring->overlay_backoff = PB_VA_OVERLAY_BACKOFF_FRAMES;
        n->sgx[PB_VA_OVERLAY_NOT_NOW]++;
    } else if (err == POULSBACK_PBS1_NEVER) {
        ring->overlay_never = true;
        n->sgx[PB_VA_OVERLAY_NEVER]++;
    } else if (err == POULSBACK_PBS1_BAD_RECT) {
        n->sgx[PB_VA_OVERLAY_BAD_RECT]++;
    } else { /* outside the contract */
        ring->overlay_never = true;
        n->sgx[PB_VA_OVERLAY_FAILED]++;
    }
    return 0;
}

VAStatus pb_va_overlay_release_locked(struct pb_va_driver *drv, VASurfaceID id, bool can_orphan)
{
    struct pb_va_overlay *o = &drv->overlay;
    struct pb_va_surface *s = pb_va_lookup_surface(drv, id);
    struct pb_va_overlay_counters *n = &o->counters;
    if (!s || (!s->overlay_shown && o->sending != id))
        return VA_STATUS_SUCCESS;
    const bool still_current = o->current == id || o->sending == id;
    uint64_t deadline = 0;
    const uint32_t handle = s->bo.handle;
    if (o->sending == id) {
        if (!can_orphan)
            n->refused_while_shown++;
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }
    if (o->release < 0) {
        if (!s->overlay_release_ns) { /* still the plane's image: no time bound yet */
            if (!can_orphan)
                n->refused_while_shown++;
            return VA_STATUS_ERROR_SURFACE_BUSY;
        }
        deadline = s->overlay_release_ns;
        s->overlay_shown = false;
        s->overlay_release_ns = 0;
        if (drv->ops.clock_ns(drv->ops.user) >= deadline)
            return VA_STATUS_SUCCESS;
    } else {
        /* 0: no pin left. After an error the pin may remain. */
        const int rc = drv->ops.bo_display_wait(drv->ops.user, drv->drm_fd, handle, 0);
        if (rc == 0) {
            s->overlay_shown = false;
            return VA_STATUS_SUCCESS;
        }
        if (rc < 0 || (can_orphan && still_current)) {
            if (!can_orphan)
                n->refused_while_shown++;
            return VA_STATUS_ERROR_SURFACE_BUSY;
        }
    }
    const uint64_t start = drv->ops.clock_ns(drv->ops.user);
    int rc = 0;
    pb_va_unlock_for_wait(drv);
    if (deadline)
        drv->ops.sleep_until_ns(drv->ops.user, deadline);
    else
        rc = drv->ops.bo_display_wait(drv->ops.user, drv->drm_fd, handle,
                                      PB_VA_OVERLAY_RELEASE_WAIT_NS);
    pb_va_relock_after_wait(drv);
    const uint64_t waited = drv->ops.clock_ns(drv->ops.user) - start;
    n->release_waits++;
    if (waited > n->release_wait_max_ns)
        n->release_wait_max_ns = waited;
    if (rc != 0) { /* the plane may still show it */
        if (!can_orphan)
            n->refused_while_shown++;
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }
    s = pb_va_lookup_surface(drv, id);
    if (s)
        s->overlay_shown = false;
    return VA_STATUS_SUCCESS;
}

void pb_va_overlay_detach_pixmap(struct pb_va_driver *drv, struct pb_va_surface *s)
{
    struct pb_va_overlay *o = &drv->overlay;
    const uint32_t pixmap = s->overlay_pixmap;
    s->overlay_pixmap = 0;
    s->overlay_shown = false;
    s->overlay_release_ns = 0;
    if (!pixmap)
        return;
    if (o->sending == s->hdr.id) {
        overlay_queue_orphan_pixmap(o, o->sending_pixmap);
        o->sending_pixmap = pixmap;
        if (o->current == s->hdr.id)
            o->current = 0;
        return;
    }
    if (o->current == s->hdr.id) {
        overlay_queue_orphan_pixmap(o, o->deferred_pixmap);
        o->deferred_pixmap = pixmap;
        o->current = 0;
        return;
    }
    overlay_queue_orphan_pixmap(o, pixmap);
}

void pb_va_overlay_forget(struct pb_va_driver *drv, struct pb_va_surface *s)
{
    struct pb_va_overlay *o = &drv->overlay;
    if (!s->overlay_pixmap)
        return;
    if (o->sending == s->hdr.id) { /* a put naming it is on its way: its answer decides */
        o->sending_pixmap = s->overlay_pixmap;
        if (o->current == s->hdr.id)
            o->current = 0;
        return;
    }
    if (o->current != s->hdr.id) {
        drv->x11->free_pixmap(drv->x11->user, drv->x11_dpy, s->overlay_pixmap);
        return;
    }
    /* The plane shows it: its framebuffer stays until the plane shows another image. */
    if (o->deferred_pixmap)
        drv->x11->free_pixmap(drv->x11->user, drv->x11_dpy, o->deferred_pixmap);
    o->deferred_pixmap = s->overlay_pixmap;
    o->current = 0;
}

static VAStatus put_frame(struct pb_va_driver *drv, struct pb_va_surface *surface,
                          uint32_t drawable, const struct pb_va_rect *src,
                          const struct pb_va_rect *dst, const struct pb_va_rect *clips,
                          uint32_t clip_count, unsigned int flags)
{
    if (!drv->x11 || !drv->ops.bo_alloc_target || !drv->ops.draw_nv12)
        return ++drv->present.refused, VA_STATUS_ERROR_UNIMPLEMENTED;
    const unsigned int field_flags = flags & (VA_TOP_FIELD | VA_BOTTOM_FIELD);
    if (field_flags == (VA_TOP_FIELD | VA_BOTTOM_FIELD) ||
        (field_flags && (!drv->ops.draw_bob || !drv->ops.draw_bob_check)))
        return ++drv->present.refused, VA_STATUS_ERROR_FLAG_NOT_SUPPORTED;
    if (field_flags &&
        (surface->width > PB_VA_BOB_MAX_WIDTH || surface->height > PB_VA_BOB_MAX_HEIGHT))
        return ++drv->present.refused, VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    if (field_flags && surface->stride > PB_VA_BOB_MAX_STRIDE)
        return ++drv->present.refused, VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!drawable || !rect_ok(src, surface->width, surface->height) ||
        clip_count > PB_VA_PRESENT_MAX_CLIPS)
        return ++drv->present.refused, VA_STATUS_ERROR_INVALID_PARAMETER;

    struct pb_va_present_ring *ring = find_ring(drv, drawable);
    const uint64_t reaped = pb_va_time_start(drv);
    const bool alive = !ring || pump(drv, ring, false);
    put_part(drv, PB_VA_TIME_PUT_SLOT, ring ? reaped : 0u);
    if (!alive) {
        close_ring(drv, ring);
        return ++drv->present.refused, VA_STATUS_ERROR_INVALID_SURFACE;
    }
    /* Read again after a ConfigureNotify, and when DST does not fit them: a resize whose
     * ConfigureNotify has not been read yet. */
    uint32_t width, height, depth, root, screen_width, screen_height;
    if (ring && ring->geometry_valid && rect_ok(dst, ring->win_width, ring->win_height)) {
        width = ring->win_width, height = ring->win_height, depth = ring->win_depth;
        root = ring->root;
        screen_width = ring->screen_width, screen_height = ring->screen_height;
    } else {
        const uint64_t asked = pb_va_time_start(drv);
        const bool known =
            drv->x11->geometry(drv->x11->user, drv->x11_dpy, drawable, &width, &height, &depth,
                               &root, &screen_width, &screen_height);
        put_part(drv, PB_VA_TIME_PUT_X, asked);
        if (!known) {
            if (ring)
                close_ring(drv, ring);
            return ++drv->present.refused, VA_STATUS_ERROR_INVALID_SURFACE;
        }
        if (ring) {
            ring->win_width = width, ring->win_height = height, ring->win_depth = depth;
            ring->root = root;
            ring->screen_width = screen_width, ring->screen_height = screen_height;
            ring->geometry_valid = true;
        }
    }
    if (depth != TARGET_DEPTH || !width || !height)
        return ++drv->present.refused, VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    if (!rect_ok(dst, width, height))
        return ++drv->present.refused, VA_STATUS_ERROR_INVALID_PARAMETER;
    struct pb_va_rect clip[PB_VA_PRESENT_MAX_CLIPS];
    uint32_t n = 0;
    for (uint32_t i = 0; i < clip_count; i++) {
        const int64_t x0 = clips[i].x > dst->x ? clips[i].x : dst->x;
        const int64_t y0 = clips[i].y > dst->y ? clips[i].y : dst->y;
        const int64_t cx1 = (int64_t)clips[i].x + clips[i].width;
        const int64_t cy1 = (int64_t)clips[i].y + clips[i].height;
        const int64_t dx1 = (int64_t)dst->x + dst->width, dy1 = (int64_t)dst->y + dst->height;
        const int64_t x1 = cx1 < dx1 ? cx1 : dx1, y1 = cy1 < dy1 ? cy1 : dy1;
        if (x1 > x0 && y1 > y0)
            /* buffer coordinates: the destination rectangle at (0, 0) */
            clip[n++] = (struct pb_va_rect){(int32_t)(x0 - dst->x), (int32_t)(y0 - dst->y),
                                            (uint32_t)(x1 - x0), (uint32_t)(y1 - y0)};
    }
    if (!clip_count) /* no rectangles (mpv): the whole destination */
        clip[n++] = (struct pb_va_rect){0, 0, dst->width, dst->height};
    if (!n) { /* fully clipped: nothing to show, and the plane's older frame goes too */
        if (drv->overlay.plane_on && drv->overlay.drawable == drawable && overlay_idle(drv))
            overlay_stop(drv);
        return VA_STATUS_SUCCESS;
    }
    if (!ring) {
        ring = open_ring(drv, drawable);
        if (!ring)
            return ++drv->present.refused, VA_STATUS_ERROR_INVALID_SURFACE;
        ring->win_width = width, ring->win_height = height, ring->win_depth = depth;
        ring->root = root;
        ring->screen_width = screen_width, ring->screen_height = screen_height;
        ring->geometry_valid = true;
    }
    const int overlay = overlay_put(drv, &ring, &surface, src, dst, clip_count, flags);
    if (overlay > 0)
        return VA_STATUS_SUCCESS;
    if (overlay < 0)
        return ++drv->present.refused, VA_STATUS_ERROR_INVALID_SURFACE;
    /* The window's clips or fields changed while the plane shows it. The PBS1 contract: a sender
     * that draws into the window stops the port first, or the colour key is gone and later overlay
     * frames stay hidden. overlay_put has waited for any put on its way. */
    if (drv->overlay.plane_on && drv->overlay.drawable == drawable)
        overlay_stop(drv);

    /* A flip shows the whole buffer: only a screen-sized one at the window's origin. */
    const bool scanout = !dst->x && !dst->y && dst->width == width && dst->height == height &&
                         width == screen_width && height == screen_height;
    if (ring->width != dst->width || ring->height != dst->height || ring->scanout != scanout) {
        if (ring->width)
            drv->present.resizes++;
        retire(drv, ring);
        ring->width = dst->width;
        ring->height = dst->height;
        ring->depth = depth;
        ring->pitch = target_pitch(dst->width);
        ring->scanout = scanout;
        ring->next = 0;
    }
    struct pb_va_present_slot *slot = &ring->slot[ring->next];
    while (slot->busy) {
        drv->present.waits++;
        const uint64_t waited = pb_va_time_start(drv);
        const bool alive_now = pump(drv, ring, true);
        put_part(drv, PB_VA_TIME_PUT_SLOT, waited);
        if (!alive_now) {
            close_ring(drv, ring);
            return ++drv->present.refused, VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }
    if (!slot->pixmap && !slot_alloc(drv, ring, slot))
        return ++drv->present.refused, VA_STATUS_ERROR_ALLOCATION_FAILED;
    const struct pb_va_bo *src_bo = &surface->bo;
    if (field_flags) {
        const VAStatus bst =
            bob_field(drv, ring, surface, field_flags == VA_BOTTOM_FIELD ? 1u : 0u);
        if (bst != VA_STATUS_SUCCESS)
            return ++drv->present.refused, bst;
        src_bo = &ring->bob_bo;
    }
    const struct pb_va_draw draw = {
        .src_handle = src_bo->handle,
        .src_width = surface->width,
        .src_height = surface->height,
        .src_stride = surface->stride,
        .chroma_offset = surface->chroma_offset,
        .dst_handle = slot->bo.handle,
        .dst_width = ring->width,
        .dst_height = ring->height,
        .dst_pitch = ring->pitch,
        .src = *src,
        .dst = {0, 0, ring->width, ring->height},
        .clip = clip,
        .clip_count = n,
        .covered = covers(clip, n, ring->width, ring->height),
        .bt709 = (flags & VA_SRC_COLOR_MASK) == VA_SRC_BT709,
        .linear = src->width != dst->width || src->height != dst->height,
        .src_gpu_va = src_bo->gpu_va,
        .dst_gpu_va = slot->bo.gpu_va,
        .dst_size = slot->bo.size,
    };
    if (drv->ops.draw_nv12(drv->ops.user, drv->drm_fd, &drv->draw_state, &draw))
        return ++drv->present.refused, VA_STATUS_ERROR_OPERATION_FAILED;
    /* Without the application's clip rectangles the whole buffer is shown. */
    const uint64_t asked = pb_va_time_start(drv);
    const bool presented =
        drv->x11->present(drv->x11->user, drv->x11_dpy, drawable, slot->pixmap, (int16_t)dst->x,
                          (int16_t)dst->y, ++ring->serial, clip, clip_count ? n : 0);
    put_part(drv, PB_VA_TIME_PUT_X, asked);
    if (!presented) {
        close_ring(drv, ring);
        return ++drv->present.refused, VA_STATUS_ERROR_INVALID_SURFACE;
    }
    slot->busy = true;
    ring->next = (ring->next + 1u) % PB_VA_PRESENT_RING;
    drv->present.frames++;
    return VA_STATUS_SUCCESS;
}

VAStatus pb_va_x11_put_surface(struct pb_va_driver *drv, struct pb_va_surface *surface,
                               uint32_t drawable, const struct pb_va_rect *src,
                               const struct pb_va_rect *dst, const struct pb_va_rect *clips,
                               uint32_t clip_count, unsigned int flags)
{
    /* The decode finishes before an overlay put, or the plane's commit in the X server would wait
     * for the BO's write fence there. A surface still decoding after the wait takes the 3D path. */
    const uint64_t start = pb_va_time_start(drv);
    memset(put_part_ns, 0, sizeof(put_part_ns));
    put_parts = 0;
    if (drv->x11)
        overlay_drain_orphans(drv);
    if (surface->submitted && overlay_candidate(drv, surface, drawable, src, clip_count, flags)) {
        const VASurfaceID id = surface->hdr.id;
        const uint64_t synced = pb_va_time_start(drv);
        (void)pb_va_sync_surface_locked(drv, id, UINT64_C(2000000000));
        put_part(drv, PB_VA_TIME_PUT_SYNC, synced);
        surface = pb_va_lookup_surface(drv, id);
        if (!surface || drv->terminating)
            return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    const VAStatus st = put_frame(drv, surface, drawable, src, dst, clips, clip_count, flags);
    uint64_t parts = 0;
    for (uint32_t i = PB_VA_TIME_PUT_SYNC; i < PB_VA_TIME_PUT_REST; i++)
        if (put_parts & 1u << i) {
            pb_va_time_record(drv, (enum pb_va_time)i, put_part_ns[i]);
            parts += put_part_ns[i];
        }
    (void)pb_va_time_locked(drv, PB_VA_TIME_PUT_REST, start ? start + parts : 0u);
    return st;
}

void pb_va_x11_attach(struct pb_va_driver *drv, const struct pb_va_x11_ops *x11, void *dpy)
{
    drv->x11 = x11;
    drv->x11_dpy = dpy;
}

static void trace_times(const struct pb_va_driver *drv)
{
    static const char *const name[PB_VA_TIMES] = {
        "BeginPicture",
        "RenderPicture",
        "EndPicture",
        "EndPicture slot wait",
        "EndPicture display wait",
        "SyncSurface",
        "PutSurface",
        "PutSurface decode wait",
        "PutSurface XvPutImage",
        "PutSurface put wait",
        "PutSurface 3D slot wait",
        "PutSurface other X",
        "PutSurface rest",
        "GetImage",
        "MapBuffer derived read",
        "MapBuffer derived direct",
        "2D read copy",
    };
    fprintf(stderr, "poulsback trace: VA times (count, max ms, <=1/5/10/20/40/longer ms):");
    for (uint32_t i = 0; i < PB_VA_TIMES; i++) {
        const struct pb_va_time_stat *t = &drv->times[i];
        fprintf(stderr, "%s %s %u, %.2f,", i ? ";" : "", name[i], t->count,
                (double)t->max_ns / 1e6);
        for (uint32_t b = 0; b < PB_VA_TIME_BINS; b++)
            fprintf(stderr, "%c%u", b ? '/' : ' ', t->bins[b]);
    }
    fputc('\n', stderr);
}

void pb_va_x11_release(struct pb_va_driver *drv)
{
    if (drv->x11) {
        for (uint32_t i = 0; i < PB_VA_PRESENT_DRAWABLES; i++)
            if (drv->rings[i].in_use)
                close_ring(drv, &drv->rings[i]);
        overlay_close(drv);
    }
    if (drv->trace) {
        const struct pb_va_overlay_counters *n = &drv->overlay.counters;
        static const char *const why[PB_VA_OVERLAY_REASONS] = {
            "no port", "ineligible", "translucent", "grabbed",  "other window",
            "backoff", "BadAlloc",   "BadMatch",    "BadValue", "failed",
        };
        fprintf(stderr, "poulsback trace: vaPutSurface overlay %u, 3D %u (", n->shown,
                drv->present.frames);
        for (uint32_t i = 0; i < PB_VA_OVERLAY_REASONS; i++)
            fprintf(stderr, "%s%s %u", i ? ", " : "", why[i], n->sgx[i]);
        fprintf(stderr,
                "), imports %u, release %s: waits %u, max %llu us, refused while shown %u, "
                "orphans %u; refused %u, rings %u, resizes %u, slot waits %u\n",
                n->imports,
                drv->overlay.release > 0   ? "exact"
                : drv->overlay.release < 0 ? "timed"
                                           : "unused",
                n->release_waits, (unsigned long long)(n->release_wait_max_ns / 1000u),
                n->refused_while_shown, n->orphans, drv->present.refused, drv->present.rings,
                drv->present.resizes, drv->present.waits);
        trace_times(drv);
    }
    if (drv->draw_state && drv->ops.draw_release)
        drv->ops.draw_release(drv->ops.user, drv->draw_state);
    drv->draw_state = NULL;
}

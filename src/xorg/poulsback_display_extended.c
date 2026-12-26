// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* An extended CRTC's shadow: a SCANOUT BO of its mode's size, kept current from the screen's damage
 * before X sleeps. */
#include "poulsback_display.h"
#include "damage.h"
#include "dix.h"
#include "exa.h"
#include "gcstruct.h"
#include <errno.h>

/* At CloseScreen X has freed EXA's privates, so only the pixmap's record can go. */
void poulsback_shadow_release(ScrnInfoPtr scrn, struct poulsback_shadow *s)
{
    struct poulsback *pb = pb_of(scrn);
    if (s->pixmap && !pb->closing)
        dixDestroyPixmap(s->pixmap, 0);
    else if (s->pixmap)
        poulsback_exa_free_wrapped(scrn->pScreen, s->priv);
    poulsback_front_release(pb, &s->front);
    *s = (struct poulsback_shadow){0};
}

PixmapPtr poulsback_shadow_pixmap(xf86CrtcPtr crtc, const struct poulsback_front *front, int width,
                                  int height, struct poulsback_pixmap **priv)
{
    ScreenPtr screen = crtc->scrn->pScreen;
    PixmapPtr pixmap = screen->CreatePixmap(screen, 0, 0, crtc->scrn->depth, 0);
    if (pixmap && !poulsback_exa_wrap_front(screen, pixmap, front, width, height)) {
        dixDestroyPixmap(pixmap, 0);
        pixmap = NULL;
    }
    *priv = pixmap ? exaGetPixmapDriverPrivate(pixmap) : NULL;
    return pixmap;
}

static Bool damage_start(ScreenPtr screen, struct poulsback *pb, PixmapPtr from)
{
    if (!pb->damage) {
        pb->damage = DamageCreate(NULL, NULL, DamageReportNone, TRUE, screen, NULL);
        if (pb->damage)
            DamageRegister(&from->drawable, pb->damage);
    }
    return pb->damage != NULL;
}

void poulsback_damage_end(struct poulsback *pb)
{
    if (pb->damage) {
        DamageUnregister(pb->damage);
        DamageDestroy(pb->damage);
    }
    pb->damage = NULL;
}

/* Through EXA, so that the 2D core reads the WC front. */
static void shadow_copy(xf86CrtcPtr crtc, PixmapPtr to, PixmapPtr from, const BoxRec *boxes, int n)
{
    const int x1 = crtc->x, y1 = crtc->y, x2 = x1 + crtc->mode.HDisplay,
              y2 = y1 + crtc->mode.VDisplay;
    GCPtr gc = NULL;
    for (int i = 0; i < n; i++) {
        const int bx1 = max(boxes[i].x1, x1), by1 = max(boxes[i].y1, y1);
        const int bx2 = min(boxes[i].x2, x2), by2 = min(boxes[i].y2, y2);
        if (bx1 >= bx2 || by1 >= by2)
            continue;
        if (!gc) {
            gc = GetScratchGC(from->drawable.depth, from->drawable.pScreen);
            if (!gc)
                return;
            ValidateGC(&to->drawable, gc);
        }
        gc->ops->CopyArea(&from->drawable, &to->drawable, gc, bx1, by1, bx2 - bx1, by2 - by1,
                          bx1 - x1, by1 - y1);
    }
    if (gc)
        FreeScratchGC(gc);
}

/* A shadow the CRTC may show is never filled with another position's pixels before the mode set is
 * accepted, so a refused move keeps the old picture. A mode set in ScreenInit comes before the
 * screen has a pixmap; poulsback_display_copy_extended then makes and fills the shadow's. */
struct poulsback_shadow *poulsback_shadow_for(xf86CrtcPtr crtc, struct poulsback_shadow *next)
{
    ScrnInfoPtr scrn = crtc->scrn;
    ScreenPtr screen = scrn->pScreen;
    struct poulsback *pb = pb_of(scrn);
    struct poulsback_shadow *s = &((struct poulsback_crtc *)crtc->driver_private)->ext;
    const int width = crtc->mode.HDisplay, height = crtc->mode.VDisplay;
    const BoxRec all = {0, 0, (short)pb->width, (short)pb->height};
    PixmapPtr from = screen->GetScreenPixmap(screen);
    if (!s->front.handle || s->width != width || s->height != height || s->x != crtc->x ||
        s->y != crtc->y) {
        s = next;
        if (!poulsback_front_create(pb, width, height, &s->front))
            return NULL;
        s->width = width;
        s->height = height;
        s->x = crtc->x;
        s->y = crtc->y;
    }
    if (!from)
        return s;
    if (!s->pixmap &&
        !(s->pixmap = poulsback_shadow_pixmap(crtc, &s->front, width, height, &s->priv))) {
        if (s == next)
            poulsback_shadow_release(scrn, next);
        errno = ENOMEM;
        return NULL;
    }
    damage_start(screen, pb, from);
    shadow_copy(crtc, s->pixmap, from, &all, 1);
    poulsback_exa_flush(pb);
    return s;
}

void poulsback_display_copy_extended(ScreenPtr screen)
{
    ScrnInfoPtr scrn = xf86ScreenToScrn(screen);
    xf86CrtcConfigPtr config = XF86_CRTC_CONFIG_PTR(scrn);
    struct poulsback *pb = pb_of(scrn);
    PixmapPtr from = screen->GetScreenPixmap(screen);
    const BoxRec all = {0, 0, (short)pb->width, (short)pb->height};
    const Bool fresh = !pb->damage;
    Bool extended = FALSE;
    RegionPtr region;
    for (int i = 0; i < config->num_crtc && !extended; i++)
        extended =
            ((struct poulsback_crtc *)config->crtc[i]->driver_private)->ext.front.handle != 0;
    if (!extended) {
        poulsback_damage_end(pb);
        return;
    }
    if (!damage_start(screen, pb, from))
        return;
    /* A new damage has missed what was drawn before it. */
    region = DamageRegion(pb->damage);
    for (int i = 0; i < config->num_crtc; i++) {
        xf86CrtcPtr crtc = config->crtc[i];
        struct poulsback_shadow *s = &((struct poulsback_crtc *)crtc->driver_private)->ext;
        Bool whole = fresh;
        if (!s->front.handle)
            continue;
        if (!s->pixmap) {
            s->pixmap = poulsback_shadow_pixmap(crtc, &s->front, s->width, s->height, &s->priv);
            if (!s->pixmap)
                continue;
            whole = TRUE;
        }
        if (whole)
            shadow_copy(crtc, s->pixmap, from, &all, 1);
        else
            shadow_copy(crtc, s->pixmap, from, RegionRects(region), RegionNumRects(region));
    }
    DamageEmpty(pb->damage);
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The open frame of a context: its start, clears, splits and submission, and the clears held
 * between frames. docs/internals/mesa/frames.md. */
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_texture.h"

/* The hardware keeps a stencil plane either way; only Z24S8 has one in GL. */
bool poulsback_context_stencil_target(const struct poulsback_context *c)
{
    return c->fb.zsbuf.texture && c->fb.zsbuf.format == PIPE_FORMAT_Z24_UNORM_S8_UINT;
}
/* Why the framebuffer has no frame target, or NULL. */
static const char *target_refusal(const struct poulsback_context *c)
{
    const struct pipe_surface *s = &c->fb.cbufs[0];
    struct poulsback_depth_capture_description depth;
    const struct pipe_surface *zs = &c->fb.zsbuf;
    /* An imported or window buffer past 2048 on an axis that the wide stage did not take. */
    if ((c->fb.width > 2048 || c->fb.height > 2048) &&
        c->fb.width <= POULSBACK_2D_MAX_WIDTH_32BPP && c->fb.height <= POULSBACK_2D_MAX_DIM)
        return "a drawable over 2048 pixels";
    if (zs->texture && (poulsback_resource_depth_capture_description(zs->texture, &depth) ||
                        ((depth.width != c->fb.width || depth.height != c->fb.height) &&
                         !poulsback_surface_mixed(&c->fb)) ||
                        zs->format != zs->texture->format || zs->level || zs->first_layer ||
                        zs->last_layer || zs->texture == s->texture))
        return "the frame's depth attachment";
    if (!c->fb.width || !c->fb.height || c->fb.width > 2048 || c->fb.height > 2048)
        return "the frame's size";
    if (poulsback_context_depth_only(c))
        return poulsback_surface_depth_only(&c->fb) ? NULL : "the frame's depth-only target";
    if (c->fb.nr_cbufs != 1 || !s->texture || !poulsback_surface_format(s) || s->nr_samples > 1)
        return "the frame's colour attachment";
    return poulsback_context_target_place(c, &(struct poulsback_ws_target){0})
               ? "a colour target level, size or row pitch without a form"
               : NULL;
}
bool poulsback_context_target_supported(const struct poulsback_context *c)
{
    return !target_refusal(c);
}
static int refuse_target(struct poulsback_context *c)
{
    c->refusal = target_refusal(c);
    return -EOPNOTSUPP;
}
/* What the frame would ask of the GPU's core that it has no words for yet, or NULL. */
static const char *core_refusal(const struct poulsback_context *c)
{
    const struct pipe_resource *colour = c->fb.cbufs[0].texture;
    return colour && colour->target == PIPE_TEXTURE_3D &&
                   !poulsback_texture_facts(c->core)->volume_slices
               ? "a volume's slice on this GPU"
               : NULL;
}
/* A window system's buffer, not an FBO's renderbuffer or texture. */
static bool window_colour(const struct poulsback_context *c)
{
    const struct pipe_resource *cb = c->fb.nr_cbufs == 1 ? c->fb.cbufs[0].texture : NULL;
    return cb && (cb->bind & (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED));
}
/* Whether no slice, fanout, depth mip or depth-only sink stands between the framebuffer's
 * attachment and the job's. */
static bool own_attachment(const struct poulsback_context *c)
{
    return !c->slice && !c->fanout.nr_cbufs && !c->depth_mip.canonical &&
           !poulsback_context_depth_only(c);
}
/* Window depth a swap discards: neither sampled nor shared. */
static bool ephemeral_window_zs(const struct poulsback_context *c)
{
    const struct pipe_resource *zs = c->frame ? c->scene_depth_target : c->fb.zsbuf.texture;
    return zs && window_colour(c) && own_attachment(c) &&
           !(zs->bind & (PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_SHARED));
}
/* Whether the render holds the ended job of a frame whose SUBMIT was refused for capacity. */
static bool job_kept(const struct poulsback_context *c)
{
    return !poulsback_ws_render_draws(c->render) && poulsback_ws_render_frame_kept(c->render);
}
/* Submits a kept job before anything else begins. A second refusal drops it, so what follows is
 * always a frame of its own. */
int poulsback_context_kept_frame_submit(struct poulsback_context *c)
{
    int e;
    if (!c->frame || !job_kept(c))
        return 0;
    e = poulsback_context_flush_frame(c);
    return e && (c->frame || !poulsback_context_capacity(e)) ? e : 0;
}
/* A frame for the framebuffer, none is open. DEPTH_ONLY: poulsback_context_depth_only. */
static ATTRIBUTE_NOINLINE int frame_open(struct poulsback_context *c, bool depth_only)
{
    int e;
    const char *const refusal = core_refusal(c);
    if (refusal) {
        c->refusal = refusal;
        return -EOPNOTSUPP;
    }
    if ((e = poulsback_context_slice_prepare(c)))
        return e;
    if (!poulsback_context_target_supported(c))
        return refuse_target(c);
    if ((e = poulsback_context_depth_mip_prepare(c)))
        return e;
    if (depth_only && (e = poulsback_context_depth_sink_prepare(c)))
        return e;
    if ((e = poulsback_context_colour_copy_load(c)))
        return e;
    c->frame = true;
    c->frames++;
    c->color_load = !depth_only;
    c->store_mask = (depth_only ? 0u : PIPE_CLEAR_COLOR0) |
                    (c->fb.zsbuf.texture ? PIPE_CLEAR_DEPTH : 0u) |
                    (poulsback_context_stencil_target(c) ? PIPE_CLEAR_STENCIL : 0u);
    c->frame_cleared = false;
    c->stencil_ready = c->mask_cut = c->job_mask_cut = c->offset_set = false;
    c->swap_depth.stencil_used = false;
    poulsback_ws_render_frame_start(c->render);
    pipe_resource_reference(&c->scene_target,
                            depth_only ? c->depth_only_sink : poulsback_context_slice_target(c));
    p_atomic_inc(poulsback_resource_targets(c->scene_target)); /* until the frame closes */
    pipe_resource_reference(&c->scene_depth_target, c->fb.zsbuf.texture);
    c->frame_zs_entry_valid =
        c->scene_depth_target ? poulsback_resource_zs_valid_mask(c->scene_depth_target) : 0u;
    c->frame_stencil_cleared = false;
    c->no_depth_load = ephemeral_window_zs(c) && !c->frame_zs_entry_valid;
    return 0;
}
/* Opens a frame when none is open. A framebuffer change submits the open one, so its target still
 * holds. */
int poulsback_context_ensure_frame(struct poulsback_context *c)
{
    int ready = poulsback_context_framebuffer_ready(c);
    if (ready)
        return ready;
    const bool depth_only = poulsback_context_depth_only(c);
    int e;
    if (c->error)
        return c->error;
    if ((e = poulsback_context_kept_frame_submit(c)))
        return e;
    if (c->frame)
        return c->scene_target ==
                           (depth_only ? c->depth_only_sink : poulsback_context_slice_target(c)) &&
                       c->scene_depth_target == c->fb.zsbuf.texture
                   ? 0
                   : -EINVAL;
    return frame_open(c, depth_only);
}
static int frame_clear(struct poulsback_context *c, const union pipe_color_union *value,
                       double depth, int stencil);

/* A frame for a draw or partial clear. Without a full clear it starts with the target's contents,
 * but a mipmap level's or covering copy's starts cleared, as its one draw overwrites every texel. 0
 * also without a target. */
int poulsback_context_frame_start(struct poulsback_context *c)
{
    int e;
    if (c->error)
        return c->error;
    if (c->mipmap_pass || poulsback_context_cover_target(c)) {
        static const union pipe_color_union black;
        if (c->mipmap_pass && !poulsback_context_mipmap_target(c))
            return -EOPNOTSUPP;
        if (!c->frame_cleared) {
            e = frame_clear(c, &black, 1.0, -1);
            c->frame_cover = !e && !c->mipmap_pass;
            return e;
        }
    }
    if (c->frame && c->frame_cleared)
        return 0;
    e = poulsback_context_target_supported(c) ? poulsback_context_ensure_frame(c) : 0;
    return e ? e : c->frame ? poulsback_context_load(c) : 0;
}
/* A whole clear: it starts the frame over. Depth and stencil stay one load and store; a clear of
 * one plane keeps the other through a helper object. */
static int attachment_clear(struct poulsback_context *c, unsigned buffers, uint8_t stencil_mask,
                            const union pipe_color_union *value, double depth, unsigned stencil)
{
    static const unsigned shifts[4] = {16, 8, 0, 24};
    int e = poulsback_context_ensure_frame(c);
    if (e)
        return e;
    const uint32_t stores = c->store_mask;
    buffers &= stores;
    if (!stencil_mask)
        buffers &= ~(0u | PIPE_CLEAR_STENCIL);
    if (!buffers)
        return 0;
    struct poulsback_attachment_plan plan = {
        .color = stores & PIPE_CLEAR_COLOR0
                     ? (buffers & PIPE_CLEAR_COLOR0 ? POULSBACK_ATTACHMENT_CLEAR
                                                    : POULSBACK_ATTACHMENT_LOAD)
                     : POULSBACK_ATTACHMENT_DISCARD,
        .depth = stores & PIPE_CLEAR_DEPTH
                     ? (buffers & PIPE_CLEAR_DEPTH ? POULSBACK_ATTACHMENT_CLEAR
                                                   : POULSBACK_ATTACHMENT_LOAD)
                     : POULSBACK_ATTACHMENT_DISCARD,
        .stencil = stores & PIPE_CLEAR_STENCIL
                       ? ((buffers & PIPE_CLEAR_STENCIL) && stencil_mask == 0xff
                              ? POULSBACK_ATTACHMENT_CLEAR
                              : POULSBACK_ATTACHMENT_LOAD)
                       : POULSBACK_ATTACHMENT_DISCARD,
        .store_mask = stores,
        .packed_color = stores & PIPE_CLEAR_COLOR0 ? c->frame_clear : 0,
        .clear_depth = buffers & PIPE_CLEAR_DEPTH ? depth : 1.0,
        .clear_stencil = (uint8_t)stencil};
    /* GL clamps the clear colour of a fixed-point target, as all are. */
    for (unsigned i = 0; (buffers & PIPE_CLEAR_COLOR0) && i < 4; ++i) {
        if (!i)
            plan.packed_color = 0;
        plan.packed_color |=
            (uint32_t)float_to_ubyte(value->f[i])
            << shifts[poulsback_scene_color_swap_rb(c->fb.cbufs[0].format) && !(i & 1u) ? 2u - i
                                                                                        : i];
    }
    const bool preserve = plan.color == POULSBACK_ATTACHMENT_LOAD ||
                          plan.depth == POULSBACK_ATTACHMENT_LOAD ||
                          plan.stencil == POULSBACK_ATTACHMENT_LOAD;
    /* A frame of clears alone still has a store the application can see. */
    if ((c->frame_cleared || poulsback_ws_render_draws(c->render)) &&
        (preserve || c->frame_query_mask)) {
        e = poulsback_context_flush_frame(c);
        if (!e)
            e = poulsback_context_ensure_frame(c);
        if (e)
            return e;
    }
    /* The discard ends an open chain, whose continuation this frame was. */
    poulsback_context_chain_given_up(c);
    /* what a refused clear puts back */
    const uint8_t zs_before =
        c->scene_depth_target ? poulsback_resource_zs_valid_mask(c->scene_depth_target) : 0u;
    const uint8_t stencil_before = c->stencil_value;
    const uint32_t frame_clear_before = c->frame_clear;
    const bool stencil_dirty_before = c->stencil_dirty,
               stencil_cleared_before = c->frame_stencil_cleared, color_load_before = c->color_load,
               cleared_before = c->frame_cleared, depth_ready_before = c->scene_depth_ready,
               clear_only_before = c->clear_only;
    /* The frame began with its target's contents or a draw over all of them, not with a clear. */
    const bool loaded = cleared_before && c->frame_loaded;
    const bool dropped_cleared =
        cleared_before && !loaded && poulsback_ws_render_draws(c->render) != 0;
    poulsback_ws_render_clear(c->render, (buffers & PIPE_CLEAR_DEPTHSTENCIL) != 0);
    c->zs_discard = false; /* the clear defines the planes again */
    c->color_load = plan.color == POULSBACK_ATTACHMENT_LOAD;
    const bool clear_depth = plan.depth != POULSBACK_ATTACHMENT_LOAD;
    const bool clear_stencil = plan.stencil != POULSBACK_ATTACHMENT_LOAD;
    const uint8_t clear_zs_mask = (clear_depth ? POULSBACK_ZS_VALID_DEPTH : 0u) |
                                  (clear_stencil ? POULSBACK_ZS_VALID_STENCIL : 0u);
    if (clear_zs_mask && c->scene_depth_target)
        poulsback_resource_zs_update_valid(c->scene_depth_target, clear_zs_mask, 0u);
    c->frame_zs_entry_valid =
        c->scene_depth_target ? poulsback_resource_zs_valid_mask(c->scene_depth_target) : 0u;
    const bool need_depth = !clear_depth && (c->frame_zs_entry_valid & POULSBACK_ZS_VALID_DEPTH);
    const bool need_stencil =
        !clear_stencil && (c->frame_zs_entry_valid & POULSBACK_ZS_VALID_STENCIL);
    c->no_depth_load = ephemeral_window_zs(c) && !need_depth && !need_stencil;
    c->frame_clear = plan.packed_color;
    c->mask_cut = c->offset_set = false;
    c->frame_cleared = !preserve;
    c->scene_depth_ready = !preserve;
    c->stencil_ready = false;
    if (plan.stencil == POULSBACK_ATTACHMENT_CLEAR) {
        c->stencil_value = plan.clear_stencil;
        c->stencil_dirty = false;
        c->frame_stencil_cleared = true;
    } else if (clear_stencil) {
        c->frame_stencil_cleared = true;
    }
    c->clear_only = false;
    e = preserve ? poulsback_context_initial_clear_objects(c, buffers & PIPE_CLEAR_DEPTHSTENCIL,
                                                           stencil_mask, value, plan.clear_depth,
                                                           stencil)
                 : poulsback_context_full_clear_objects(c, value, plan.clear_depth);
    if (e) {
        /* Refused, as its helpers found no room: the clear is skipped whole and the frame's
         * state put back; the dropped draws stay dropped. A frame whose colour was loaded, or
         * covered by its first draw (LOADED; a clear of depth or stencil alone begins one too),
         * lost that with them: it loads again. A depth or stencil clear made in it is lost, and
         * those planes are undefined. When the draws may have held a pending clear's helper
         * objects, the planes no longer hold that clear: depth and stencil stay invalid, and the
         * frame's draws with the depth attachment bound are refused, whether or not they use it. */
        if (clear_zs_mask && c->scene_depth_target && !dropped_cleared)
            poulsback_resource_zs_update_valid(c->scene_depth_target, clear_zs_mask,
                                               zs_before & clear_zs_mask);
        /* the planes the attachment holds now: the chain given up above may have taken some */
        c->frame_zs_entry_valid =
            c->scene_depth_target ? poulsback_resource_zs_valid_mask(c->scene_depth_target) : 0u;
        c->no_depth_load = ephemeral_window_zs(c) && !c->frame_zs_entry_valid;
        c->color_load = loaded ? (stores & PIPE_CLEAR_COLOR0) != 0 : color_load_before,
        c->frame_clear = frame_clear_before, c->frame_cleared = cleared_before && !loaded,
        c->scene_depth_ready = depth_ready_before && !dropped_cleared && !loaded,
        c->stencil_value = stencil_before, c->stencil_dirty = stencil_dirty_before,
        c->frame_stencil_cleared = stencil_cleared_before && !dropped_cleared && !loaded,
        c->clear_only = clear_only_before;
        return e;
    }
    /* a clear of one plane that loads the others: only a loaded colour can be loaded again */
    c->frame_loaded = preserve && plan.color == POULSBACK_ATTACHMENT_LOAD;
    c->clear_only = !preserve && (buffers & PIPE_CLEAR_COLOR0);
    if (c->clear_only)
        c->clear_value = *value;
    return 0;
}

static int frame_clear(struct poulsback_context *c, const union pipe_color_union *value,
                       double depth, int stencil)
{
    const unsigned buffers = PIPE_CLEAR_COLOR0 | (c->fb.zsbuf.texture ? PIPE_CLEAR_DEPTH : 0u) |
                             (stencil >= 0 ? PIPE_CLEAR_STENCIL : 0u);
    return attachment_clear(c, buffers, 0xff, value, depth, (unsigned)stencil);
}

static int clear_operation(struct poulsback_context *c, bool whole, unsigned buffers,
                           uint32_t colors, uint8_t stencil_mask,
                           const struct pipe_scissor_state *s, const union pipe_color_union *value,
                           double depth, unsigned stencil)
{
    if (whole && ((buffers & PIPE_CLEAR_COLOR0) || !c->frame_cleared))
        return attachment_clear(c, buffers, stencil_mask, value, depth, stencil);
    int e = poulsback_context_ensure_frame(c);
    if (!e) {
        e = poulsback_context_clear_object(c, buffers, colors, stencil_mask, s, value, depth,
                                           stencil);
        if (!e && (buffers & PIPE_CLEAR_STENCIL))
            c->frame_stencil_cleared = true;
    }
    return e;
}

int poulsback_context_stage_clear(struct poulsback_context *c, unsigned buffers, double depth,
                                  unsigned stencil)
{
    return clear_operation(c, true, buffers, 0, 0xff, NULL, NULL, depth, stencil);
}

static void clear(struct pipe_context *p, unsigned buffers, uint32_t colors, uint8_t stencil_mask,
                  const struct pipe_scissor_state *s, const union pipe_color_union *value,
                  double depth, unsigned stencil)
{
    struct poulsback_context *c = ctx(p);
    c->refusal = NULL;
    c->fanout_current = false;
    if (c->error)
        return;
    int ready = poulsback_context_framebuffer_ready(c);
    if (ready) {
        poulsback_context_outcome(c, ready, POULSBACK_METRICS_CLEAR);
        return;
    }
    if (c->fanout.nr_cbufs > 1) {
        /* Front and back: the clear once per target, depth and stencil with the first. */
        struct pipe_framebuffer_state all = c->fanout, one;
        /* only one target takes the stage: a wide drawable's first is bound alone too */
        const bool wide = all.width > 2048 || all.height > 2048;
        bool moved = false;
        memset(&c->fanout, 0, sizeof(c->fanout));
        for (unsigned t = 0; t < all.nr_cbufs && !c->error; t++) {
            uint32_t target_colors;
            const unsigned target =
                poulsback_surface_fanout_clear(buffers, colors, t, &target_colors);
            if (!target)
                continue;
            if (t || wide) {
                poulsback_surface_fanout_target(&all, t, &one);
                p->set_framebuffer_state(p, &one);
                moved = true;
            }
            clear(p, target, target_colors, stencil_mask, s, value, depth, stencil);
        }
        if (!moved) {
            c->fanout = all;
            return;
        }
        p->set_framebuffer_state(p, &all);
        util_unreference_framebuffer_state(&all);
        return;
    }
    if (!c->fb.width || !c->fb.height) {
        if (c->target_refused) {
            c->refusal = "a colour target without a form";
            poulsback_context_outcome(c, -EOPNOTSUPP, POULSBACK_METRICS_CLEAR);
        }
        return;
    }
    if (poulsback_context_depth_only(c) && !poulsback_context_stencil_target(c))
        buffers &= ~(0u | PIPE_CLEAR_STENCIL);
    if (!buffers)
        return;
    if ((buffers & ~(0u | PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL)) ||
        (poulsback_context_depth_only(c) && (buffers & PIPE_CLEAR_COLOR0))) {
        poulsback_context_outcome(c, -EOPNOTSUPP, POULSBACK_METRICS_CLEAR);
        return;
    }
    /* A channel the target lacks (BGRX8's alpha) takes any value. */
    if (buffers & PIPE_CLEAR_COLOR0) {
        const unsigned stored =
            util_format_colormask(util_format_description(c->fb.cbufs[0].format));
        if ((colors & stored) == stored)
            colors |= PIPE_MASK_RGBA;
    }
    /* The 2D core fills a wide drawable's part outside the stage. */
    struct pipe_scissor_state inner;
    if (c->wide.active) {
        bool empty;
        int e = poulsback_context_wide_clear(c, buffers, colors, stencil_mask, s, value, depth,
                                             stencil, &inner, &empty);
        if (!e && empty)
            e = poulsback_context_wide_clear_commit(c, 0);
        if (e || empty) {
            poulsback_context_outcome(c, e, POULSBACK_METRICS_CLEAR);
            return;
        }
        s = &inner;
    }
    const bool full =
        !poulsback_surface_mixed(&c->fb) &&
        (!s || (!s->minx && !s->miny && s->maxx == c->fb.width && s->maxy == c->fb.height));
    const bool whole = full && (!(buffers & PIPE_CLEAR_COLOR0) ||
                                ((colors & PIPE_MASK_RGBA) == PIPE_MASK_RGBA && value));
    poulsback_context_swap_depth_used(c);
    /* the clear's own objects use nothing of an earlier frame */
    const bool partial = c->swap_depth.partial;
    c->swap_depth.partial = false;
    int e = clear_operation(c, whole, buffers, colors, stencil_mask, s, value, depth, stencil);
    if (e && !c->error && poulsback_context_capacity(e) && !poulsback_context_reclaim(c)) {
        e = clear_operation(c, whole, buffers, colors, stencil_mask, s, value, depth, stencil);
        poulsback_ws_render_retried(c->render); /* the retry's BO waits end with it */
    }
    c->swap_depth.partial = partial;
    if (!e)
        poulsback_context_swap_depth_cleared(c, s, buffers, stencil_mask);
    if (c->wide.active)
        e = poulsback_context_wide_clear_commit(c, e);
    poulsback_context_outcome(c, e, POULSBACK_METRICS_CLEAR);
}
static int retire_jobs(struct poulsback_context *c);
static void frame_discard(struct poulsback_context *c)
{
    poulsback_context_chain_given_up(c);
    poulsback_ws_render_discard(c->render);
}
static int cancel_depth_mip(struct poulsback_context *c)
{
    if (c->depth_mip.submitted) {
        (void)poulsback_resource_stage_end(c->depth_mip.canonical, &c->base, true);
        return -EIO;
    }
    return poulsback_context_depth_mip_finish(c, false, NULL);
}
/* Narrows PLACE to the whole 16-pixel tiles around USE's box when the frame may render only those
 * (docs/internals/mesa/frames.md#when-a-part-becomes-a-region); else it stays the whole frame. The
 * frame's origin stays the target's: the ISP holds a vertex only at frame pixels -1024 to 3071 and
 * clamps one outside without its varyings, and the CPU does not know the GPU-placed vertices. The
 * first condition that fails is counted. */
static void frame_region(const struct poulsback_context *c, const struct poulsback_frame_use *use,
                         struct poulsback_ws_target *place)
{
    struct sgx535_rect box = use->box;
    const struct sgx535_rect *b = &box;
    bool whole = use->whole;
    struct pipe_scissor_state d;
    /* EGL_KHR_partial_update leaves the pixels outside the damage undefined and the buffer keeps
     * them, so the box is cut to it. A whole use stays whole. */
    if (!whole && poulsback_context_damage(c, &d))
        /* Unsigned as the scissor's fields; the damage lies inside the target, so every result fits
         * int32_t. */
        box = (struct sgx535_rect){
            (int32_t)MAX2((uint32_t)box.x0, d.minx), (int32_t)MAX2((uint32_t)box.y0, d.miny),
            (int32_t)MIN2((uint32_t)box.x1, d.maxx), (int32_t)MIN2((uint32_t)box.y1, d.maxy)};
    const bool no_zs_load = ((!c->scene_depth_target || place->zfree) && window_colour(c)) ||
                            (c->no_depth_load && !c->frame_zs_entry_valid);
    if (whole || b->x1 <= b->x0 || b->y1 <= b->y0)
        return;
    const uint32_t width = MIN2(((uint32_t)b->x1 + 15u) & ~15u, c->fb.width);
    const uint32_t height = MIN2(((uint32_t)b->y1 + 15u) & ~15u, c->fb.height);
    const uint32_t x0 = (uint32_t)MAX2(b->x0, 0) & ~15u, y0 = (uint32_t)MAX2(b->y0, 0) & ~15u;
    /* A box to the target's far corner is a region only from a later first tile and without a depth
     * attachment. */
    if (width >= c->fb.width && height >= c->fb.height && (!(x0 | y0) || c->scene_depth_target))
        return;
    const enum poulsback_metrics_region_decline why =
        !c->color_load                                     ? POULSBACK_REGION_DECLINE_COLOUR
        : !no_zs_load && c->scene_depth_target             ? POULSBACK_REGION_DECLINE_ZS_LOAD
        : poulsback_surface_mixed(&c->fb)                  ? POULSBACK_REGION_DECLINE_MIXED
        : c->fb.samples > 1                                ? POULSBACK_REGION_DECLINE_MSAA
        : place->twiddled                                  ? POULSBACK_REGION_DECLINE_TWIDDLED
        : place->offset                                    ? POULSBACK_REGION_DECLINE_OFFSET
        : place->mixed_pitch                               ? POULSBACK_REGION_DECLINE_PITCH
        : place->format != POULSBACK_FRAME_TARGET_B8G8R8A8 ? POULSBACK_REGION_DECLINE_FORMAT
                                                           : POULSBACK_REGION_DECLINES;
    if (why != POULSBACK_REGION_DECLINES) {
        poulsback_metrics_region_declined(why);
        return;
    }
    place->region_x = x0, place->region_y = y0;
    place->region_width = width - x0, place->region_height = height - y0;
}
/* Whether the open part asks to end Z-free (docs/internals/mesa/frames.md#z-free-frames). The
 * engine takes that outside a chain only. */
static bool frame_zfree(const struct poulsback_context *c, const struct poulsback_frame_use *use,
                        bool split)
{
    return c->scene_depth_target && !split && !use->zs && own_attachment(c) &&
           !poulsback_context_mipmap_target(c) && c->fb.samples <= 1;
}
/* SPLIT: the job is a part of the frame; a depth attachment's planes stay in the engine's scratch
 * for the next one (poulsback_engine_submit_split). */
static int flush(struct poulsback_context *c, bool split)
{
    struct poulsback_mipmap_pass *mipmap =
        poulsback_context_mipmap_target(c) ? c->mipmap_pass : NULL;
    struct pipe_fence_handle *fence = NULL;
    struct poulsback_ws_image *image = NULL;
    struct poulsback_ws_depth *depth = NULL;
    struct poulsback_ws_target place;
    struct poulsback_frame_use use = {.zs = true};
    uint64_t id = 0, t0 = trace_clock();
    uint32_t slot = UINT32_MAX;
    enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
    const bool slice_frame = c->slice != NULL;
    const bool resubmission = c->frame && job_kept(c);
    bool rejected = false; /* SUBMIT's own answer */
    bool mapped = false;   /* the acquire found a CPU transfer of the target open */
    bool ended = false;    /* the frame reached its submit */
    bool zs_skip = false, unneeded = false;
    int e;
    if (!c->frame) {
        if (c->depth_mip.resolving)
            return 0;
        e = cancel_depth_mip(c);
        if (e)
            return e;
        e = poulsback_context_slice_resolve(c);
        return e ? e : poulsback_context_textures_release(c);
    }
    /* st's invalidate holds for this flush alone. */
    const bool discard = c->zs_discard && c->swap_flush &&
                         poulsback_ws_render_draws(c->render) == c->zs_discard_draws;
    c->zs_discard = false;
    if (c->error && (!mipmap || mipmap->submit_attempted))
        return c->error;
    /* A frame that no clear or load began holds no draw, and a covering copy's cleared frame
     * without its draw would store the clear: both are dropped and the context goes on. */
    const unsigned mipmap_draws = mipmap && mipmap->expected_draws ? mipmap->expected_draws : 1u;
    if (!c->frame_cleared || (c->frame_cover && !poulsback_ws_render_draws(c->render)) ||
        (mipmap && (c->error || mipmap->draw_error ||
                    poulsback_ws_render_draws(c->render) != mipmap_draws))) {
        frame_discard(c);
        poulsback_context_query_frame(c, UINT32_MAX, NULL, POULSBACK_PUBLICATION_NOT);
        if (mipmap)
            c->t_draws = c->t_vertices = 0;
        poulsback_context_frame_closed(c);
        e = cancel_depth_mip(c);
        if (e)
            return e;
        e = poulsback_context_slice_resolve(c);
        return e ? e : poulsback_context_textures_release(c);
    }
    /* A frame without room here would be given up, unless it is a slice's that stays open once:
     * first retire_jobs gives back what the kernel's own wait does not free, and the storage is
     * acquired once more. A failed fence makes no retry. */
    for (bool reclaimed = false;; reclaimed = true) {
        /* a render needs a draw; a kept job has one */
        e = !poulsback_ws_render_frame_kept(c->render) ? poulsback_context_inert_object(c) : 0;
        if (!e && !image) {
            e = poulsback_resource_image_acquire(c->scene_target, &image);
            mapped = e == -EBUSY;
        }
        if (!e && c->scene_depth_target && !depth)
            e = poulsback_resource_depth_acquire(c->scene_depth_target, c->render, &depth);
        if (reclaimed)
            poulsback_ws_render_retried(c->render);
        if (!e || reclaimed || !poulsback_context_capacity(e) ||
            (slice_frame && !c->frame_refused && poulsback_ws_render_frame_kept(c->render)) ||
            retire_jobs(c))
            break;
        c->capacity[CAPACITY_RECLAIM]++;
        poulsback_ws_render_retry(c->render);
    }
    if (!e)
        e = poulsback_context_target_place(c, &place);
    if (!e && mipmap && mipmap->tail_offset) {
        place.offset = mipmap->tail_offset;
        place.span = mipmap->tail_span;
    }
    if (!e) {
        poulsback_ws_render_frame_use(c->render, &use);
        place.no_depth_load = c->no_depth_load;
        place.zfree = frame_zfree(c, &use, split);
        place.mask_cut = c->job_mask_cut;
        frame_region(c, &use, &place);
        /* At a swap that discards the planes the job stores no depth or stencil, on a kernel that
         * splits such a job (docs/internals/mesa/frames.md#discarded-window-depth). Nor does the
         * last part of a chain, whose depth came from the scratch, and which the engine never ends
         * Z-free; a part before it owes the next one its planes. */
        const bool window = ephemeral_window_zs(c);
        poulsback_context_swap_depth_used(c);
        unneeded = c->swap_flush && !split && poulsback_context_swap_depth_unneeded(c, window);
        zs_skip = !split && (discard || unneeded) && window &&
                  (c->chain_depth ? c->chain_depth == c->scene_depth_target : !place.zfree) &&
                  poulsback_ws_render_nostore_split(c->render);
        place.no_depth_store = zs_skip;
    }
    if (!e)
        e = poulsback_context_wide_load(c);
    if (!e)
        e = poulsback_context_query_submit(c, &slot);
    if (!e) {
        if (mipmap)
            mipmap->submit_attempted = true;
        ended = true;
        /* The one retry of a capacity refusal, which queued nothing
         * (docs/internals/kernel/execution.md): retire_jobs gives back what the kernel's wait does
         * not free, and the same job is submitted again, with a mask scratch if it lacked one. A
         * job that the flush before this one kept is such a retry from the start. A failed fence
         * makes none; whether a job kept across it may still run is SUBMIT's answer. */
        for (bool retry = resubmission && !retire_jobs(c);; retry = true) {
            if (retry) {
                c->capacity[CAPACITY_RECLAIM]++;
                poulsback_ws_render_retry(c->render);
            }
            e = poulsback_ws_render_submit_engine(c->render, image, &place, depth, split, &fence,
                                                  &id, &publication, &rejected);
            if (retry)
                poulsback_ws_render_retried(c->render);
            if (!e || retry || publication != POULSBACK_PUBLICATION_NOT ||
                !poulsback_context_capacity(e) || !poulsback_ws_render_frame_kept(c->render) ||
                retire_jobs(c))
                break;
        }
    }
    if (publication != POULSBACK_PUBLICATION_NOT && c->scene_target == c->colour_copy.image) {
        c->colour_copy.written = true;
        if (publication == POULSBACK_PUBLICATION_MAY || e)
            poulsback_context_colour_copy_hold(c, e ? e : -EIO);
    }
    /* A slice frame refused for capacity stays open once, with its query counters and texture
     * holds: a kept job or its draws go with the next flush, the only one that a query wait or
     * framebuffer change has to wait for. A second refusal, a split's part, or a frame the render
     * has nothing of is dropped, and the slice goes on without it
     * (docs/internals/mesa/frames.md#volume-slice-frames). */
    const bool refused =
        slice_frame && publication == POULSBACK_PUBLICATION_NOT && poulsback_context_capacity(e);
    const bool kept = refused && !(ended ? resubmission || split : c->frame_refused) &&
                      poulsback_ws_render_frame_kept(c->render);
    const bool given_up = refused && !kept;
    if (kept && !ended)
        c->frame_refused = true;
    /* Only publication NOT may discard what the frame holds. */
    if (e && publication == POULSBACK_PUBLICATION_NOT && (!slice_frame || given_up))
        frame_discard(c);
    /* The chain's last part loaded the scratch. A dropped store invalidates the planes below. */
    if (publication != POULSBACK_PUBLICATION_NOT && !split && c->chain_depth) {
        if (c->chain_depth == c->scene_depth_target)
            pipe_resource_reference(&c->chain_depth, NULL);
        else
            poulsback_context_chain_given_up(c);
    }
    if (kept) {
        if (slot != UINT32_MAX)
            c->query_next--;
    } else {
        poulsback_context_query_frame(c, slot, fence, publication);
    }
    if (slice_frame && publication != POULSBACK_PUBLICATION_NOT) {
        poulsback_context_frame_closed(c);
        c->t_draws = c->t_vertices = 0;
    }
    if (slice_frame)
        e = poulsback_context_slice_submit(c, split, fence, publication, e);
    if (e && publication == POULSBACK_PUBLICATION_NOT && (!c->slice || given_up)) {
        c->t_draws = c->t_vertices = 0;
        poulsback_context_frame_closed(c);
    }
    if (depth) {
        int cleanup = poulsback_ws_depth_unref(depth);
        if (!e)
            e = cleanup;
    }
    if (image) {
        int cleanup = poulsback_ws_image_unref(image);
        if (!e)
            e = cleanup;
    }
    if (!kept) {
        if (!e && use.bo_pressure && !c->moves.pressure && !c->mipmap_pass)
            poulsback_resource_pack_held(&c->moves, c->frame_texture, c->frame_image,
                                         c->frame_texture_count);
        int cleanup = poulsback_context_textures_release(c);
        if (!e)
            e = cleanup;
    }
    if (e) {
        /* Nothing reached the GPU: the frame's work is lost, named and counted, and the context
         * goes on. A mipmap pass's level is then made by the CPU. */
        const bool dropped = publication == POULSBACK_PUBLICATION_NOT &&
                             poulsback_context_capacity(e) && (!c->slice || given_up);
        /* A dropped frame's submitted parts wrote only the staged depth level's copy: the level
         * keeps its bytes. */
        if (c->depth_mip.active) {
            if (publication == POULSBACK_PUBLICATION_NOT && (!c->depth_mip.submitted || dropped))
                (void)poulsback_context_depth_mip_finish(c, false, NULL);
            else
                (void)poulsback_resource_stage_end(c->depth_mip.canonical, &c->base, true);
        }
        if (fence)
            c->base.screen->fence_reference(c->base.screen, &fence, NULL);
        if (dropped)
            poulsback_context_frame_dropped(c, e);
        /* the caller's next flush submits the kept job or resolves the slice */
        if (slice_frame && poulsback_context_capacity(e))
            return e;
        if (dropped) {
            const int r = poulsback_context_reclaim(c);
            return r && !poulsback_context_capacity(r) ? refuse(c, r) : 0;
        }
        /* SUBMIT's own EINVAL or ENOENT, or an open CPU transfer of the target, is a client error:
         * the frame is dropped and the context goes on. The same errno from a driver guard is a
         * broken invariant. */
        if (publication == POULSBACK_PUBLICATION_NOT &&
            (((e == -EINVAL || e == -ENOENT) && rejected) || mapped) && !c->slice) {
            c->capacity[CAPACITY_DROP]++;
            fprintf(stderr, "poulsback: frame dropped before submit (%d): %s\n", e,
                    mapped ? "target mapped" : "request rejected");
            return 0;
        }
        return refuse(c, e);
    }
    /* st invalidated the planes before a flush that DISCARD covers; here nobody has. */
    if (zs_skip && unneeded)
        poulsback_resource_zs_set_valid(c->scene_depth_target, false);
    /* The planes are valid after a job that wrote them. A part that used neither depth nor stencil
     * keeps the entry as it was, so an invalid one costs the next part no load. The chain's first
     * published part records the entry to return to if the chain is given up. */
    if (!zs_skip && !slice_frame && c->scene_depth_target && (use.zs || split)) {
        p_atomic_inc(poulsback_resource_depth_writes(c->scene_depth_target));
        if (c->scene_depth_target != c->fanout_depth)
            c->fanout_writes++;
        if (split && !c->chain_depth) {
            pipe_resource_reference(&c->chain_depth, c->scene_depth_target);
            c->chain_zs_entry = c->frame_zs_entry_valid;
        }
        const bool stencil_kept =
            !c->no_depth_load && (c->frame_zs_entry_valid & POULSBACK_ZS_VALID_STENCIL);
        const bool stencil_written =
            poulsback_context_stencil_target(c) &&
            (stencil_kept || c->frame_stencil_cleared || c->stencil_ready || c->stencil_dirty);
        poulsback_resource_zs_update_valid(c->scene_depth_target, 0u,
                                           POULSBACK_ZS_VALID_DEPTH |
                                               (stencil_written ? POULSBACK_ZS_VALID_STENCIL : 0u));
    }
    if (!slice_frame && fence)
        c->base.screen->fence_reference(c->base.screen, &c->last_fence, fence);
    e = poulsback_context_wide_frame_stored(c);
    if (e) {
        c->base.screen->fence_reference(c->base.screen, &fence, NULL);
        return refuse(c, e);
    }
    if (c->depth_mip.active && split)
        c->depth_mip.submitted = true;
    if (c->depth_mip.active && !split) {
        poulsback_context_frame_closed(c);
        e = poulsback_context_depth_mip_finish(c, true, fence);
        if (e) {
            if (fence)
                c->base.screen->fence_reference(c->base.screen, &fence, NULL);
            return refuse(c, e);
        }
    }
    c->base.screen->fence_reference(c->base.screen, &fence, NULL);
    if (mipmap)
        mipmap->job_id = id;
    POULSBACK_TRACE("frame: draws %u, vertices %u, first draw to flush %.1f ms, submit %.1f\n",
                    c->t_draws, c->t_vertices, (double)(t0 - c->t_frame_begin) / 1e6,
                    (double)(trace_clock() - t0) / 1e6);
    c->t_draws = c->t_vertices = 0;
    poulsback_context_frame_closed(c);
    return 0;
}
/* After the flush of a swap. */
void poulsback_context_swapped(struct poulsback_context *c)
{
    poulsback_context_swap_depth_next(c, window_colour(c) ? c->fb.zsbuf.texture : NULL);
}
int poulsback_context_flush_frame(struct poulsback_context *c)
{
    return flush(c, false);
}
/* With a depth attachment the continuation begins at once, load committed: the next job must take
 * the engine's scratch whatever becomes of the draw that caused the split, or the chain is given up
 * and the attachment keeps the depth from before it. */
int poulsback_context_split_frame(struct poulsback_context *c)
{
    const bool depth = c->scene_depth_target != NULL;
    const int e = flush(c, true);
    return e || !depth ? e : poulsback_context_frame_start(c);
}
static bool fb_names(const struct pipe_framebuffer_state *fb, const struct pipe_resource *r)
{
    for (unsigned i = 0; i < fb->nr_cbufs; i++)
        if (fb->cbufs[i].texture == r)
            return true;
    return fb->zsbuf.texture == r;
}
/* Whether NEXT is the held clear's framebuffer again, whose replay restores the clear. */
static bool fb_replays(const struct pipe_framebuffer_state *held,
                       const struct pipe_framebuffer_state *next)
{
    return util_framebuffer_state_equal(held, next);
}
bool poulsback_context_clear_defer(struct poulsback_context *c,
                                   const struct pipe_framebuffer_state *next)
{
    const struct pipe_resource *t = c->fb.cbufs[0].texture;
    if (c->pending_busy || c->error || !c->frame || !c->frame_cleared || !c->clear_only ||
        c->pending_clears == POULSBACK_PENDING_CLEARS || poulsback_ws_render_draws(c->render) ||
        poulsback_ws_render_frame_kept(c->render) || c->frame_query_mask || c->frame_cover ||
        c->frame_refused || c->mipmap_pass || c->slice || c->fanout.nr_cbufs ||
        c->depth_mip.active || c->depth_mip.canonical || c->colour_copy.image ||
        c->colour_copy.written || c->framebuffer_pending || c->fb.nr_cbufs != 1 || !t ||
        c->fb.zsbuf.texture || poulsback_surface_mixed(&c->fb) != POULSBACK_MIXED_NONE ||
        c->scene_target != t || c->scene_depth_target || c->bound_fb.nr_cbufs != 1 ||
        c->bound_fb.cbufs[0].texture != t || c->bound_fb.zsbuf.texture ||
        (next && fb_names(next, t)) || poulsback_sampler_bank_samples(c->samplers, t))
        return false;
    struct poulsback_pending_clear *held = &c->pending_clear[c->pending_clears++];
    memset(&held->fb, 0, sizeof(held->fb));
    util_copy_framebuffer_state(&held->fb, &c->bound_fb);
    held->value = c->clear_value;
    frame_discard(c);
    poulsback_context_query_frame(c, UINT32_MAX, NULL, POULSBACK_PUBLICATION_NOT);
    poulsback_context_frame_closed(c);
    const int e = poulsback_context_textures_release(c);
    if (e)
        refuse(c, e);
    return true;
}
/* The caller owns the framebuffer reference of the returned clear. */
static struct poulsback_pending_clear pending_take(struct poulsback_context *c, unsigned k)
{
    const struct poulsback_pending_clear held = c->pending_clear[k];
    c->pending_clears--;
    for (unsigned i = k; i < c->pending_clears; i++)
        c->pending_clear[i] = c->pending_clear[i + 1];
    return held;
}
/* Renders HELD's clear as a frame of its own; the caller rebinds its framebuffer. A capacity
 * refusal is retried once after a reclaim; only a stopped context fails. */
static int pending_render(struct poulsback_context *c, struct poulsback_pending_clear *held)
{
    int e = 0;
    for (unsigned attempt = 0; attempt < 2u && !c->error; attempt++) {
        c->base.set_framebuffer_state(&c->base, &held->fb);
        c->base.clear(&c->base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &held->value, 1.0, 0);
        e = c->error ? c->error : poulsback_context_flush_frame(c);
        if (!poulsback_context_capacity(e) || attempt || poulsback_context_reclaim(c))
            break;
    }
    return c->error ? c->error : e;
}
int poulsback_context_pending_commit(struct poulsback_context *c, const struct pipe_resource *r)
{
    bool named = false;
    for (unsigned k = 0; k < c->pending_clears; k++)
        named |= !r || c->pending_clear[k].fb.cbufs[0].texture == r;
    if (!named || c->pending_busy)
        return 0;
    const int refused = poulsback_context_framebuffer_ready(c);
    int e = refused;
    struct pipe_framebuffer_state own = {0};
    util_copy_framebuffer_state(&own, &c->bound_fb);
    c->pending_busy = true;
    bool rebind = false;
    for (unsigned k = 0; k < c->pending_clears;) {
        if (r && c->pending_clear[k].fb.cbufs[0].texture != r) {
            k++;
            continue;
        }
        struct poulsback_pending_clear held = pending_take(c, k);
        /* A target only this clear still holds is never read again. After a refused change or a
         * stopped context the clear is counted as a dropped frame: rendered later it could
         * overwrite newer pixels. */
        if (p_atomic_read(&held.fb.cbufs[0].texture->reference.count) > 1) {
            if (refused || c->error) {
                poulsback_context_frame_dropped(c, refused ? refused : c->error);
            } else {
                const int rendered = pending_render(c, &held);
                e = e ? e : rendered;
                rebind = true;
            }
        }
        util_unreference_framebuffer_state(&held.fb);
    }
    if (rebind)
        c->base.set_framebuffer_state(&c->base, &own);
    util_unreference_framebuffer_state(&own);
    c->pending_busy = false;
    if (rebind)
        poulsback_context_pending_replay(c);
    return e ? e : c->error;
}
int poulsback_context_pending_bind(struct poulsback_context *c,
                                   const struct pipe_framebuffer_state *next)
{
    for (unsigned k = 0; k < c->pending_clears; k++) {
        const struct poulsback_pending_clear *held = &c->pending_clear[k];
        if (fb_names(next, held->fb.cbufs[0].texture) && !fb_replays(&held->fb, next)) {
            const int e = poulsback_context_pending_commit(c, held->fb.cbufs[0].texture);
            if (e)
                return e;
            k = UINT_MAX; /* the list changed: from its start again */
        }
    }
    return 0;
}
void poulsback_context_pending_replay(struct poulsback_context *c)
{
    for (unsigned k = 0; !c->pending_busy && !c->error && k < c->pending_clears; k++) {
        if (!fb_replays(&c->pending_clear[k].fb, &c->bound_fb))
            continue;
        struct poulsback_pending_clear held = pending_take(c, k);
        c->pending_busy = true;
        c->base.clear(&c->base, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &held.value, 1.0, 0);
        c->pending_busy = false;
        util_unreference_framebuffer_state(&held.fb);
        return;
    }
}
void poulsback_context_pending_release(struct poulsback_context *c)
{
    while (c->pending_clears)
        util_unreference_framebuffer_state(&c->pending_clear[--c->pending_clears].fb);
}
/* Reserves load, helpers and foreground as one, before anything is appended. */
static int operation_prepare(struct poulsback_context *c, const struct poulsback_load_plan *load,
                             const struct poulsback_object_plan *objects,
                             const struct poulsback_frame_prepare *foreground,
                             uint32_t foreground_count, uint32_t stream_bytes,
                             uint32_t anonymous_bos)
{
    struct poulsback_frame_prepare items[SGX535_MASK_OBJECTS + 4u]; /* load, offset, a pair */
    uint32_t count = 0;
    const bool first_cut = objects && objects->mask_cut && !c->job_mask_cut;
    if (!first_cut)
        c->mask_cut_ended = false;
    if (load && load->needed && !load->sampled && !load->no_color_load) {
        items[count++] = (struct poulsback_frame_prepare){.shape = &load->shape, .gpu = &load->gpu};
        if (stream_bytes > POULSBACK_FRAME_VERTEX_BYTES - sizeof(load->vertices) - 15u)
            return -E2BIG;
        stream_bytes += sizeof(load->vertices) + 15u;
    }
    for (uint32_t i = 0; objects && i < objects->count; ++i)
        items[count++] =
            (struct poulsback_frame_prepare){.shape = &objects->object[i].shape,
                                             .vertex_bytes = 6u * 16u,
                                             .isp_groups = objects->object[i].isp_groups};
    for (uint32_t i = 0; i < foreground_count; ++i)
        items[count++] = foreground[i];
    if (!count) {
        int e = load && load->needed ? poulsback_ws_render_load(c->render, load->sampled) : 0;
        return e < 0 ? refuse(c, e) : e;
    }
    /* The job's first cut of the draw mask needs the engine's mask scratch, for the attachment's
     * extent (docs/internals/mesa/frames.md#without-the-scratch). Without one a job that holds
     * draws ends before the cut, once, so that those draws still render. */
    if (first_cut) {
        const struct pipe_resource *zs = c->fb.zsbuf.texture;
        int e = poulsback_ws_render_mask_ready(c->render, MAX2(c->fb.width, zs ? zs->width0 : 0u),
                                               MAX2(c->fb.height, zs ? zs->height0 : 0u));
        if (e < 0)
            return refuse(c, e);
        const bool end = e == POULSBACK_ENGINE_MASK_NONE && !c->mask_cut_ended && !c->mipmap_pass &&
                         poulsback_ws_render_draws(c->render);
        c->mask_cut_ended = end;
        if (end)
            return POULSBACK_PREPARE_NO_FIT;
    }
    const bool mask = c->job_mask_cut || (objects && objects->mask_cut);
    const struct poulsback_frame_space space = {
        .items = items,
        .item_count = count,
        .objects = count,
        .stream_bytes = stream_bytes,
        .anonymous_bos = anonymous_bos + (mask ? POULSBACK_ENGINE_MASK_BOS : 0u)};
    int e = poulsback_ws_render_prepare(c->render, &space, items, count);
    /* nothing appended: the caller reclaims a capacity miss */
    if (poulsback_context_capacity(e))
        return e;
    /* Opens the slot before any upload. A depth or stencil load alone needs no draw of the old
     * colour. */
    if (!e && load && load->needed && (load->sampled || load->no_color_load))
        e = poulsback_ws_render_load(c->render, load->sampled);
    return e < 0 ? refuse(c, e) : e;
}

int poulsback_context_operation_prepare(struct poulsback_context *c,
                                        const struct poulsback_load_plan *load,
                                        const struct poulsback_object_plan *objects,
                                        const struct poulsback_frame_prepare *foreground,
                                        uint32_t stream_bytes, uint32_t anonymous_bos)
{
    return operation_prepare(c, load, objects, foreground, foreground ? 1u : 0u, stream_bytes,
                             anonymous_bos);
}

int poulsback_context_operation_prepare_pair(struct poulsback_context *c,
                                             const struct poulsback_load_plan *load,
                                             const struct poulsback_object_plan *objects,
                                             const struct poulsback_frame_prepare foreground[2],
                                             uint32_t stream_bytes, uint32_t anonymous_bos)
{
    if (!foreground)
        return -EINVAL;
    return operation_prepare(c, load, objects, foreground, 2u, stream_bytes, anonymous_bos);
}

int poulsback_context_load_begin(struct poulsback_context *c,
                                 struct poulsback_texture_capture *capture, bool cover,
                                 struct poulsback_load_plan *load)
{
    int e = poulsback_context_ensure_frame(c);
    return e ? e : poulsback_context_load_prepare(c, capture, cover, load);
}

/* After a capacity miss, before any append: ends the frame so that the batch opens another. An
 * empty frame slot takes any batch, so a miss on one is refused; an empty utility slot's frame
 * closes and the batch opens a frame slot. */
int poulsback_context_batch_continue(struct poulsback_context *c, unsigned attempt)
{
    const bool utility = poulsback_ws_render_utility_open(c->render);
    if (attempt || c->mipmap_pass || (!utility && !poulsback_ws_render_draws(c->render)))
        return -E2BIG;
    /* As at the loop budget, keep depth exact across an internal job boundary.
     * A later draw of the same geometry can test for equality. */
    if (!utility && !c->wide.active && !c->banded && c->fb.zsbuf.texture && depth_split_ready(c))
        return poulsback_context_split_frame(c);
    const int e = poulsback_context_flush_frame(c);
    if (!e && poulsback_ws_render_utility_open(c->render))
        frame_discard(c);
    return e;
}

/* Jobs end in order, so the last one's fence frees the storage of every earlier one and of
 * attachments and textures deleted since. No deadline of its own; a failed fence frees nothing.
 * Then the screen gives back what it keeps idle, those jobs' buffer storage included. */
static int retire_jobs(struct poulsback_context *c)
{
    int e = 0;
    if (c->last_fence) {
        e = poulsback_fence_wait(c->base.screen, c->last_fence);
        if (e)
            return e;
        e = poulsback_ws_render_reap(c->render);
        poulsback_ws_render_witnesses_done(c->render);
    }
    poulsback_resource_reclaim(c->base.screen);
    return e == -EBUSY ? 0 : e;
}

/* The attachment never received the scratch and holds the planes from before the chain: bits its
 * entry lacked then are cleared again, and none is set. */
void poulsback_context_chain_given_up(struct poulsback_context *c)
{
    if (!c->chain_depth)
        return;
    poulsback_resource_zs_update_valid(
        c->chain_depth,
        (uint8_t)((POULSBACK_ZS_VALID_DEPTH | POULSBACK_ZS_VALID_STENCIL) & ~c->chain_zs_entry),
        0u);
    pipe_resource_reference(&c->chain_depth, NULL);
}
void poulsback_context_frame_dropped(struct poulsback_context *c, int e)
{
    if (!c->capacity[CAPACITY_DROP]++)
        fprintf(stderr, "poulsback: frame dropped before submit (%d): no room\n", e);
}
int poulsback_context_reclaim(struct poulsback_context *c)
{
    int e = 0;
    c->capacity[CAPACITY_RECLAIM]++;
    if (!c->mipmap_pass && poulsback_ws_render_draws(c->render))
        e = poulsback_context_flush_frame(c);
    if (e)
        return e;
    e = retire_jobs(c);
    if (!e)
        poulsback_ws_render_retry(c->render); /* the caller's retry may wait in the kernel */
    return e;
}

int poulsback_context_operation_commit(struct poulsback_context *c,
                                       struct poulsback_texture_capture *capture,
                                       const struct poulsback_load_plan *load,
                                       const struct poulsback_object_plan *objects)
{
    int e = capture ? poulsback_context_texture_capture_adopt(c, capture) : 0;
    if (!e)
        e = poulsback_context_load_commit(c, load);
    if (!e)
        e = poulsback_context_objects_emit(c, objects);
    return e ? refuse(c, e) : 0;
}

void poulsback_context_frame_init(struct poulsback_context *c)
{
    c->base.clear = clear;
}

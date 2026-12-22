// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_surface.h"
#include "poulsback_resource.h"
#include "poulsback_texture.h"
#include "pipe/p_state.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_framebuffer.h"
#include <errno.h>
#include <stdint.h>
#include <string.h>

bool poulsback_surface_depth_only(const struct pipe_framebuffer_state *fb)
{
    const struct pipe_resource *r = fb->zsbuf.texture;
    return !fb->nr_cbufs && fb->width && fb->width <= 2048 && fb->height && fb->height <= 2048 &&
           r &&
           (fb->zsbuf.format == PIPE_FORMAT_Z16_UNORM ||
            fb->zsbuf.format == PIPE_FORMAT_Z24_UNORM_S8_UINT ||
            fb->zsbuf.format == PIPE_FORMAT_Z24X8_UNORM) &&
           poulsback_texture_flat(r->target) && !r->nr_samples && !r->nr_storage_samples;
}

bool poulsback_surface_format(const struct pipe_surface *s)
{
    return s->format == s->texture->format || s->format == util_format_linear(s->texture->format);
}

/* The slice is drawn in a B8G8R8A8 staging image, which is copied into the volume's 4-byte texels
 * (poulsback_context_slice.c). No read returns the fourth byte of B8G8R8X8. */
bool poulsback_surface_slice_format(unsigned format)
{
    return format == PIPE_FORMAT_B8G8R8A8_UNORM || format == PIPE_FORMAT_B8G8R8X8_UNORM;
}

bool poulsback_surface_form(const struct pipe_surface *s)
{
    const struct pipe_resource *r = s->texture;
    /* a texture in EMGD's layouts: a 2D level or a cube face of its size (the context renders the
     * twiddled ones it can), or an sRGB rectangle, which st attaches as its linear twin */
    const bool laid_out = !poulsback_resource_texture(s->texture, NULL);
    return poulsback_surface_format(s) &&
           (laid_out
                ? (r->target == PIPE_TEXTURE_3D && poulsback_surface_slice_format(r->format)) ||
                      r->target == PIPE_TEXTURE_2D || r->target == PIPE_TEXTURE_CUBE ||
                      r->target == PIPE_TEXTURE_1D ||
                      (r->target == PIPE_TEXTURE_RECT && util_format_is_srgb(r->format))
                : r->target == PIPE_TEXTURE_2D || r->target == PIPE_TEXTURE_RECT ||
                      r->target == PIPE_TEXTURE_1D);
}

enum poulsback_mixed_framebuffer poulsback_surface_mixed(const struct pipe_framebuffer_state *fb)
{
    const struct pipe_surface *s = &fb->cbufs[0], *z = &fb->zsbuf;
    const struct pipe_resource *colour = s->texture, *depth = z->texture;
    if (fb->nr_cbufs != 1 || !fb->width || !fb->height || !colour || !depth ||
        !poulsback_surface_form(s) || !poulsback_texture_flat(depth->target) ||
        colour->nr_samples || colour->nr_storage_samples || depth->nr_samples ||
        depth->nr_storage_samples)
        return POULSBACK_MIXED_NONE;
    const unsigned colour_width = u_minify(colour->width0, s->level),
                   colour_height = u_minify(colour->height0, s->level),
                   depth_width = u_minify(depth->width0, z->level),
                   depth_height = u_minify(depth->height0, z->level);
    if (fb->width > colour_width || fb->height > colour_height || fb->width > depth_width ||
        fb->height > depth_height)
        return POULSBACK_MIXED_NONE;
    if (fb->width != colour_width || fb->width != depth_width)
        return POULSBACK_MIXED_AXES;
    return fb->height != colour_height || fb->height != depth_height ? POULSBACK_MIXED_HEIGHT
                                                                     : POULSBACK_MIXED_NONE;
}

int poulsback_surface_framebuffer_set(struct pipe_screen *screen,
                                      struct pipe_framebuffer_state *dst,
                                      const struct pipe_framebuffer_state *src)
{
    struct pipe_framebuffer_state candidate;
    uint32_t stride;
    uint64_t bytes;
    if (!screen || !dst || !src)
        return -EINVAL;
    const bool mixed = poulsback_surface_mixed(src) != POULSBACK_MIXED_NONE;
    if (src->nr_cbufs > 1 || src->resolve || src->viewmask || src->pls_enabled ||
        src->samples > 1 || src->layers > 1)
        return -EOPNOTSUPP;
    for (unsigned i = src->nr_cbufs; i < PIPE_MAX_COLOR_BUFS; i++)
        if (src->cbufs[i].texture)
            return -EINVAL;
    if (src->nr_cbufs) {
        const struct pipe_surface *s = &src->cbufs[0];
        struct pipe_resource *r = s->texture;
        const bool laid_out = r && !poulsback_resource_texture(r, NULL);
        /* -EOPNOTSUPP: the draws into it are skipped */
        if (!r || !poulsback_surface_form(s))
            return -EOPNOTSUPP;
        if (r->screen != screen || !src->width || !src->height ||
            (laid_out ? s->level > r->last_level ||
                            (!mixed && (src->width != u_minify(r->width0, s->level) ||
                                        src->height != u_minify(r->height0, s->level)))
                      : src->width > r->width0 || src->height > r->height0))
            return -EINVAL;
        if ((laid_out ? s->first_layer != s->last_layer ||
                            s->last_layer >= (r->target == PIPE_TEXTURE_3D
                                                  ? u_minify(r->depth0, s->level)
                                                  : r->array_size)
                      : s->level || s->first_layer || s->last_layer || r->last_level ||
                            r->array_size != 1 || r->depth0 != 1) ||
            s->nr_samples > 1 || !(r->bind & PIPE_BIND_RENDER_TARGET))
            return -EOPNOTSUPP;
        int error = laid_out ? 0 : poulsback_resource_layout(r, &stride, &bytes);
        if (error)
            return error;
        if (!laid_out &&
            ((uint64_t)stride < (uint64_t)r->width0 * 4 || (uint64_t)stride * r->height0 > bytes))
            return -EPROTO;
    } else if ((src->width || src->height) && !poulsback_surface_depth_only(src)) {
        return -EOPNOTSUPP;
    }
    if (src->zsbuf.texture) {
        const struct pipe_surface *s = &src->zsbuf;
        struct pipe_resource *r = s->texture;
        struct poulsback_depth_capture_description depth;
        if (r == src->cbufs[0].texture || r->screen != screen || s->format != r->format ||
            s->level || s->first_layer || s->last_layer || s->nr_samples > 1 ||
            poulsback_resource_depth_capture_description(r, &depth) ||
            /* Mesa's surface may inherit the resource's sample count */
            (s->nr_samples && s->nr_samples != depth.samples) ||
            ((depth.width != src->width || depth.height != src->height) && !mixed))
            return -EOPNOTSUPP;
    }
    candidate = *src;
    /* The new references are taken first: dst may hold the last one to an incoming texture. */
    for (unsigned i = 0; i < PIPE_MAX_COLOR_BUFS; i++) {
        candidate.cbufs[i].texture = NULL;
        if (i < src->nr_cbufs)
            pipe_resource_reference(&candidate.cbufs[i].texture, src->cbufs[i].texture);
    }
    candidate.zsbuf.texture = NULL;
    if (src->zsbuf.texture)
        pipe_resource_reference(&candidate.zsbuf.texture, src->zsbuf.texture);
    candidate.resolve = NULL;
    util_unreference_framebuffer_state(dst);
    *dst = candidate;
    return 0;
}

/* GL_FRONT_AND_BACK and GL_LEFT bind the front and the back buffer. The hardware path has one
 * target, so the context replays every draw and clear per target. */
bool poulsback_surface_fanout(const struct pipe_framebuffer_state *fb)
{
    if (fb->nr_cbufs < 2 || fb->nr_cbufs > PIPE_MAX_COLOR_BUFS)
        return false;
    const struct pipe_surface *first = &fb->cbufs[0];
    if (!first->texture)
        return false;
    for (unsigned i = 1; i < fb->nr_cbufs; i++) {
        const struct pipe_surface *s = &fb->cbufs[i];
        if (!s->texture || s->texture == first->texture || s->format != first->format ||
            s->level != first->level || s->first_layer != first->first_layer ||
            s->last_layer != first->last_layer || s->nr_samples != first->nr_samples ||
            s->texture->target != first->texture->target ||
            s->texture->width0 != first->texture->width0 ||
            s->texture->height0 != first->texture->height0)
            return false;
    }
    return true;
}

/* takes no references; the binder takes its own */
void poulsback_surface_fanout_target(const struct pipe_framebuffer_state *all, unsigned t,
                                     struct pipe_framebuffer_state *one)
{
    *one = *all;
    one->nr_cbufs = 1;
    one->cbufs[0] = all->cbufs[t];
    memset(&one->cbufs[1], 0, sizeof(one->cbufs) - sizeof(one->cbufs[0]));
}

/* Only one draw buffer's channel mask exists (no EXT_draw_buffers2), so it serves every target.
 * Depth and stencil are cleared with target 0 alone. */
unsigned poulsback_surface_fanout_clear(unsigned buffers, uint32_t colors, unsigned t,
                                        uint32_t *target_colors)
{
    *target_colors = colors & 0xf;
    return ((buffers & (PIPE_CLEAR_COLOR0 << t)) ? PIPE_CLEAR_COLOR0 : 0) |
           (t ? 0 : buffers & PIPE_CLEAR_DEPTHSTENCIL);
}

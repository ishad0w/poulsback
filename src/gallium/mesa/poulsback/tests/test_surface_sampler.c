// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Actual Mesa26 descriptors/references. Canonical image-storage lookup is an
 * explicit CPU boundary; there are no pixels, descriptors or GPU operations. */
#include "poulsback_surface.h"
#include "poulsback_sampler.h"
#include "poulsback_resource.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/u_inlines.h"
#include "util/u_framebuffer.h"
/* The release build sets NDEBUG (b_ndebug=true); this test checks with assert() and keeps it. */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct pipe_resource *images[3];
static unsigned destroyed, view_destroys;
int poulsback_resource_depth_capture_description(struct pipe_resource *resource,
                                                 struct poulsback_depth_capture_description *out)
{
    const unsigned format =
        resource->format == PIPE_FORMAT_Z16_UNORM           ? POULSBACK_DEPTH_CAPTURE_D16
        : resource->format == PIPE_FORMAT_Z24X8_UNORM       ? POULSBACK_DEPTH_CAPTURE_D24X8
        : resource->format == PIPE_FORMAT_Z24_UNORM_S8_UINT ? POULSBACK_DEPTH_CAPTURE_D24S8
                                                            : 0;
    if (resource != images[1] || !format)
        return -EOPNOTSUPP;
    *out =
        (struct poulsback_depth_capture_description){format, resource->width0, resource->height0};
    return 0; /* Explicit canonical metadata boundary; no depth backing. */
}
static void destroy_resource(struct pipe_screen *s, struct pipe_resource *r)
{
    unsigned i;
    assert(s == r->screen && !r->reference.count);
    for (i = 0; i < 3 && images[i] != r; i++) {
    }
    assert(i < 3);
    images[i] = NULL;
    destroyed++;
    free(r);
}
int poulsback_resource_texture(struct pipe_resource *r, struct sgx535_texture_layout *out)
{
    (void)r;
    (void)out;
    return -ENOENT; /* This fixture's images are stride images. */
}
int poulsback_resource_layout(struct pipe_resource *r, uint32_t *stride, uint64_t *bytes)
{
    unsigned i;
    for (i = 0; i < 3 && images[i] != r; i++) {
    }
    if (i == 3)
        return -EINVAL;
    *stride = ((r->width0 + 31u) & ~31u) * 4u;
    *bytes = (uint64_t)*stride * r->height0;
    return 0;
}
static struct pipe_resource *image(struct pipe_screen *s, unsigned slot)
{
    assert(!images[slot]);
    struct pipe_resource *r = calloc(1, sizeof(*r));
    assert(r);
    *r = (struct pipe_resource){.screen = s,
                                .target = PIPE_TEXTURE_2D,
                                .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                .width0 = 32,
                                .height0 = 32,
                                .depth0 = 1,
                                .array_size = 1,
                                .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW};
    pipe_reference_init(&r->reference, 1);
    images[slot] = r;
    return r;
}
/* One colour and depth pair of the given targets, extents and depth format: the framebuffer the
 * GL builds (their intersection), its mixed form and the binder's answer, references kept only
 * on success. */
static void attachment_pair(struct pipe_screen *screen, struct pipe_resource *colour,
                            struct pipe_resource *depth, enum pipe_format format,
                            const unsigned extent[4], enum poulsback_mixed_framebuffer want)
{
    struct pipe_framebuffer_state fb = {0}, input = {.nr_cbufs = 1};
    depth->format = format;
    colour->width0 = extent[0];
    colour->height0 = extent[1];
    depth->width0 = extent[2];
    depth->height0 = extent[3];
    input.width = MIN2(extent[0], extent[2]);
    input.height = MIN2(extent[1], extent[3]);
    input.cbufs[0] = (struct pipe_surface){.texture = colour, .format = colour->format};
    input.zsbuf = (struct pipe_surface){.texture = depth, .format = format};
    assert(poulsback_surface_mixed(&input) == want);
    assert(!poulsback_surface_framebuffer_set(screen, &fb, &input));
    assert(colour->reference.count == 2 && depth->reference.count == 2);
    util_unreference_framebuffer_state(&fb);
    /* the GL never builds a framebuffer larger than an attachment: refused, nothing kept */
    for (unsigned axis = 0; axis < 2; axis++) {
        struct pipe_framebuffer_state larger = input;
        if (axis)
            larger.height++;
        else
            larger.width++;
        assert(poulsback_surface_mixed(&larger) == POULSBACK_MIXED_NONE);
        /* past the colour image: an invalid binding; past the depth alone: no form */
        const bool past_colour = larger.width > extent[0] || larger.height > extent[1];
        assert(poulsback_surface_framebuffer_set(screen, &fb, &larger) ==
               (past_colour ? -EINVAL : -EOPNOTSUPP));
        assert(!fb.nr_cbufs && colour->reference.count == 1 && depth->reference.count == 1);
    }
}
static void attachment_extents(struct pipe_screen *screen)
{
    /* Stride arms: a 120x100 colour against a depth narrower or wider (87, 175), shorter or
     * taller (61, 163), both smaller or larger, and crossed; the framebuffer is the intersection.
     * A width differs: the depth keeps its own ZLS pitch (AXES); heights alone: HEIGHT. */
    static const struct {
        unsigned extent[4];
        enum poulsback_mixed_framebuffer mixed;
    } arms[] = {
        {{120, 100, 87, 100}, POULSBACK_MIXED_AXES},
        {{120, 100, 175, 100}, POULSBACK_MIXED_AXES},
        {{120, 100, 120, 61}, POULSBACK_MIXED_HEIGHT},
        {{120, 100, 120, 163}, POULSBACK_MIXED_HEIGHT},
        {{120, 100, 87, 61}, POULSBACK_MIXED_AXES},
        {{120, 100, 175, 163}, POULSBACK_MIXED_AXES},
        {{120, 100, 87, 163}, POULSBACK_MIXED_AXES},
        {{120, 100, 175, 61}, POULSBACK_MIXED_AXES},
        {{120, 100, 120, 100}, POULSBACK_MIXED_NONE},
        {{2047, 33, 33, 2047}, POULSBACK_MIXED_AXES},
        {{64, 64, 2048, 2048}, POULSBACK_MIXED_AXES},
        {{2048, 2048, 64, 64}, POULSBACK_MIXED_AXES},
    };
    /* every depth plane (Z16 and Z24X8 are views of the same D24S8 planes) and every flat target
     * of either attachment; a 1D level is one row */
    static const enum pipe_format planes[] = {PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                              PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_Z16_UNORM};
    static const enum pipe_texture_target targets[] = {PIPE_TEXTURE_2D, PIPE_TEXTURE_RECT,
                                                       PIPE_TEXTURE_1D};
    static const enum pipe_format colours[] = {PIPE_FORMAT_B8G8R8A8_UNORM,
                                               PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_B5G6R5_UNORM,
                                               PIPE_FORMAT_A8_UNORM};
    struct pipe_resource *colour = image(screen, 0), *depth = image(screen, 1);
    depth->bind = PIPE_BIND_DEPTH_STENCIL;
    unsigned pairs = 0;
    for (unsigned f = 0; f < ARRAY_SIZE(planes); f++)
        for (unsigned c = 0; c < ARRAY_SIZE(targets); c++)
            for (unsigned z = 0; z < ARRAY_SIZE(targets); z++)
                for (unsigned i = 0; i < ARRAY_SIZE(arms); i++) {
                    unsigned extent[4];
                    memcpy(extent, arms[i].extent, sizeof(extent));
                    colour->target = targets[c];
                    depth->target = targets[z];
                    colour->format = colours[(i + c) % ARRAY_SIZE(colours)];
                    if (targets[c] == PIPE_TEXTURE_1D)
                        extent[1] = 1;
                    if (targets[z] == PIPE_TEXTURE_1D)
                        extent[3] = 1;
                    const bool heights = extent[1] != extent[3];
                    const enum poulsback_mixed_framebuffer want =
                        arms[i].mixed == POULSBACK_MIXED_AXES ? POULSBACK_MIXED_AXES
                        : heights                             ? POULSBACK_MIXED_HEIGHT
                                                              : POULSBACK_MIXED_NONE;
                    attachment_pair(screen, colour, depth, planes[f], extent, want);
                    pairs++;
                }
    assert(pairs == 3 * 3 * 3 * ARRAY_SIZE(arms));
    /* Not mixed: a multisampled attachment, a volume stride image (no render form; the binder
     * refuses it at differing extents), no colour or no depth. */
    struct pipe_framebuffer_state fb = {0}, input = {.nr_cbufs = 1, .width = 87, .height = 61};
    colour->target = depth->target = PIPE_TEXTURE_2D;
    colour->format = PIPE_FORMAT_B8G8R8A8_UNORM;
    colour->width0 = colour->height0 = 128;
    depth->width0 = 87, depth->height0 = 61;
    depth->format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    input.cbufs[0] = (struct pipe_surface){.texture = colour, .format = colour->format};
    input.zsbuf = (struct pipe_surface){.texture = depth, .format = depth->format};
    assert(poulsback_surface_mixed(&input) == POULSBACK_MIXED_AXES);
    for (unsigned k = 0; k < 4; k++) {
        struct pipe_framebuffer_state other = input;
        if (k == 0)
            depth->nr_samples = 4;
        else if (k == 1)
            colour->target = PIPE_TEXTURE_3D;
        else if (k == 2)
            other.nr_cbufs = 0, other.cbufs[0] = (struct pipe_surface){0};
        else
            other.zsbuf = (struct pipe_surface){0};
        assert(poulsback_surface_mixed(&other) == POULSBACK_MIXED_NONE);
        if (k == 1) {
            assert(poulsback_surface_framebuffer_set(screen, &fb, &other) == -EOPNOTSUPP);
            assert(!fb.nr_cbufs && colour->reference.count == 1 && depth->reference.count == 1);
        }
        depth->nr_samples = 0;
        colour->target = PIPE_TEXTURE_2D;
    }
    /* A surface that declares a sample count of its own: refused, also a count of one. */
    for (unsigned samples = 1; samples <= 4; samples += 3) {
        input.zsbuf.nr_samples = samples;
        assert(poulsback_surface_framebuffer_set(screen, &fb, &input) == -EOPNOTSUPP);
        assert(!fb.nr_cbufs && colour->reference.count == 1 && depth->reference.count == 1);
    }
    input.zsbuf.nr_samples = 0;
    assert(!poulsback_surface_framebuffer_set(screen, &fb, &input) && fb.zsbuf.texture == depth);
    util_unreference_framebuffer_state(&fb);
    /* A depth level: the binder refuses it (the context binds a staged level-0 image of a mip
     * level instead, poulsback_context_state's framebuffer). */
    input.zsbuf.level = 1;
    depth->width0 = 174, depth->height0 = 122;
    assert(poulsback_surface_mixed(&input) == POULSBACK_MIXED_AXES);
    assert(poulsback_surface_framebuffer_set(screen, &fb, &input) == -EOPNOTSUPP);
    assert(!fb.nr_cbufs && colour->reference.count == 1 && depth->reference.count == 1);
    pipe_resource_reference(&colour, NULL);
    pipe_resource_reference(&depth, NULL);
    puts("PASS mixed attachments: every flat colour and depth target and plane, the intersection "
         "as the area, larger framebuffers, volumes and samples refused; no GPU execution");
}
static void destroy_view(struct pipe_context *p, struct pipe_sampler_view *v)
{
    assert(!poulsback_sampler_view_destroy(p, v));
    view_destroys++;
}
/* The description a draw leases for the state bound at fragment unit 0 (poulsback_sampler_binding
 * needs a view beside it): a view of R bound for the lease alone, dropped with its last reference
 * in the bank. */
static int leased_state(struct poulsback_sampler_bank *bank, struct pipe_resource *r,
                        struct pipe_sampler_state *out)
{
    static const struct pipe_sampler_view templ = {.target = PIPE_TEXTURE_2D,
                                                   .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                                   .swizzle_r = PIPE_SWIZZLE_X,
                                                   .swizzle_g = PIPE_SWIZZLE_Y,
                                                   .swizzle_b = PIPE_SWIZZLE_Z,
                                                   .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_view *view = NULL;
    struct poulsback_sampler_binding lease;
    int ret = poulsback_sampler_view_create(bank, r, &templ, &view);
    if (ret)
        return ret;
    ret = poulsback_sampler_views_bind(bank, MESA_SHADER_FRAGMENT, 0, 1, 0, &view);
    pipe_sampler_view_reference(&view, NULL);
    if (!ret && !(ret = poulsback_sampler_binding(bank, MESA_SHADER_FRAGMENT, 0, &lease))) {
        *out = lease.sampler;
        pipe_resource_reference(&lease.resource, NULL);
    }
    assert(!poulsback_sampler_views_bind(bank, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    return ret;
}
static void lifetime(struct pipe_screen *screen)
{
    enum { LIMIT = 4096, CHURN = LIMIT * 2 + 1 };
    struct pipe_context a = {.screen = screen, .sampler_view_destroy = destroy_view},
                        b = {.screen = screen, .sampler_view_destroy = destroy_view};
    struct poulsback_sampler_bank *ba = NULL, *bb = NULL;
    struct pipe_resource *r = image(screen, 2);
    struct pipe_sampler_state descriptor = {.min_mip_filter = PIPE_TEX_MIPFILTER_NONE}, snapshot;
    struct pipe_sampler_view templ = {.target = PIPE_TEXTURE_2D,
                                      .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                      .swizzle_r = PIPE_SWIZZLE_X,
                                      .swizzle_g = PIPE_SWIZZLE_Y,
                                      .swizzle_b = PIPE_SWIZZLE_Z,
                                      .swizzle_a = PIPE_SWIZZLE_W};
    void *states[LIMIT], *extra = NULL;
    struct pipe_sampler_view *views[LIMIT], *overflow = NULL;
    assert(!poulsback_sampler_bank_create(&a, &ba) && !poulsback_sampler_bank_create(&b, &bb));
    for (unsigned i = 0; i < LIMIT; i++) {
        states[i] = NULL;
        assert(!poulsback_sampler_state_create(ba, &descriptor, &states[i]));
    }
    /* no object budget: one more is created (a refusal stopped the context) */
    assert(!poulsback_sampler_state_create(ba, &descriptor, &extra) && extra);
    assert(!poulsback_sampler_state_delete(ba, extra));
    assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, states));
    assert(!poulsback_sampler_state_delete(ba, states[0]));
    assert(!leased_state(ba, r, &snapshot));
    assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    states[0] = NULL;
    assert(!poulsback_sampler_state_create(ba, &descriptor, &states[0]));
    for (unsigned i = 0; i < LIMIT; i++)
        assert(!poulsback_sampler_state_delete(ba, states[i]));
    for (unsigned i = 0; i < LIMIT; i++) {
        views[i] = NULL;
        assert(!poulsback_sampler_view_create(ba, r, &templ, &views[i]));
    }
    assert(r->reference.count == LIMIT + 1);
    assert(!poulsback_sampler_view_create(ba, r, &templ, &overflow) && overflow);
    pipe_sampler_view_reference(&overflow, NULL);
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, 0, views));
    pipe_sampler_view_reference(&views[0], NULL);
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    assert(!poulsback_sampler_view_create(ba, r, &templ, &views[0]));
    for (unsigned i = 0; i < LIMIT; i++)
        pipe_sampler_view_reference(&views[i], NULL);
    assert(r->reference.count == 1);
    /* Each iteration keeps ownership bounds; the total creation count passes
     * the live count above for both kinds independently. */
    for (unsigned i = 0; i < CHURN; i++) {
        void *state = NULL, *bindings[2];
        struct pipe_sampler_view *view = NULL, *bound[2];
        struct poulsback_sampler_binding lease;
        assert(!poulsback_sampler_state_create(ba, &descriptor, &state));
        assert(!poulsback_sampler_view_create(ba, r, &templ, &view));
        bindings[0] = bindings[1] = state;
        bound[0] = bound[1] = view;
        assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, bindings));
        assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, 0, bound));
        assert(!poulsback_sampler_state_delete(ba, state));
        pipe_sampler_view_reference(&view, NULL);
        assert(!poulsback_sampler_binding(ba, MESA_SHADER_FRAGMENT, 0, &lease) &&
               bound[0]->reference.count == 2);
        pipe_resource_reference(&lease.resource, NULL);
        assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, NULL));
        assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 0, 2, NULL));
        assert(r->reference.count == 1);
    }
    struct pipe_sampler_view *own = NULL, *other = NULL;
    assert(!poulsback_sampler_view_create(ba, r, &templ, &own));
    assert(!poulsback_sampler_view_create(bb, r, &templ, &other));
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, 0, &own));
    struct pipe_sampler_view *mixed[2] = {own, other};
    assert(poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, 0, mixed) == -EINVAL);
    assert(own->reference.count == 2 && other->reference.count == 1 && r->reference.count == 3);
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    pipe_sampler_view_reference(&own, NULL);
    assert(pipe_reference_described_nonatomic(
        &other->reference, NULL, (debug_reference_descriptor)debug_describe_sampler_view));
    assert(!poulsback_sampler_view_destroy(&a, other)); /* final drop belongs to bb */
    other = NULL;
    assert(r->reference.count == 1);
    assert(!poulsback_sampler_bank_close(ba) && !poulsback_sampler_bank_destroy(ba));
    assert(!poulsback_sampler_bank_close(bb) && !poulsback_sampler_bank_destroy(bb));
    pipe_resource_reference(&r, NULL);
    printf(
        "PASS sampler/view %u live and more, no budget; final bound/external release, %u churn cycles, transactional foreign view; no GPU sampling\n",
        (unsigned)LIMIT, (unsigned)CHURN);
}

static void twin_ownership(struct pipe_screen *screen)
{
    struct pipe_context a = {.screen = screen, .sampler_view_destroy = destroy_view},
                        b = {.screen = screen, .sampler_view_destroy = destroy_view};
    struct poulsback_sampler_bank *ba = NULL, *bb = NULL;
    struct pipe_resource *r = image(screen, 2);
    struct pipe_sampler_view description = {.target = PIPE_TEXTURE_2D,
                                            .format = PIPE_FORMAT_B8G8R8A8_SRGB,
                                            .swizzle_r = PIPE_SWIZZLE_Z,
                                            .swizzle_g = PIPE_SWIZZLE_X,
                                            .swizzle_b = PIPE_SWIZZLE_Y,
                                            .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_view *v = NULL;
    const struct pipe_sampler_state sampler = {.min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
    void *state = NULL;
    assert(!poulsback_sampler_bank_create(&a, &ba) && !poulsback_sampler_bank_create(&b, &bb));
    assert(!poulsback_sampler_state_create(ba, &sampler, &state));
    assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, &state));
    assert(!poulsback_sampler_view_create(ba, r, &description, &v));
    assert(poulsback_sampler_views_bind(bb, MESA_SHADER_FRAGMENT, 0, 1, 0, &v) == -EINVAL);
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, 0, &v));
    description.format = PIPE_FORMAT_R32G32B32A32_FLOAT;
    v->format = PIPE_FORMAT_DXT5_RGBA; /* The retained descriptor remains immutable. */
    struct poulsback_sampler_binding lease;
    assert(!poulsback_sampler_binding(ba, MESA_SHADER_FRAGMENT, 0, &lease) && lease.resource == r &&
           lease.format == PIPE_FORMAT_B8G8R8A8_SRGB && lease.swizzle[0] == PIPE_SWIZZLE_Z &&
           r->format == PIPE_FORMAT_B8G8R8A8_UNORM && r->reference.count == 3);
    pipe_resource_reference(&lease.resource, NULL);
    struct pipe_framebuffer_state fb = {0}, before = fb,
                                  input = {.width = 32, .height = 32, .nr_cbufs = 1};
    input.cbufs[0] = (struct pipe_surface){.texture = r, .format = PIPE_FORMAT_B8G8R8A8_SRGB};
    assert(poulsback_surface_framebuffer_set(screen, &fb, &input) == -EOPNOTSUPP &&
           !memcmp(&fb, &before, sizeof(fb)) && r->reference.count == 2);
    pipe_sampler_view_reference(&v, NULL);
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    assert(r->reference.count == 1);
    assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, NULL));
    assert(!poulsback_sampler_state_delete(ba, state));
    assert(!poulsback_sampler_bank_close(ba) && !poulsback_sampler_bank_destroy(ba));
    assert(!poulsback_sampler_bank_close(bb) && !poulsback_sampler_bank_destroy(bb));
    pipe_resource_reference(&r, NULL);
}

/* GL_FRONT_AND_BACK: two targets of one form fan out, one at a time; anything
 * else keeps the single-target path (the predicate is false for it). */
static void fanout(struct pipe_screen *screen)
{
    struct pipe_resource *front = image(screen, 0), *back = image(screen, 2);
    struct pipe_framebuffer_state fb = {0}, one, input = {.width = 32, .height = 32, .nr_cbufs = 2};
    uint32_t colors;
    input.cbufs[0] = (struct pipe_surface){.texture = front, .format = front->format};
    input.cbufs[1] = (struct pipe_surface){.texture = back, .format = back->format};
    assert(poulsback_surface_fanout(&input));
    assert(poulsback_surface_framebuffer_set(screen, &fb, &input) == -EOPNOTSUPP && !fb.nr_cbufs);
    poulsback_surface_fanout_target(&input, 1, &one);
    assert(one.nr_cbufs == 1 && one.cbufs[0].texture == back && !one.cbufs[1].texture &&
           one.width == 32 && one.height == 32);
    assert(!poulsback_surface_framebuffer_set(screen, &fb, &one) && fb.cbufs[0].texture == back &&
           back->reference.count == 2 && front->reference.count == 1);
    poulsback_surface_fanout_target(&input, 0, &one);
    assert(!poulsback_surface_framebuffer_set(screen, &fb, &one) && fb.cbufs[0].texture == front &&
           back->reference.count == 1 && front->reference.count == 2);
    /* one target, none, or two of another form: no fan-out */
    input.nr_cbufs = 1;
    input.cbufs[1] = (struct pipe_surface){0};
    assert(!poulsback_surface_fanout(&input));
    input.nr_cbufs = 0;
    input.cbufs[0] = (struct pipe_surface){0};
    assert(!poulsback_surface_fanout(&input));
    input.nr_cbufs = 2;
    input.cbufs[0] = (struct pipe_surface){.texture = front, .format = front->format};
    input.cbufs[1] = input.cbufs[0];
    assert(!poulsback_surface_fanout(&input)); /* one texture twice */
    input.cbufs[1] = (struct pipe_surface){.format = back->format};
    assert(!poulsback_surface_fanout(&input)); /* GL_NONE in the second slot */
    input.cbufs[1].texture = back;
    input.cbufs[1].format = PIPE_FORMAT_R8G8B8A8_UNORM;
    assert(!poulsback_surface_fanout(&input));
    input.cbufs[1].format = back->format;
    input.cbufs[1].level = 1;
    assert(!poulsback_surface_fanout(&input));
    input.cbufs[1].level = 0;
    back->width0 = 33;
    assert(!poulsback_surface_fanout(&input));
    back->width0 = 32;
    assert(poulsback_surface_fanout(&input));
    /* a clear's shares: colour bit and channels per target, depth and stencil with the first */
    const unsigned all = PIPE_CLEAR_COLOR0 | PIPE_CLEAR_COLOR1 | PIPE_CLEAR_DEPTHSTENCIL;
    assert(poulsback_surface_fanout_clear(all, 0x3fu, 0, &colors) ==
               (PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL) &&
           colors == 0xf);
    assert(poulsback_surface_fanout_clear(all, 0x3fu, 1, &colors) == PIPE_CLEAR_COLOR0 &&
           colors == 0xf); /* glColorMask leaves buffer 0's bits only */
    assert(poulsback_surface_fanout_clear(all, 0x5u, 1, &colors) == PIPE_CLEAR_COLOR0 &&
           colors == 0x5);
    assert(poulsback_surface_fanout_clear(PIPE_CLEAR_COLOR0, 0xffu, 1, &colors) == 0);
    assert(poulsback_surface_fanout_clear(PIPE_CLEAR_DEPTH, 0, 1, &colors) == 0);
    util_unreference_framebuffer_state(&fb);
    pipe_resource_reference(&front, NULL);
    pipe_resource_reference(&back, NULL);
}

int main(void)
{
    struct pipe_screen screen = {.resource_destroy = destroy_resource}, foreign_screen = {0};
    struct pipe_context a = {.screen = &screen, .sampler_view_destroy = destroy_view},
                        b = {.screen = &screen, .sampler_view_destroy = destroy_view},
                        foreign = {.screen = &foreign_screen, .sampler_view_destroy = destroy_view};
    struct poulsback_sampler_bank *ba = NULL, *bb = NULL, *bf = NULL;
    struct pipe_resource *r = image(&screen, 0), *borrowed = r;
    struct pipe_framebuffer_state fb = {0}, input = {.width = 32, .height = 32, .nr_cbufs = 1},
                                  before;
    input.cbufs[0] = (struct pipe_surface){.texture = r, .format = r->format};
    assert(!poulsback_surface_framebuffer_set(&screen, &fb, &input) && r->reference.count == 2);
    pipe_resource_reference(&r, NULL);
    assert(borrowed->reference.count == 1);
    assert(!poulsback_surface_framebuffer_set(&screen, &fb, &fb) && borrowed->reference.count == 1);
    before = fb;
    input = fb;
    input.cbufs[0].level = 1;
    assert(poulsback_surface_framebuffer_set(&screen, &fb, &input) == -EOPNOTSUPP &&
           !memcmp(&fb, &before, sizeof(fb)) && borrowed->reference.count == 1);
    input = fb;
    input.width = 33;
    assert(poulsback_surface_framebuffer_set(&screen, &fb, &input) == -EINVAL &&
           !memcmp(&fb, &before, sizeof(fb)));
    input = (struct pipe_framebuffer_state){0};
    assert(!poulsback_surface_framebuffer_set(&screen, &fb, &input) && destroyed == 1 &&
           !fb.cbufs[0].texture);

    assert(!poulsback_sampler_bank_create(&a, &ba) && !poulsback_sampler_bank_create(&b, &bb) &&
           !poulsback_sampler_bank_create(&foreign, &bf));
    r = image(&screen, 1);
    struct pipe_sampler_state state = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                       .wrap_t = PIPE_TEX_WRAP_REPEAT,
                                       .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                       .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                                       .min_mip_filter = PIPE_TEX_MIPFILTER_NONE,
                                       .min_lod = 0,
                                       .max_lod = 4,
                                       .lod_bias = .5f},
                              snapshot;
    void *sa = NULL, *sb = NULL, *bad = NULL;
    assert(!poulsback_sampler_state_create(ba, &state, &sa) &&
           !poulsback_sampler_state_create(bb, &state, &sb));
    state.lod_bias = 2;
    /* legal GL LOD input: MAX_LOD below MIN_LOD, infinities */
    state.min_lod = 2, state.max_lod = 1;
    assert(!poulsback_sampler_state_create(ba, &state, &bad) && bad);
    assert(!poulsback_sampler_state_delete(ba, bad));
    bad = NULL;
    state.min_lod = 0, state.max_lod = INFINITY, state.lod_bias = -INFINITY;
    assert(!poulsback_sampler_state_create(ba, &state, &bad) && bad);
    assert(!poulsback_sampler_state_delete(ba, bad));
    bad = NULL;
    state.max_lod = 4, state.lod_bias = 2;
    state.pad = 1;
    assert(poulsback_sampler_state_create(ba, &state, &bad) == -EINVAL && !bad);
    state.pad = 0;
    state.min_mip_filter = PIPE_TEX_MIPFILTER_NONE + 1;
    assert(poulsback_sampler_state_create(ba, &state, &bad) == -EINVAL && !bad);
    state.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
    state.reduction_mode = PIPE_TEX_REDUCTION_MAX + 1;
    assert(poulsback_sampler_state_create(ba, &state, &bad) == -EINVAL && !bad);
    state.reduction_mode = PIPE_TEX_REDUCTION_WEIGHTED_AVERAGE;
    const uint32_t binds_before = poulsback_sampler_bank_binds(ba);
    assert(poulsback_sampler_states_bind(ba, (mesa_shader_stage)-1, 0, 1, &sa) == -EINVAL);
    assert(poulsback_sampler_states_bind(ba, MESA_SHADER_STAGES, 0, 1, &sa) == -EINVAL);
    assert(poulsback_sampler_states_bind(ba, MESA_SHADER_COMPUTE, 0, 1, &sa) == -EINVAL);
    assert(poulsback_sampler_bank_binds(ba) == binds_before);
    void *pair[2] = {sa, sa};
    assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, pair));
    /* st re-sends unchanged units: the same handles leave the bank and its bind count alone, so
     * the fragment unit cache keeps its words; another handle or count counts again */
    {
        const uint32_t binds = poulsback_sampler_bank_binds(ba);
        assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, pair) &&
               !poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 1, 1, pair) &&
               poulsback_sampler_bank_binds(ba) == binds);
        assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 2, 1, pair) &&
               poulsback_sampler_bank_binds(ba) == binds + 1u);
        assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 2, 1, NULL) &&
               poulsback_sampler_bank_binds(ba) == binds + 2u);
    }
    /* a draw leases the description taken at creation (.5), not the caller's `state` since (2) */
    assert(!leased_state(ba, r, &snapshot) && snapshot.lod_bias == .5f);
    pair[1] = sb;
    assert(poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, pair) == -EINVAL);
    assert(!poulsback_sampler_state_delete(ba, sa) && !leased_state(ba, r, &snapshot) &&
           snapshot.lod_bias == .5f);
    assert(poulsback_sampler_state_delete(ba, sa) == -EINVAL);
    assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, NULL));
    assert(poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, PIPE_MAX_SAMPLERS, 1, NULL) ==
           -EINVAL);
    assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_COMPUTE, 0, 0, NULL));

    struct pipe_sampler_view templ = {.target = PIPE_TEXTURE_2D,
                                      .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                      .swizzle_r = PIPE_SWIZZLE_X,
                                      .swizzle_g = PIPE_SWIZZLE_Y,
                                      .swizzle_b = PIPE_SWIZZLE_Z,
                                      .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_view *v = NULL, *alien = NULL;
    assert(!poulsback_sampler_view_create(ba, r, &templ, &v) && r->reference.count == 2);
    assert(poulsback_sampler_view_create(bf, r, &templ, &alien) == -EINVAL && !alien);
    assert(poulsback_sampler_views_bind(bb, MESA_SHADER_FRAGMENT, 0, 1, 0, &v) == -EINVAL);
    const int refs_before = v->reference.count;
    assert(poulsback_sampler_views_bind(ba, (mesa_shader_stage)-1, 0, 1, 0, &v) == -EINVAL);
    assert(poulsback_sampler_views_bind(ba, MESA_SHADER_STAGES, 0, 1, 0, &v) == -EINVAL);
    assert(poulsback_sampler_views_bind(ba, MESA_SHADER_COMPUTE, 0, 1, 0, &v) == -EINVAL);
    assert(v->reference.count == refs_before && r->reference.count == 2);
    assert(poulsback_sampler_view_destroy(&foreign, v) == -EINVAL);
    assert(poulsback_sampler_view_destroy(&a, v) == -EINVAL && v->reference.count == refs_before);
    struct pipe_sampler_view *views[2] = {v, v};
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, 0, views) &&
           v->reference.count == 3);
    /* the same views with the trailing slots already empty: no reference moves, no bind counts;
     * a trailing slot that still holds a view, or another view, does count */
    {
        const uint32_t binds = poulsback_sampler_bank_binds(ba);
        assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, 0, views) &&
               !poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, 2, views) &&
               !poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 1, 1, 0, views) &&
               v->reference.count == 3 && poulsback_sampler_bank_binds(ba) == binds);
        assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, 1, views) &&
               v->reference.count == 2 && poulsback_sampler_bank_binds(ba) == binds + 1u);
        assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 2, 0, views) &&
               v->reference.count == 3 && poulsback_sampler_bank_binds(ba) == binds + 2u);
    }
    /* A backend draw's lease of unit 0: none without a state, then the
     * state's description and the view's, its resource referenced. */
    {
        struct poulsback_sampler_binding lease;
        void *s0 = NULL;
        assert(poulsback_sampler_binding(ba, MESA_SHADER_FRAGMENT, 0, &lease) == -ENOENT);
        state.min_lod = 0;
        assert(!poulsback_sampler_state_create(ba, &state, &s0) &&
               !poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, &s0));
        assert(!poulsback_sampler_binding(ba, MESA_SHADER_FRAGMENT, 0, &lease) &&
               lease.resource == r && r->reference.count == 3 && lease.target == PIPE_TEXTURE_2D &&
               lease.format == PIPE_FORMAT_B8G8R8A8_UNORM && lease.swizzle[3] == PIPE_SWIZZLE_W &&
               lease.sampler.mag_img_filter == PIPE_TEX_FILTER_LINEAR);
        pipe_resource_reference(&lease.resource, NULL);
        /* the vertex stage's units are its own: a state and a view bound at its unit 3 lease
         * there, not at the fragment's, and no other stage leases */
        assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_VERTEX, 3, 1, &s0) &&
               !poulsback_sampler_views_bind(ba, MESA_SHADER_VERTEX, 3, 1, 0, &v));
        assert(!poulsback_sampler_binding(ba, MESA_SHADER_VERTEX, 3, &lease) &&
               lease.resource == r && lease.texture_slot == 3 && lease.sampler_slot == 3 &&
               lease.sampler.mag_img_filter == PIPE_TEX_FILTER_LINEAR);
        pipe_resource_reference(&lease.resource, NULL);
        assert(poulsback_sampler_binding(ba, MESA_SHADER_VERTEX, 0, &lease) == -ENOENT &&
               poulsback_sampler_binding(ba, MESA_SHADER_FRAGMENT, 3, &lease) == -ENOENT &&
               poulsback_sampler_binding(ba, MESA_SHADER_GEOMETRY, 3, &lease) == -EINVAL);
        assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_VERTEX, 3, 0, 1, NULL) &&
               !poulsback_sampler_states_bind(ba, MESA_SHADER_VERTEX, 3, 1, NULL));
        assert(poulsback_sampler_binding(ba, MESA_SHADER_FRAGMENT, PIPE_MAX_SAMPLERS, &lease) ==
               -EINVAL);
        assert(!poulsback_sampler_states_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, NULL) &&
               !poulsback_sampler_state_delete(ba, s0));
    }
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, 1, views) &&
           v->reference.count == 2);
    assert(poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, PIPE_MAX_SHADER_SAMPLER_VIEWS, 0,
                                        1, NULL) == -EINVAL);
    struct pipe_sampler_view *held = v;
    pipe_sampler_view_reference(&v, NULL);
    assert(held->reference.count == 1);
    /* Incoming is borrowed from the old slot's sole reference. */
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, 0, &held) &&
           held->reference.count == 1);
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 0, 1, NULL));
    assert(r->reference.count == 1);

    /* a rectangle view takes a rectangle texture alone (st's rectangle
     * textures are 2D ones of one level); one of a 2D texture is made
     * formless, its draws skipped */
    {
        struct pipe_sampler_view rect = templ, *rv = NULL;
        rect.target = PIPE_TEXTURE_RECT;
        assert(!poulsback_sampler_view_create(bb, r, &rect, &rv) && rv);
        assert(pipe_reference_described_nonatomic(
            &rv->reference, NULL, (debug_reference_descriptor)debug_describe_sampler_view));
        assert(!poulsback_sampler_view_destroy(&a, rv) && r->reference.count == 1);
        rv = NULL;
        r->target = PIPE_TEXTURE_RECT;
        assert(!poulsback_sampler_view_create(bb, r, &rect, &rv) && rv);
        assert(pipe_reference_described_nonatomic(
            &rv->reference, NULL, (debug_reference_descriptor)debug_describe_sampler_view));
        assert(!poulsback_sampler_view_destroy(&a, rv) && r->reference.count == 1);
        r->target = PIPE_TEXTURE_2D;
    }
    assert(!poulsback_sampler_view_create(bb, r, &templ, &v));
    assert(pipe_reference_described_nonatomic(
        &v->reference, NULL, (debug_reference_descriptor)debug_describe_sampler_view));
    assert(poulsback_sampler_view_destroy(&foreign, v) == -EINVAL);
    assert(!poulsback_sampler_view_destroy(&a, v) &&
           r->reference.count == 1); /* valid cross-context */
    v = NULL; /* The direct destructor does not own the caller's pointer slot. */

    assert(!poulsback_sampler_view_create(ba, r, &templ, &v));
    assert(!poulsback_sampler_views_bind(ba, MESA_SHADER_FRAGMENT, 0, 1, 0, &v));
    assert(poulsback_sampler_bank_close(ba) == -EBUSY);
    assert(poulsback_sampler_bank_destroy(ba) == -EBUSY);
    pipe_sampler_view_reference(&v, NULL); /* last external ref, bound ref remains */
    assert(!poulsback_sampler_bank_close(ba) && !poulsback_sampler_bank_destroy(ba));
    ba = NULL;
    assert(r->reference.count == 1);
    pipe_resource_reference(&r, NULL);
    assert(destroyed == 2);
    assert(!poulsback_sampler_bank_close(bb) && !poulsback_sampler_bank_destroy(bb));
    assert(!poulsback_sampler_bank_close(bf) && !poulsback_sampler_bank_destroy(bf));
    assert(view_destroys == 0); /* final external refs here were bound; bank owns final drops */
    lifetime(&screen);
    assert(destroyed == 3 && !images[0] && !images[1] && !images[2]);
    attachment_extents(&screen);
    assert(destroyed == 5 && !images[0] && !images[1] && !images[2]);
    twin_ownership(&screen);
    assert(destroyed == 6 && !images[0] && !images[1] && !images[2]);
    fanout(&screen);
    assert(destroyed == 8 && !images[0] && !images[1] && !images[2]);
    puts(
        "PASS actual Mesa26 inline surfaces/samplers/views; transactional refs, foreign handles by owner tag, terminal close, front-and-back fan-out; no GPU sampling");
    return 0;
}

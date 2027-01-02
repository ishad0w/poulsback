// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The textures a draw samples (docs/hardware/3d.md#texture-memory,
 * docs/internals/mesa/resources.md) and the open frame's holds on their images. A 2D colour texture
 * of one level is a stride surface (rows of 32 texels), but for a square that the chip has drawn into
 * (poulsback_resource_target); a mipmapped 2D, cube or 3D one is in EMGD's layouts
 * (poulsback_texture.h), twiddled when its sides are powers of two, which the hardware wraps and
 * filters across levels. */

#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_texture.h"
#include "sgx_frame_core.h"
#include "util/format/u_format.h"
#include "util/u_atomic.h"
#include <errno.h>
#include <math.h>
#include <string.h>

/* The channels a read returns, by format; st's depth mode is the view's swizzle. */
static void format_channels(enum pipe_format format, uint8_t out[4])
{
    static const struct {
        enum pipe_format format;
        uint8_t channels[4];
    } table[] = {
#define C(f, r, g, b, a)                                                                           \
    {                                                                                              \
        PIPE_FORMAT_##f,                                                                           \
        {                                                                                          \
            SGX535_FS_SWIZZLE_##r, SGX535_FS_SWIZZLE_##g, SGX535_FS_SWIZZLE_##b,                   \
                SGX535_FS_SWIZZLE_##a                                                              \
        }                                                                                          \
    }
        C(B8G8R8X8_UNORM, R, G, B, ONE),
        C(L8_UNORM, R, R, R, ONE),
        C(A8_UNORM, ZERO, ZERO, ZERO, R),
        C(I8_UNORM, R, R, R, R),
        C(L8A8_UNORM, R, R, R, G),
        C(Z24X8_UNORM, R, ZERO, ZERO, ONE),
        C(Z24_UNORM_S8_UINT, R, ZERO, ZERO, ONE),
#undef C
    };
    static const uint8_t rgba[4] = {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_B,
                                    SGX535_FS_SWIZZLE_A};
    /* an imported chroma plane's (r, g, 0, 1) */
    static const uint8_t rg[4] = {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_ZERO,
                                  SGX535_FS_SWIZZLE_ONE};
    format = util_format_linear(format); /* an sRGB format's are its UNORM twin's */
    if (format == PIPE_FORMAT_DXT1_RGB || format == PIPE_FORMAT_B5G5R5X1_UNORM)
        format = PIPE_FORMAT_B8G8R8X8_UNORM; /* RGBX8's: alpha one */
    else if (format == PIPE_FORMAT_Z16_UNORM || format == PIPE_FORMAT_R8_UNORM)
        format = PIPE_FORMAT_Z24X8_UNORM; /* a view of the same planes; R8's (r, 0, 0, 1) too */
    memcpy(out, format == PIPE_FORMAT_R8G8_UNORM ? rg : rgba, 4);
    for (unsigned i = 0; i < ARRAY_SIZE(table); i++)
        if (table[i].format == format)
            memcpy(out, table[i].channels, 4);
}
static uint8_t swizzle(unsigned s, const uint8_t channels[4])
{
    switch (s) {
    case PIPE_SWIZZLE_X:
    case PIPE_SWIZZLE_Y:
    case PIPE_SWIZZLE_Z:
    case PIPE_SWIZZLE_W:
        return channels[s - PIPE_SWIZZLE_X];
    case PIPE_SWIZZLE_0:
        return SGX535_FS_SWIZZLE_ZERO;
    default:
        return SGX535_FS_SWIZZLE_ONE;
    }
}

/* An axis' wrap: the unit's into WORDS, USE's into FORM; false without a form. Under nearest
 * filters GL_CLAMP is CLAMP_TO_EDGE; a border read clamps and USE takes the border colour outside
 * [0, 1], per tap when bilinear. */
static bool wrap(unsigned mode, bool nearest, bool bilinear, uint8_t *words, uint8_t *form)
{
    *words = SGX535_WRAP_CLAMP_TO_EDGE;
    *form = SGX535_FS_WRAP_HW;
    switch (mode) {
    case PIPE_TEX_WRAP_CLAMP_TO_EDGE:
        return true;
    case PIPE_TEX_WRAP_CLAMP:
        if (nearest)
            return true;
        *form = SGX535_FS_WRAP_CLAMP;
        return bilinear;
    case PIPE_TEX_WRAP_REPEAT:
        *form = SGX535_FS_WRAP_REPEAT;
        return nearest || bilinear;
    case PIPE_TEX_WRAP_MIRROR_REPEAT:
        *form = SGX535_FS_WRAP_MIRRORED;
        return nearest || bilinear;
    case PIPE_TEX_WRAP_CLAMP_TO_BORDER:
        *form = SGX535_FS_WRAP_BORDER;
        return nearest || bilinear;
    default:
        return false;
    }
}

/* USE filters over nearest hardware reads: where USE wraps, or (FORCE) the unit does not filter the
 * texture. */
static void bilinear_form(struct sgx535_texture_sampler *sampler,
                          struct poulsback_fragment_texture *t, bool force)
{
    if (!force && !t->form.wrap[0] && !t->form.wrap[1] && !t->form.wrap[2])
        return;
    t->form.linear = 1;
    sampler->min_filter = sampler->mag_filter = SGX535_FILTER_NEAREST;
}

/* COUNT: neither is in the lists. */
static uint32_t held_at(uint32_t count, struct poulsback_ws_image *const *images,
                        struct poulsback_ws_depth *const *depths,
                        const struct poulsback_ws_image *image,
                        const struct poulsback_ws_depth *depth)
{
    uint32_t i = 0;
    while (i < count && (images[i] != image || depths[i] != depth))
        i++;
    return i;
}

/* The place in frame_texture_at of an image or a depth, whichever is not NULL. */
static uint32_t hold_slot(const struct poulsback_ws_image *image,
                          const struct poulsback_ws_depth *depth)
{
    const uintptr_t object = image ? (uintptr_t)image : (uintptr_t)depth;
    return (uint32_t)(object >> 4u ^ object >> 12u) % POULSBACK_CONTEXT_FRAME_HOLDS;
}

/* Where the open frame holds an image or a depth; frame_texture_count: nowhere. */
static uint32_t frame_held_at(const struct poulsback_context *c,
                              const struct poulsback_ws_image *image,
                              const struct poulsback_ws_depth *depth)
{
    const uint32_t hint = c->frame_texture_at[hold_slot(image, depth)];
    if (hint < c->frame_texture_count && c->frame_image[hint] == image &&
        c->frame_depth[hint] == depth)
        return hint;
    return held_at(c->frame_texture_count, c->frame_image, c->frame_depth, image, depth);
}

/* On success CAP owns the native reference. A duplicate's is dropped, never as the last: the
 * captured resource keeps the object alive. False: it stays the caller's. */
static bool capture_hold(struct poulsback_texture_capture *cap, struct pipe_resource *r,
                         struct poulsback_ws_image *image, struct poulsback_ws_depth *depth,
                         bool shadow, uint64_t shadow_gen)
{
    if (held_at(cap->count, cap->image, cap->depth, image, depth) < cap->count) {
        if (image)
            poulsback_ws_image_unref(image);
        else
            poulsback_ws_depth_unref(depth);
        return true;
    }
    if (cap->count == POULSBACK_OPERATION_TEXTURES)
        return false;
    cap->image[cap->count] = image;
    cap->depth[cap->count] = depth;
    cap->shadow[cap->count] = shadow;
    cap->shadow_gen[cap->count] = shadow_gen;
    cap->resource[cap->count] = NULL;
    pipe_resource_reference(&cap->resource[cap->count++], r);
    return true;
}

/* A unit holds one image or depth, so an operation never meets this bound of the arrays. */
_Static_assert(POULSBACK_FRAME_FRAGMENT_TEXTURES + SGX535_VERTEX_SAMPLERS + 2u <=
                   POULSBACK_OPERATION_TEXTURES,
               "an operation's advertised units and target loads fit its capture");

static uint32_t holds_needed(const struct poulsback_context *c,
                             const struct poulsback_texture_capture *cap)
{
    uint32_t needed = c->frame_texture_count;
    for (uint32_t i = 0; i < cap->count; i++)
        needed += frame_held_at(c, cap->image[i], cap->depth[i]) == c->frame_texture_count;
    return needed;
}

/* A texture deleted while the open frame samples it stays charged to the kernel's BO budget until
 * the frame's job completes. Past this many bytes a new texture ends the frame first, which leaves
 * room for creations. */
#define FRAME_DELETED_BYTES (UINT64_C(32) << 20)
static uint64_t deleted_bytes(const struct poulsback_context *c)
{
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < c->frame_texture_count; i++) {
        /* Charge the whole BO conservatively: even a single view can keep it alive. */
        if (c->frame_image[i] && p_atomic_read(&c->frame_texture[i]->reference.count) == 1)
            bytes += poulsback_ws_image_retained(c->frame_image[i]);
    }
    return bytes;
}

bool poulsback_context_texture_capture_room(const struct poulsback_context *c,
                                            const struct poulsback_texture_capture *cap)
{
    const uint32_t needed = holds_needed(c, cap);
    if (needed > POULSBACK_CONTEXT_FRAME_TEXTURES) {
        poulsback_metrics_texture_room(false);
        return false;
    }
    /* only a frame with draws ends (poulsback_context_batch_continue) */
    if (needed == c->frame_texture_count || c->mipmap_pass ||
        !poulsback_ws_render_draws(c->render) || deleted_bytes(c) <= FRAME_DELETED_BYTES)
        return true;
    poulsback_metrics_texture_room(true);
    return false;
}

static int capture_drop(struct poulsback_texture_capture *cap, uint32_t i)
{
    int e;
    if (!cap->resource[i])
        return 0;
    e = cap->image[i] ? poulsback_ws_image_unref(cap->image[i])
                      : poulsback_ws_depth_unref(cap->depth[i]);
    if (e)
        return e;
    pipe_resource_reference(&cap->resource[i], NULL);
    cap->image[i] = NULL;
    cap->depth[i] = NULL;
    return 0;
}

int poulsback_context_texture_capture_release(struct poulsback_texture_capture *cap)
{
    while (cap->count) {
        int e = capture_drop(cap, cap->count - 1u);
        if (e)
            return e;
        cap->count--;
    }
    return 0;
}

int poulsback_context_texture_capture_share(struct poulsback_texture_capture *cap,
                                            const struct poulsback_texture_capture *held)
{
    for (uint32_t i = 0; i < held->count; i++) {
        struct poulsback_ws_image *image = held->image[i];
        int e = image ? poulsback_ws_image_ref(image) : -EINVAL;
        if (e)
            return e;
        if (!capture_hold(cap, held->resource[i], image, NULL, held->shadow[i],
                          held->shadow_gen[i])) {
            poulsback_ws_image_unref(image);
            return -ENOSPC;
        }
    }
    return 0;
}

int poulsback_context_texture_capture_adopt(struct poulsback_context *c,
                                            struct poulsback_texture_capture *cap)
{
    /* the slots alone: the deleted bytes, which another thread's release can raise, were
     * checked before the operation was prepared */
    if (holds_needed(c, cap) > POULSBACK_CONTEXT_FRAME_TEXTURES)
        return -ENOSPC;
    /* Duplicates are released before any hold moves to the frame: on failure CAP still owns every
     * remaining reference. */
    for (uint32_t i = 0; i < cap->count; i++) {
        const uint32_t held = frame_held_at(c, cap->image[i], cap->depth[i]);
        if (held < c->frame_texture_count) {
            c->frame_texture_at[hold_slot(cap->image[i], cap->depth[i])] = (uint8_t)held;
            int e = capture_drop(cap, i);
            if (e)
                return e;
        }
    }
    for (uint32_t i = 0; i < cap->count; i++) {
        uint32_t at;
        if (!cap->resource[i])
            continue;
        at = c->frame_texture_count++;
        c->frame_texture[at] = cap->resource[i];
        c->frame_image[at] = cap->image[i];
        c->frame_depth[at] = cap->depth[i];
        c->frame_texture_at[hold_slot(cap->image[i], cap->depth[i])] = (uint8_t)at;
        cap->resource[i] = NULL;
        cap->image[i] = NULL;
        cap->depth[i] = NULL;
    }
    cap->count = 0;
    return 0;
}

static bool srgb_compressed(const struct sgx535_texture_layout *layout)
{
    return layout->hw_format == SGX535_TEXFORMAT_DXT1 ||
           layout->hw_format == SGX535_TEXFORMAT_DXT3 || layout->hw_format == SGX535_TEXFORMAT_DXT5;
}
static enum sgx535_texture_mip_filter srgb_mip(const struct sgx535_texture_sampler *sampler,
                                               const struct sgx535_texture_view *view)
{
    return view->first_level == view->last_level ? SGX535_MIP_NONE : sampler->mip_filter;
}
/* Interpolated in USE: one 2D level. */
static bool srgb_bilinear(const struct sgx535_texture_layout *layout,
                          const struct sgx535_texture_sampler *sampler,
                          const struct sgx535_texture_view *view)
{
    return sampler->min_filter == SGX535_FILTER_LINEAR &&
           sampler->mag_filter == SGX535_FILTER_LINEAR &&
           srgb_mip(sampler, view) == SGX535_MIP_NONE && !view->first_level &&
           layout->target == SGX535_TEXTURE_2D;
}
/* Whether USE reads the view without interpolating encoded values. */
static bool srgb_form(const struct sgx535_texture_layout *layout,
                      const struct sgx535_texture_sampler *sampler,
                      const struct sgx535_texture_view *view,
                      const struct poulsback_fragment_texture *t)
{
    return t->form.linear || srgb_bilinear(layout, sampler, view) ||
           (sampler->min_filter == SGX535_FILTER_NEAREST &&
            sampler->mag_filter == SGX535_FILTER_NEAREST &&
            srgb_mip(sampler, view) != SGX535_MIP_LINEAR);
}

/* Min NEAREST_MIPMAP_NEAREST, mag LINEAR on a POT 2D chain: USE reads both ways and compares rho
 * squared, which assumes level 0 at LOD 0. So a bias and a rebased first level are refused. */
static bool srgb_lod_select(const struct sgx535_texture_layout *layout,
                            const struct sgx535_texture_sampler *sampler,
                            const struct sgx535_texture_view *view,
                            const struct poulsback_fragment_texture *t)
{
    return sampler->min_filter == SGX535_FILTER_NEAREST &&
           sampler->mag_filter == SGX535_FILTER_LINEAR &&
           sampler->mip_filter == SGX535_MIP_NEAREST && view->first_level == 0 &&
           view->last_level > 0 && layout->target == SGX535_TEXTURE_2D &&
           layout->type != SGX535_TEXTYPE_STRIDE && !(layout->width & (layout->width - 1u)) &&
           !(layout->height & (layout->height - 1u)) && sampler->lod_bias == 0.0f &&
           sampler->min_lod <= 0.0f && !t->form.linear && !t->form.wrap[0] && !t->form.wrap[1];
}

static bool npot(const struct pipe_resource *r)
{
    return r && ((r->width0 & (r->width0 - 1u)) || (r->height0 & (r->height0 - 1u)));
}

/* The core that samples R: its record makes the words. */
static const struct sgx_frame_core *core_of(const struct pipe_resource *r)
{
    return sgx_frame_core_of(poulsback_resource_core(r->screen));
}
static const struct poulsback_texture_facts *facts_of(const struct pipe_resource *r)
{
    return poulsback_texture_facts(poulsback_resource_core(r->screen));
}
/* Whether the unit repeats and mirrors a twiddled copy of R at R's size. */
static bool unit_wraps(const struct pipe_resource *r)
{
    return !npot(r) || facts_of(r)->any_size;
}

/* T's levels, each through its own words, as USE picks the level. Blended chains and volumes start
 * at the view's first level and leave its bias and minimum LOD to USE; the nearest chain refuses
 * them. */
static bool stride_levels(const struct sgx_frame_core *core, uint64_t va,
                          const struct sgx535_texture_layout *layout,
                          const struct sgx535_texture_sampler *sampler,
                          const struct sgx535_texture_view *view,
                          struct poulsback_fragment_texture *t)
{
    struct sgx535_texture_sampler level = *sampler;
    const bool volume = t->form.padded_volume == SGX535_FS_VOLUME_MIP,
               relative = t->form.stride_mip_linear || volume || t->vertex_levels;
    level.srgb = 0;
    level.mip_filter = SGX535_MIP_NONE;
    const uint32_t first = relative ? view->first_level : 0;
    if (relative)
        level.lod_bias = 0.0f, level.min_lod = 0.0f;
    for (uint32_t k = first; k <= view->last_level; k++) {
        if (t->form.stride_spatial_linear || t->form.stride_held || t->vertex_levels) {
            const float sizes[] = {(float)MAX2(layout->logical_width >> k, 1u),
                                   (float)MAX2(layout->logical_height >> k, 1u)};
            memcpy(t->level_size[k - first], sizes, sizeof(sizes));
        }
        for (uint32_t p = 0; p < layout->planes; p++) {
            const struct sgx535_texture_view one = {k, k, p};
            if (core->texture_words(layout, &level, &one, (uint32_t)va,
                                    &t->level_words[k - first][p]) != SGX535_TEXTURE_OK)
                return false;
        }
    }
    if (volume)
        t->form.volume_levels = (uint8_t)(view->last_level - first + 1u);
    else
        t->form.stride_levels = (uint8_t)(view->last_level - first + 1u);
    return true;
}
static bool stride_chain(const struct sgx535_texture_layout *layout,
                         const struct sgx535_texture_sampler *sampler,
                         const struct sgx535_texture_view *view)
{
    return layout->type == SGX535_TEXTYPE_STRIDE && layout->target == SGX535_TEXTURE_2D &&
           layout->levels > 1u && !view->first_level && view->last_level > 0 &&
           view->last_level < layout->levels && view->last_level < SGX535_FS_MAX_STRIDE_LEVELS &&
           sampler->min_filter == SGX535_FILTER_NEAREST &&
           sampler->mag_filter == SGX535_FILTER_NEAREST &&
           sampler->mip_filter == SGX535_MIP_NEAREST && sampler->lod_bias == 0.0f &&
           sampler->min_lod <= 0.0f;
}

/* R's storage from OFFSET in LAYOUT under SAMPLER and VIEW into T. CAP holds the image on
 * success. */
static int texture_words_image(struct poulsback_texture_capture *cap, struct pipe_resource *r,
                               uint64_t offset, const struct sgx535_texture_layout *layout,
                               const struct sgx535_texture_sampler *sampler,
                               const struct sgx535_texture_view *view,
                               struct poulsback_ws_image *image_override, bool shadow,
                               uint64_t shadow_gen, struct poulsback_fragment_texture *t,
                               const char **refusal)
{
    const struct sgx_frame_core *const core = core_of(r);
    struct poulsback_ws_image *image = NULL;
    uint64_t va = 0;
    /* Without the unit's GAMMA, USE decodes what the unit filtered, in the same order. */
    const bool gamma = facts_of(r)->srgb, compressed = sampler->srgb && srgb_compressed(layout),
               lod_select = gamma && compressed && srgb_lod_select(layout, sampler, view, t);
    struct sgx535_texture_sampler encoded = *sampler;
    encoded.srgb = sampler->srgb && gamma;
    if (gamma && compressed && !lod_select && !srgb_form(layout, sampler, view, t)) {
        *refusal = "a compressed sRGB read filtered across levels or faces";
        return -EOPNOTSUPP;
    }
    int e = 0;
    if (image_override) {
        e = poulsback_ws_image_ref(image_override);
        if (!e)
            image = image_override;
    } else {
        uint32_t plane = 0; /* an imported video plane's bytes start inside its image */
        e = poulsback_resource_image_acquire_at(r, &image, &plane);
        offset += plane;
        if (e == -EBUSY) { /* mapped by this thread: the draw is refused, the context goes on */
            *refusal = "a texture mapped by the drawing thread";
            return -EOPNOTSUPP;
        }
    }
    if (!e)
        e = poulsback_ws_image_gpu(image, &t->handle, &va);
    *refusal = "a texture's image or words";
    va += offset;
    const bool volume = t->form.padded_volume == SGX535_FS_VOLUME_MIP,
               relative = t->form.stride_mip_linear || volume || t->vertex_levels,
               chain = stride_chain(layout, sampler, view) || relative;
    const struct sgx535_texture_view first = {relative ? view->first_level : 0,
                                              relative ? view->first_level : 0, 0};
    if (!e && (va > UINT32_MAX || (chain && !stride_levels(core, va, layout, sampler, view, t)) ||
               core->texture_words(layout, &encoded, chain ? &first : view, (uint32_t)va,
                                   &t->words) != SGX535_TEXTURE_OK))
        e = -EOPNOTSUPP;
    t->lod_rebase = e || chain ? 0u : (uint8_t)sgx535_texture_rebase(layout, sampler, view);
    /* a volume's read decodes every level as its first level's format names it */
    for (uint32_t k = 1; !e && volume && k < t->form.volume_levels; k++)
        if (sgx535_texture_words_format(&t->level_words[k][0]) !=
            sgx535_texture_words_format(&t->words))
            e = -EOPNOTSUPP,
            *refusal = "a mip-filtered padded volume level whose words name another read format";
    if (!e && !capture_hold(cap, r, image, NULL, shadow, shadow_gen))
        e = -EOPNOTSUPP, *refusal = "more textures than an operation holds";
    if (e) {
        if (image)
            poulsback_ws_image_unref(image);
        return e;
    }
    /* The format the words name decides: a U8 chain's last level off a word boundary is read as
     * B8G8R8A8's R. */
    const unsigned read_format = sgx535_texture_words_format(&t->words);
    t->form.result = read_format == SGX535_TEXFORMAT_U8      ? SGX535_FS_RESULT_U8
                     : read_format == SGX535_TEXFORMAT_U88   ? SGX535_FS_RESULT_U88
                     : read_format == SGX535_TEXFORMAT_F1616 ? SGX535_FS_RESULT_F16X4
                     : layout->planes == 4                   ? SGX535_FS_RESULT_F32X4
                                                             : SGX535_FS_RESULT_U8X4;
    t->plane_bytes = layout->planes > 1 ? layout->plane_bytes : 0;
    /* a chain in rows without words for its levels: the one level that the clamps leave */
    const uint32_t level =
        layout->type == SGX535_TEXTYPE_STRIDE && !chain ? view->last_level : view->first_level;
    t->width = MAX2(r->width0 >> level, 1u);
    t->height = MAX2(r->height0 >> level, 1u);
    t->depth = MAX2(r->depth0 >> view->first_level, 1u);
    t->stored_size[0] = MAX2(layout->width >> view->first_level, 1u);
    t->stored_size[1] = MAX2(layout->height >> view->first_level, 1u);
    t->stored_size[2] = MAX2(layout->depth >> view->first_level, 1u);
    /* A gamma read returns U16 channels in two dwords; other reads of the view decode in USE, each
     * tap before any interpolation. */
    if (sampler->srgb) {
        const bool padded_faces =
            t->form.padded_cube && t->form.padded_cube < SGX535_FS_PADDED_POT_CHAIN;
        t->form.storage = t->form.result;
        t->form.decode_linear =
            srgb_bilinear(layout, sampler, view) || t->form.linear || lod_select;
        t->form.lod_select = lod_select;
        t->form.result = SGX535_FS_RESULT_U16X4;
        /* The unit's GAMMA serves any uncompressed layout, behind its filter, as GL 2.1 allows. A
         * padded cube's read holds one result word: the unit filters, then USE decodes that. */
        t->form.decode = !gamma || compressed                    ? SGX535_FS_DECODE_ALWAYS
                         : t->form.decode_linear || padded_faces ? SGX535_FS_DECODE_DEPENDENT
                                                                 : SGX535_FS_DECODE_NONE;
        if (chain)
            t->form.decode = SGX535_FS_DECODE_ALWAYS;
    }
    return 0;
}

static int texture_words(struct poulsback_texture_capture *cap, struct pipe_resource *r,
                         uint64_t offset, const struct sgx535_texture_layout *layout,
                         const struct sgx535_texture_sampler *sampler,
                         const struct sgx535_texture_view *view,
                         struct poulsback_fragment_texture *t, const char **refusal)
{
    return texture_words_image(cap, r, offset, layout, sampler, view, NULL, false, 0, t, refusal);
}
/* Whether the unit reads R as rows of its size (*LAYOUT, *STRIDE); where it needs the stride
 * layout's pitch, an import at another one is read through its copy (image_texture). */
static bool stride_sampled(struct pipe_resource *r, struct sgx535_texture_layout *layout,
                           uint32_t *stride)
{
    const struct sgx_frame_core *const core = core_of(r);
    const enum sgx535_texel_format format = r->format == PIPE_FORMAT_B8G8R8X8_UNORM
                                                ? SGX535_TEXEL_B8G8R8X8_UNORM
                                                : SGX535_TEXEL_B8G8R8A8_UNORM;
    uint64_t size;
    return !poulsback_resource_layout(r, stride, &size) &&
           (facts_of(r)->any_pitch
                ? core->texture_rows(layout, format, r->width0, r->height0, *stride)
                : core->texture_layout(layout, SGX535_TEXTURE_2D, format, r->width0, r->height0, 1,
                                       0, true)) == SGX535_TEXTURE_OK;
}
static bool stride_fits(struct pipe_resource *r, struct sgx535_texture_layout *layout)
{
    uint32_t stride;
    return stride_sampled(r, layout, &stride) && layout->level_pitch[0] == stride;
}
static int stride_texture(struct poulsback_texture_capture *cap, struct pipe_resource *r,
                          const struct sgx535_texture_sampler *sampler,
                          struct poulsback_fragment_texture *t, const char **refusal)
{
    const struct sgx535_texture_view view = {0, 0, 0};
    struct sgx535_texture_layout layout;
    *refusal = "a texture's rows apart from the stride layout's";
    if (!stride_fits(r, &layout))
        return -EOPNOTSUPP;
    return texture_words(cap, r, 0, &layout, sampler, &view, t, refusal);
}
/* Drops the caller's reference to IMAGE. */
static int copy_texture(struct poulsback_texture_capture *cap, struct pipe_resource *r,
                        const struct sgx535_texture_layout *layout,
                        struct poulsback_ws_image *image, uint64_t gen,
                        const struct sgx535_texture_sampler *sampler,
                        struct poulsback_fragment_texture *t, const char **refusal)
{
    static const struct sgx535_texture_view view = {0, 0, 0};
    const int e =
        texture_words_image(cap, r, 0, layout, sampler, &view, image, true, gen, t, refusal);
    poulsback_ws_image_unref(image);
    return e;
}
/* An import at another pitch (a padded dma-buf) is read through its copy at the layout's pitch,
 * made for the open frame. */
static int image_texture(const struct poulsback_context *c, struct poulsback_texture_capture *cap,
                         struct pipe_resource *r, const struct sgx535_texture_sampler *sampler,
                         struct poulsback_fragment_texture *t, const char **refusal)
{
    static const struct sgx535_texture_view view = {0, 0, 0};
    struct sgx535_texture_layout layout;
    struct poulsback_ws_image *image = NULL;
    uint64_t gen = 0;
    if (stride_fits(r, &layout))
        return texture_words(cap, r, 0, &layout, sampler, &view, t, refusal);
    *refusal = "a texture's rows apart from the stride layout's";
    const uint64_t frame = c->render ? poulsback_ws_render_frame_sequence(c->render) : 0u;
    const int got = poulsback_resource_copy_acquire(r, frame, &layout, &gen, &image);
    if (got == -EAGAIN) /* nothing else reads it: the draw is refused, the next one asks again */
        return -EOPNOTSUPP;
    return got ? got : copy_texture(cap, r, &layout, image, gen, sampler, t, refusal);
}
/* R's twiddled shadow, or its apron copy (APRON), into T; 1: R has none, or no memory for it now
 * (CAP's no_memory). */
static int shadow_texture(struct poulsback_texture_capture *cap, struct pipe_resource *r,
                          bool apron, const struct sgx535_texture_sampler *sampler,
                          struct poulsback_fragment_texture *t, const char **refusal)
{
    struct sgx535_texture_layout layout;
    struct poulsback_ws_image *image = NULL;
    uint64_t gen = 0;
    const int got = apron ? poulsback_resource_apron_acquire(r, &layout, &gen, &image)
                          : poulsback_resource_pot_acquire(r, &layout, &gen, &image);
    cap->no_memory |= got == -EAGAIN;
    if (got)
        return got == -EOPNOTSUPP || got == -EAGAIN ? 1 : got;
    t->form.apron = apron ? SGX535_FS_APRON_COPY : SGX535_FS_APRON_NONE;
    return copy_texture(cap, r, &layout, image, gen, sampler, t, refusal);
}
static bool twiddled_wrap(unsigned mode, bool nearest, uint8_t *words)
{
    switch (mode) {
    case PIPE_TEX_WRAP_REPEAT:
        *words = SGX535_WRAP_REPEAT;
        return true;
    case PIPE_TEX_WRAP_MIRROR_REPEAT:
        *words = SGX535_WRAP_MIRRORED_REPEAT;
        return true;
    case PIPE_TEX_WRAP_CLAMP_TO_EDGE:
        *words = SGX535_WRAP_CLAMP_TO_EDGE;
        return true;
    case PIPE_TEX_WRAP_CLAMP:
        *words = SGX535_WRAP_CLAMP_TO_EDGE;
        return nearest;
    default:
        return false;
    }
}
_Static_assert(SGX535_FS_MAX_CUBE_LEVELS + 1u >= SGX535_TEXTURE_MAX_LEVELS,
               "a padded cube's chain fits the scale table");
/* GL's LOD bias and clamps and the bias limit, which USE reads */
static void lod_state(struct poulsback_fragment_texture *t, const struct pipe_sampler_state *s,
                      const struct pipe_screen *screen)
{
    const float lod[4] = {s->lod_bias, s->min_lod, s->max_lod, screen->caps.max_texture_lod_bias};
    memcpy(t->lod, lod, sizeof(lod));
}

/* A 2D read that chooses its filter, or one of a depth chain's LEVELS levels, in USE. */
static void levels_form(struct poulsback_fragment_texture *t, const struct pipe_sampler_state *s,
                        const struct pipe_screen *screen, unsigned levels)
{
    t->form.depth_levels = (uint8_t)levels;
    t->form.depth_min_linear = s->min_img_filter == PIPE_TEX_FILTER_LINEAR;
    t->form.depth_mag_linear = s->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
    t->form.depth_mip = s->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR    ? 2u
                        : s->min_mip_filter == PIPE_TEX_MIPFILTER_NEAREST ? 1u
                                                                          : 0u;
    t->form.linear = 1; /* The compiler returns decoded channels, including nearest reads. */
    lod_state(t, s, screen);
}

/* One level, of any format, under two filters where USE wraps: its nearest words, the filter chosen
 * by the LOD. A vertex program's read is that of one level of its own (vertex_levels), under no mip
 * filter. */
static void two_filters_form(struct poulsback_fragment_texture *t, mesa_shader_stage stage,
                             const struct pipe_sampler_state *s, const struct pipe_screen *screen,
                             struct sgx535_texture_sampler *sampler)
{
    sampler->min_filter = sampler->mag_filter = SGX535_FILTER_NEAREST;
    sampler->mip_filter = SGX535_MIP_NONE;
    levels_form(t, s, screen, 1);
    if (stage != MESA_SHADER_VERTEX)
        return;
    t->vertex_levels = 1;
    t->vertex_min_linear = t->form.depth_min_linear;
    t->vertex_mag_linear = t->form.depth_mag_linear;
    t->form.depth_levels = t->form.linear = 0;
}

/* 2 / the stored size is exact in F32 */
static void cube_scales(const struct sgx535_texture_layout *layout,
                        struct poulsback_fragment_texture *t)
{
    for (uint32_t l = 0; l < t->form.padded_levels; l++) {
        const float size = (float)MAX2(layout->logical_width >> l, 1u),
                    stored = (float)MAX2(layout->width >> l, 1u), two_over = 2.0f / stored;
        memcpy(&t->cube_scale[l][0], &size, 4);
        memcpy(&t->cube_scale[l][1], &two_over, 4);
    }
}
/* A padded cube (HW-TEX-005): USE maps the direction into the logical texels. The mapped
 * coordinates have none of its gradient, so USE also picks the level (a nearest chain) or the
 * filter (one level under two filters), without a LOD bias or clamp. The unit picks the filter of a
 * replacing LOD by its sign on a one-level cube only. False: no form; REFUSAL is set only for a
 * reason the caller cannot tell. */
static bool padded_cube(const struct pipe_sampler_state *s,
                        const struct sgx535_texture_sampler *sampler,
                        const struct sgx535_texture_view *view,
                        const struct sgx535_texture_layout *layout,
                        struct poulsback_fragment_texture *t, const char **refusal)
{
    /* from level 0: sgx535_texture_words refuses a cube from another */
    const uint32_t levels = view->last_level + 1u;
    const bool chain = levels > 1, alike = s->min_img_filter == s->mag_img_filter;
    if (chain ? s->min_img_filter != PIPE_TEX_FILTER_NEAREST || !alike ||
                    sampler->mip_filter != SGX535_MIP_NEAREST
              : !alike && sampler->mip_filter != SGX535_MIP_NONE)
        return false;
    if (!chain && !alike && layout->levels > 1u) {
        *refusal = "a mipmapped padded cube (a side not a power of two) read with different "
                   "minification and magnification filters and no mipmap filter";
        return false;
    }
    if ((chain || !alike) && (sampler->lod_bias != 0.0f || s->min_lod > 0.0f || s->max_lod <= 0.0f))
        return false;
    t->form.padded_cube = chain   ? SGX535_FS_PADDED_CHAIN
                          : alike ? SGX535_FS_PADDED_REMAP
                                  : SGX535_FS_PADDED_FILTER;
    t->form.padded_levels = (uint8_t)(chain ? levels : 1u);
    cube_scales(layout, t);
    return true;
}

static bool mip_chain_active(const struct pipe_sampler_state *s,
                             const struct poulsback_sampler_binding *b)
{
    return !(s->min_lod >= s->max_lod && floorf(s->max_lod) == s->max_lod) &&
           !(s->min_lod >= (float)(b->last_level - b->first_level) &&
             s->max_lod >= (float)(b->last_level - b->first_level));
}

/* Whether USE reads B under a LINEAR mip filter from the levels of its stride chain LAYOUT. */
static bool reads_stride_levels(const struct poulsback_sampler_binding *b,
                                const struct sgx535_texture_layout *layout,
                                const struct sgx535_texture_sampler *sampler)
{
    return sampler->mip_filter == SGX535_MIP_LINEAR && b->resource->target == PIPE_TEXTURE_2D &&
           b->resource->format == PIPE_FORMAT_B8G8R8A8_UNORM && !sampler->srgb &&
           b->last_level > b->first_level && b->last_level < layout->levels &&
           b->sampler.max_lod > 0.0f && mip_chain_active(&b->sampler, b) &&
           b->last_level - b->first_level < SGX535_FS_MAX_STRIDE_LEVELS;
}

/* The last level a mip-filtered read reaches, from the view's first. GL 4.6 8.14.3 clamps lambda to
 * MAX_LOD, then takes level ceil(lambda + 1/2) - 1: a fractional MAX_LOD past a level's half keeps
 * the level above for NEAREST_MIPMAP_*. LINEAR keeps the whole part; USE blends the rest. */
static uint32_t max_lod_level(float max_lod, uint8_t mip_filter)
{
    if (!(max_lod > 0.0f))
        return 0;
    if (mip_filter == SGX535_MIP_NEAREST)
        return max_lod > 0.5f ? (uint32_t)ceilf(max_lod - 0.5f) : 0u;
    return (uint32_t)floorf(max_lod);
}

/* Whether words with a LOD bias of BIAS levels hold a bias for a read at a LOD of its own from the
 * level before REBASE, but not from REBASE (sgx535_texture_word0_explicit). */
static bool room_ends(float bias, float rebase)
{
    const float room = 31.0f + roundf(MIN2(bias * 8.0f, 32.0f));
    return room < 8.0f * rebase && room >= 8.0f * (rebase - 1.0f);
}

/* SAMPLER's MIN_LOD for the words of VIEW, which hold whole levels only; OWN_BIAS is its LOD bias
 * without a resampled copy's part (lod_copy). Under NEAREST_MIPMAP_* GL reads one level at MIN_LOD,
 * the nearest, a half rounded down: the words name that. Not where the step up takes the room for a
 * read at a LOD of its own (room_ends) with either bias; with one alone the copy's reads by
 * gradients do not pay for such a read, which has the full view's words if it must. Nor on a cube,
 * whose words stay at level 0: USE has its fraction (padded_min). Under a LINEAR mip filter, where
 * GL blends two levels, the whole part stays. */
static float words_min_lod(const struct sgx535_texture_layout *layout,
                           const struct sgx535_texture_sampler *sampler, float own_bias,
                           const struct sgx535_texture_view *view)
{
    struct sgx535_texture_sampler up = *sampler;
    if (layout->target == SGX535_TEXTURE_CUBE || sampler->mip_filter != SGX535_MIP_NEAREST ||
        !(sampler->min_lod > 0.0f) || !isfinite(sampler->min_lod))
        return sampler->min_lod;
    up.min_lod = ceilf(sampler->min_lod - 0.5f);
    const float rebase = (float)sgx535_texture_rebase(layout, &up, view);
    if (up.min_lod > sampler->min_lod && room_ends(own_bias, rebase) &&
        room_ends(sampler->lod_bias, rebase))
        return floorf(sampler->min_lod);
    return up.min_lod;
}

/* LOD, a clamp that USE applies before the unit takes the nearest level: a half, which GL rounds
 * down (ceil(LOD + 1/2) - 1), kept a hair below it. */
static float below_half(float lod)
{
    return lod - floorf(lod) == 0.5f ? lod - 1.0f / 64.0f : lod;
}

/* B's texture in EMGD's layouts (LAYOUT) under SAMPLER into T: its view's levels, mipmapped as the
 * sampler filters them (the levels from the first to the sampler's MAX_LOD), its wrap the
 * hardware's on a twiddled texture (a padded cube's clamped to its edges), a stride one's as a
 * stride surface's. MIXED_FILTERS: the program's sampler has two filters, of which clamped_filter()
 * may have left one. */
static int laid_out_texture(struct poulsback_context *c, struct poulsback_texture_capture *cap,
                            mesa_shader_stage stage, const struct poulsback_sampler_binding *b,
                            bool mixed_filters, const struct sgx535_texture_layout *layout,
                            struct sgx535_texture_sampler *sampler,
                            struct poulsback_fragment_texture *t, const char **refusal)
{
    const struct pipe_sampler_state *s = &b->sampler;
    const bool nearest = s->min_img_filter == PIPE_TEX_FILTER_NEAREST &&
                         s->mag_img_filter == PIPE_TEX_FILTER_NEAREST,
               linear = s->min_img_filter == PIPE_TEX_FILTER_LINEAR &&
                        s->mag_img_filter == PIPE_TEX_FILTER_LINEAR &&
                        (layout->target == SGX535_TEXTURE_2D ||
                         (layout->target == SGX535_TEXTURE_3D && layout->planes == 1));
    bool stride = layout->type == SGX535_TEXTYPE_STRIDE;
    struct sgx535_texture_view view = {b->first_level, b->first_level, 0};
    const unsigned wraps[3] = {s->wrap_s, s->wrap_t, s->wrap_r},
                   axes = layout->target == SGX535_TEXTURE_3D ? 3 : 2;
    sampler->mip_filter = s->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR    ? SGX535_MIP_LINEAR
                          : s->min_mip_filter == PIPE_TEX_MIPFILTER_NEAREST ? SGX535_MIP_NEAREST
                                                                            : SGX535_MIP_NONE;
    const bool padded_volume =
        layout->target == SGX535_TEXTURE_3D &&
        (layout->logical_width != layout->width || layout->logical_height != layout->height ||
         layout->logical_depth != layout->depth);
    if (sampler->mip_filter != SGX535_MIP_NONE)
        view.last_level = s->max_lod < (float)(b->last_level - b->first_level)
                              ? b->first_level + max_lod_level(s->max_lod, sampler->mip_filter)
                              : b->last_level;
    /* a LINEAR mip filter blends the next level in below a fractional MAX_LOD */
    const bool one_level = view.last_level == view.first_level &&
                           (b->last_level == b->first_level ||
                            sampler->mip_filter != SGX535_MIP_LINEAR || s->max_lod <= 0.0f);
    /* The border and RGBA32F's filters are USE's, which filters one level: a view of one needs no
     * mip filter, unless its LOD chooses between two filters. */
    const bool in_use = layout->planes == 4 || wraps[0] == PIPE_TEX_WRAP_CLAMP_TO_BORDER ||
                        wraps[1] == PIPE_TEX_WRAP_CLAMP_TO_BORDER ||
                        (axes == 3 && wraps[2] == PIPE_TEX_WRAP_CLAMP_TO_BORDER);
    if (in_use && one_level && s->min_img_filter == s->mag_img_filter)
        sampler->mip_filter = SGX535_MIP_NONE;
    bool bilinear = linear && (stride || (sampler->mip_filter == SGX535_MIP_NONE &&
                                          (in_use || !b->first_level || padded_volume)));
    /* One 2D level under two filters: USE's, where it wraps or the unit does not filter. */
    const bool two_filters =
        layout->target == SGX535_TEXTURE_2D && !nearest && !linear && one_level;
    /* rows with room for one filter: a twiddled copy, or USE */
    const bool short_rows = two_filters && stride && !facts_of(b->resource)->rows_two_filters;
    /* The unit filters F1616 planes, not RGBA32F's: USE filters one level of those, a vertex read
     * all of them (vertex_levels). */
    *refusal = "a filtered RGBA32F texture";
    const bool float_filtered =
        layout->planes == 4 && !two_filters &&
        ((!nearest && !bilinear) || sampler->mip_filter == SGX535_MIP_LINEAR);
    if (float_filtered && (stage != MESA_SHADER_VERTEX || layout->target != SGX535_TEXTURE_2D))
        return -EOPNOTSUPP;
    *refusal = "a padded cube (a side not a power of two) read mipmapped other than by nearest "
               "filters under NEAREST_MIPMAP_NEAREST, or under different filters with a mipmap "
               "filter, a LOD bias or a LOD clamp";
    const bool padded = layout->logical_width != layout->width;
    /* A POT cube viewed from a level above 0, or under a minimum LOD of 1 or more
     * (SGX535_FS_PADDED_POT_BASE): the unit finds face f at f times the bytes of the chain its
     * words name (HW-TEX-001), so they name the whole chain, without a bias or minimum LOD, and USE
     * applies those from the first level. A view of level 0 alone keeps its words. The unit
     * filters, so minification and magnification must agree; a vertex read takes one level's
     * nearest texel. */
    const bool pot_base =
        layout->target == SGX535_TEXTURE_CUBE && !padded &&
        s->min_img_filter == s->mag_img_filter &&
        (stage == MESA_SHADER_FRAGMENT || (nearest && sampler->mip_filter != SGX535_MIP_LINEAR)) &&
        b->last_level < SGX535_FS_MAX_CUBE_LEVELS && isfinite(s->min_lod) && isfinite(s->max_lod) &&
        isfinite(s->lod_bias) &&
        (b->first_level ||
         (stage == MESA_SHADER_FRAGMENT && sampler->mip_filter != SGX535_MIP_NONE &&
          s->min_lod >= 1.0f && view.last_level));
    if (layout->target == SGX535_TEXTURE_CUBE && padded &&
        !padded_cube(s, sampler, &view, layout, t, refusal))
        return -EOPNOTSUPP;
    /* USE computes the LOD of a POT cube's chain (SGX535_FS_PADDED_POT_CHAIN): the unit's own is a
     * level off, either way, in a 2 x 2 quad whose pixels lie on more than one face. Reads that USE
     * cannot make are the unit's, with the same words. The program is the same for every length of
     * the chain, so the form does not name it. The words hold the bias and MIN_LOD's whole part:
     * a clamp in USE is one before that bias, and a fraction above a half takes level 1. */
    if (layout->target == SGX535_TEXTURE_CUBE && !padded && !pot_base && nearest &&
        stage == MESA_SHADER_FRAGMENT && view.last_level > view.first_level &&
        sampler->mip_filter == SGX535_MIP_NEAREST) {
        lod_state(t, s, b->resource->screen);
        /* The clamps are less by the bias as the words hold it, in eighths within the limit. The
         * bias itself stays the sampler's own: GL limits its sum with the shader's, not each. */
        const float limit = b->resource->screen->caps.max_texture_lod_bias,
                    held = roundf(CLAMP(s->lod_bias, -limit, limit) * 8.0f) / 8.0f,
                    clamps[2] = {s->min_lod - held, s->max_lod - held};
        memcpy(&t->lod[1], clamps, sizeof(clamps));
        t->form.padded_cube = SGX535_FS_PADDED_POT_CHAIN;
        t->form.padded_min = s->min_lod > 0.5f && s->min_lod < 1.0f;
    }
    if (pot_base) {
        /* without a mipmap filter the levels end at the first; the LOD words go unread */
        const bool mip = sampler->mip_filter != SGX535_MIP_NONE;
        view = (struct sgx535_texture_view){0, b->last_level, 0};
        if (!mip)
            sampler->mip_filter = SGX535_MIP_NEAREST;
        sampler->lod_bias = sampler->min_lod = 0.0f;
        lod_state(t, s, b->resource->screen);
        t->form.padded_cube = SGX535_FS_PADDED_POT_BASE;
        t->form.padded_levels = (uint8_t)((mip ? b->last_level : b->first_level) + 1u);
        t->form.padded_first = (uint8_t)b->first_level;
        cube_scales(layout, t);
    }
    *refusal = "a sampler without a form on a mipmapped, cube or 3D texture (a stride one's "
               "levels mipmapped, a filtered border or GL_CLAMP on levels, a 3D border, a cube "
               "from a level above its first)";
    if (padded_volume) {
        /* USE picks the filter (mixed filters), or lambda, filter and levels (a mip filter, each
         * level through its own words). GL_CLAMP and a border have no such form. */
        const bool mixed = s->min_img_filter != s->mag_img_filter,
                   mip = sampler->mip_filter != SGX535_MIP_NONE;
        bool borderless = true;
        for (unsigned k = 0; k < 3; k++)
            borderless &=
                wraps[k] != PIPE_TEX_WRAP_CLAMP && wraps[k] != PIPE_TEX_WRAP_CLAMP_TO_BORDER;
        *refusal = "a padded volume other than a base-level read without mip filtering, its mixed "
                   "filters without GL_CLAMP, a LOD bias or a LOD clamp, or a mip-filtered read "
                   "without GL_CLAMP or a border";
        if ((!nearest && !bilinear && !mixed && !mip) || layout->planes != 1 ||
            (sampler->srgb && (!nearest || mip)) || (mip && !borderless) ||
            (mixed && !mip &&
             (sampler->lod_bias != 0.0f || s->min_lod > 0.0f || s->max_lod <= 0.0f ||
              wraps[0] == PIPE_TEX_WRAP_CLAMP || wraps[1] == PIPE_TEX_WRAP_CLAMP ||
              wraps[2] == PIPE_TEX_WRAP_CLAMP)))
            return -EOPNOTSUPP;
        t->form.padded_volume = mip      ? SGX535_FS_VOLUME_MIP
                                : !mixed ? SGX535_FS_VOLUME_ALIKE
                                : s->min_img_filter == PIPE_TEX_FILTER_LINEAR
                                    ? SGX535_FS_VOLUME_MIN_LINEAR
                                    : SGX535_FS_VOLUME_MAG_LINEAR;
        if (mip) {
            t->form.volume_filter =
                (s->min_img_filter == PIPE_TEX_FILTER_LINEAR ? SGX535_FS_VOLUME_FILTER_MIN_LINEAR
                                                             : 0u) |
                (s->mag_img_filter == PIPE_TEX_FILTER_LINEAR ? SGX535_FS_VOLUME_FILTER_MAG_LINEAR
                                                             : 0u) |
                (sampler->mip_filter == SGX535_MIP_LINEAR ? SGX535_FS_VOLUME_FILTER_MIP_LINEAR
                                                          : 0u);
            lod_state(t, s, b->resource->screen);
            sampler->mip_filter = SGX535_MIP_NONE;
            sampler->lod_bias = sampler->min_lod = 0.0f;
            /* USE clamps lambda to MAX_LOD: a fractional one still reads the level above, so the
             * view keeps the whole chain. */
            view.last_level = b->last_level;
        }
        bilinear |= mixed || mip;
    }
    struct sgx535_texture_layout pot_layout;
    struct poulsback_ws_image *pot_image = NULL;
    uint64_t pot_gen = 0;
    bool container = false;
    const float own_bias = sampler->lod_bias; /* without the resampled copy's part */
    if (stage == MESA_SHADER_FRAGMENT && stride && layout->target == SGX535_TEXTURE_2D &&
        ((layout->levels > 1u &&
          (sampler->mip_filter == SGX535_MIP_LINEAR ||
           (sampler->mip_filter == SGX535_MIP_NEAREST && (!nearest || mixed_filters))) &&
          view.last_level > b->first_level && mip_chain_active(s, b) &&
          /* The clamps leave one level, whose own rows an sRGB read takes as they are, or a whole
           * one and a part of the next, where a filtered read clamped to the edges takes it. */
          !(sampler->srgb && sampler->mip_filter == SGX535_MIP_NEAREST &&
            words_min_lod(layout, sampler, own_bias, &view) >=
                (float)(view.last_level - b->first_level)) &&
          !(sampler->srgb && s->min_lod == (float)(view.last_level - b->first_level) &&
            (!nearest || mixed_filters) && wraps[0] == PIPE_TEX_WRAP_CLAMP_TO_EDGE &&
            wraps[1] == PIPE_TEX_WRAP_CLAMP_TO_EDGE)) ||
         (layout->levels == 1u && !sampler->srgb &&
          (short_rows ||
           ((wraps[0] == PIPE_TEX_WRAP_REPEAT || wraps[0] == PIPE_TEX_WRAP_MIRROR_REPEAT ||
             wraps[1] == PIPE_TEX_WRAP_REPEAT || wraps[1] == PIPE_TEX_WRAP_MIRROR_REPEAT) &&
            unit_wraps(b->resource))) &&
          layout->width <= SGX535_TEXTURE_MAX_SIZE && layout->height <= SGX535_TEXTURE_MAX_SIZE)) &&
        wraps[0] != PIPE_TEX_WRAP_CLAMP_TO_BORDER && wraps[1] != PIPE_TEX_WRAP_CLAMP_TO_BORDER &&
        ((nearest && !mixed_filters) ||
         (wraps[0] != PIPE_TEX_WRAP_CLAMP && wraps[1] != PIPE_TEX_WRAP_CLAMP))) {
        /* An NPOT chain under nearest filters reads its container (levels unscaled in the corners
         * of POT ones), under other filters the resampled shadow, which serves every read of a
         * program at the unit's own LOD: also where the clamps leave the nearest of two filters. */
        container = nearest && !mixed_filters && layout->levels > 1u;
        int pot = container ? poulsback_resource_container_acquire(b->resource, &pot_layout,
                                                                   &pot_gen, &pot_image)
                            : -EOPNOTSUPP;
        cap->no_memory |= pot == -EAGAIN;
        if (pot == -EAGAIN && reads_stride_levels(b, layout, sampler)) {
            container = false; /* a POT shadow made now would stay, and the container never come */
        } else if (pot == -EOPNOTSUPP || pot == -EAGAIN) {
            container = false;
            pot = poulsback_resource_pot_acquire(b->resource, &pot_layout, &pot_gen, &pot_image);
            cap->no_memory |= pot == -EAGAIN;
        }
        if (!pot && container) {
            layout = &pot_layout;
            stride = false;
            bilinear = false;
        } else if (!pot) {
            /* The shadow's levels are P texels where the texture's are N: the bias takes back
             * log2(P/N), the smaller ratio of the two axes, so no level is sharper than GL's. */
            const float ratio = MIN2((float)pot_layout.width / (float)layout->logical_width,
                                     (float)pot_layout.height / (float)layout->logical_height);
            sampler->lod_bias -= log2f(ratio);
            layout = &pot_layout;
            stride = false;
            bilinear = false;
        } else if (pot != -EOPNOTSUPP && pot != -EAGAIN) {
            return pot;
        }
    }
    /* A vertex read wraps in USE under any filters: vertex_levels below makes those too. */
    const bool vertex_wrap =
        stage == MESA_SHADER_VERTEX && !nearest && !bilinear && layout->target == SGX535_TEXTURE_2D;
    t->form.wrap[0] = t->form.wrap[1] = t->form.wrap[2] = SGX535_FS_WRAP_HW;
    sampler->wrap[2] = SGX535_WRAP_CLAMP_TO_EDGE;
    for (unsigned k = 0; k < axes; k++) {
        bool wrap_ok;
        /* A POT cube's face takes the unit's wrap, a padded cube clamps. Under REPEAT the unit's
         * linear filter blends the neighbouring face in at an edge, where GL 2.1 repeats the face
         * (docs/internals/mesa/resources.md#cube-map-edges). */
        if (layout->target == SGX535_TEXTURE_CUBE) {
            sampler->wrap[k] = SGX535_WRAP_CLAMP_TO_EDGE;
            if (layout->logical_width == layout->width &&
                (wraps[k] == PIPE_TEX_WRAP_REPEAT || wraps[k] == PIPE_TEX_WRAP_MIRROR_REPEAT))
                (void)twiddled_wrap(wraps[k], nearest, &sampler->wrap[k]);
            wrap_ok = true;
        } else if (padded_volume) {
            wrap_ok = wrap(wraps[k], nearest, bilinear, &sampler->wrap[k], &t->form.wrap[k]);
        }
        /* A volume's border read has no form under a mip filter. */
        else if (layout->target == SGX535_TEXTURE_3D && wraps[k] == PIPE_TEX_WRAP_CLAMP_TO_BORDER) {
            if ((!nearest && !bilinear) || sampler->mip_filter != SGX535_MIP_NONE) {
                if (pot_image)
                    poulsback_ws_image_unref(pot_image);
                return -EOPNOTSUPP;
            }
            sampler->wrap[k] = SGX535_WRAP_CLAMP_TO_EDGE;
            t->form.wrap[k] = SGX535_FS_WRAP_BORDER;
            wrap_ok = true;
        }
        /* Filtered GL_CLAMP on levels the unit filters clamps to the edge
         * (docs/internals/mesa/resources.md#gl_clamp-on-levels). */
        else if (!stride && !container && !bilinear && !nearest &&
                 !(two_filters && layout->planes == 4) && wraps[k] == PIPE_TEX_WRAP_CLAMP &&
                 (layout->target == SGX535_TEXTURE_2D || layout->target == SGX535_TEXTURE_3D)) {
            sampler->wrap[k] = SGX535_WRAP_CLAMP_TO_EDGE;
            wrap_ok = true;
        }
        /* A container's power-of-two axis is whole at every level: the unit wraps it. */
        else if (container && (k ? b->resource->height0 == layout->height
                                 : b->resource->width0 == layout->width))
            wrap_ok = twiddled_wrap(wraps[k], nearest, &sampler->wrap[k]);
        /* A 2D one's border (and filtered GL_CLAMP) in USE; a container's other axis wraps there
         * too, as the unit wraps at the level's edge, past the texture's. */
        else
            wrap_ok =
                (stride || container ||
                 ((layout->target == SGX535_TEXTURE_2D || layout->target == SGX535_TEXTURE_3D) &&
                  (wraps[k] == PIPE_TEX_WRAP_CLAMP_TO_BORDER ||
                   (wraps[k] == PIPE_TEX_WRAP_CLAMP && !nearest))))
                    ? wrap(wraps[k], nearest, bilinear || two_filters || vertex_wrap,
                           &sampler->wrap[k], &t->form.wrap[k])
                    : twiddled_wrap(wraps[k], nearest, &sampler->wrap[k]);
        if (!wrap_ok) {
            if (pot_image)
                poulsback_ws_image_unref(pot_image);
            return -EOPNOTSUPP;
        }
    }
    if (bilinear)
        bilinear_form(sampler, t, layout->planes == 4 || padded_volume);
    if (two_filters &&
        (t->form.wrap[0] || t->form.wrap[1] || layout->planes == 4 || (short_rows && stride)))
        two_filters_form(t, stage, s, b->resource->screen, sampler);
    /* USE takes GL's bias and clamps for a container, so its words have none. Clamps that leave the
     * view whole let it keep the unit's LOD on axes the unit wraps (container_unit_lod). */
    if (container) {
        lod_state(t, s, b->resource->screen);
        sampler->lod_bias = sampler->min_lod = 0.0f;
        /* the whole chain, as above */
        view.last_level = b->last_level;
        t->form.container_unit_lod =
            s->min_lod > 0.0f || s->max_lod < (float)(b->last_level - b->first_level) ? 0u
            : s->lod_bias == 0.0f                                                     ? 3u
                                                                                      : 1u;
    }
    /* USE filters each selected BGRA stride level and blends adjacent levels. */
    if (stride && (nearest || bilinear) && reads_stride_levels(b, layout, sampler)) {
        t->form.stride_mip_linear = 1;
        t->form.stride_spatial_linear = bilinear;
        if (bilinear)
            bilinear_form(sampler, t, true);
        view.last_level = b->last_level;
        lod_state(t, s, b->resource->screen);
        /* Clamps that leave one of two filters, and one level but for a part of the next: a read
         * inside control flow takes that level, where the others blend the part in. */
        if (mixed_filters && wraps[0] == PIPE_TEX_WRAP_CLAMP_TO_EDGE &&
            wraps[1] == PIPE_TEX_WRAP_CLAMP_TO_EDGE && s->min_lod == floorf(s->min_lod) &&
            s->max_lod < s->min_lod + 1.0f)
            t->form.stride_held = (uint8_t)(s->min_lod + 1.0f);
    }
    /* A vertex view the unit would filter wrongly (sRGB while encoded, RGBA32F past one bilinear
     * level), or whose stride levels, or wrap in USE under these filters, no other form reads: USE
     * decodes, filters and picks the level (poulsback_fragment_texture.vertex_levels). */
    const bool srgb_encoded = sampler->srgb && !srgb_compressed(layout) && !t->form.linear &&
                              !srgb_bilinear(layout, sampler, &view) &&
                              (s->min_img_filter != PIPE_TEX_FILTER_NEAREST ||
                               s->mag_img_filter != PIPE_TEX_FILTER_NEAREST ||
                               s->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR);
    /* (a wrap made in USE leaves NEAREST in SAMPLER's filters: S has GL's) */
    const bool chain_filtered = stride && view.last_level > view.first_level &&
                                mip_chain_active(s, b) && !t->form.stride_mip_linear &&
                                (!nearest || !stride_chain(layout, sampler, &view));
    bool vertex_float = false;
    if (stage == MESA_SHADER_VERTEX && layout->target == SGX535_TEXTURE_2D && !t->vertex_levels &&
        (srgb_encoded || float_filtered || chain_filtered ||
         (vertex_wrap && (t->form.wrap[0] || t->form.wrap[1])))) {
        const bool chain = s->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
                           b->last_level > b->first_level && mip_chain_active(s, b);
        view.last_level = chain ? b->last_level : b->first_level;
        if (view.last_level - view.first_level < SGX535_FS_MAX_STRIDE_LEVELS &&
            view.last_level < layout->levels) {
            t->vertex_levels = 1;
            t->vertex_mip = !chain ? 0u : s->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR ? 2u : 1u;
            t->vertex_min_linear = s->min_img_filter == PIPE_TEX_FILTER_LINEAR;
            t->vertex_mag_linear = s->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
            t->form.linear = 0;
            sampler->min_filter = sampler->mag_filter = SGX535_FILTER_NEAREST;
            sampler->mip_filter = SGX535_MIP_NONE;
        } else
            vertex_float = float_filtered;
    } else
        vertex_float = float_filtered;
    if (vertex_float) { /* more levels than USE reads, or a form the levels' cannot take */
        if (pot_image)
            poulsback_ws_image_unref(pot_image);
        *refusal = "a filtered RGBA32F texture";
        return -EOPNOTSUPP;
    }
    if (stage == MESA_SHADER_FRAGMENT)
        sampler->min_lod = words_min_lod(layout, sampler, own_bias, &view);
    const float last = (float)(b->last_level - b->first_level);
    const bool min_fractional =
        s->min_lod > 0.0f && s->min_lod < last && floorf(s->min_lod) != s->min_lod;
    const bool max_fractional =
        s->max_lod >= 0.0f && s->max_lod < last && floorf(s->max_lod) != s->max_lod;
    /* the words start below the level that GL's nearest rule reads at MIN_LOD */
    const bool early =
        sampler->mip_filter == SGX535_MIP_NEAREST && sampler->min_lod < ceilf(s->min_lod - 0.5f);
    /* The words hold whole levels, those of a chain in rows one. Where the clamps leave one of two
     * filters, a padded cube, a border, RGBA32F, whose LOD USE has on a cube alone, and rows not
     * clamped to their edges have no other form. */
    const bool flat = layout->target == SGX535_TEXTURE_2D,
               wide = layout->planes == 4 && layout->target != SGX535_TEXTURE_CUBE,
               rows = stride && (wraps[0] != PIPE_TEX_WRAP_CLAMP_TO_EDGE || wraps[1] != wraps[0]),
               border = wraps[0] == PIPE_TEX_WRAP_CLAMP_TO_BORDER ||
                        wraps[1] == PIPE_TEX_WRAP_CLAMP_TO_BORDER;
    if (stage == MESA_SHADER_FRAGMENT && mixed_filters && s->min_img_filter == s->mag_img_filter &&
        (wide || (flat ? border || rows : t->form.padded_cube == SGX535_FS_PADDED_REMAP)) &&
        !t->form.stride_mip_linear &&
        ((s->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR && (min_fractional || max_fractional)) ||
         ((wide || flat) && early) ||
         (rows && (float)(view.last_level - view.first_level) > MAX2(sampler->min_lod, 0.0f)))) {
        *refusal = "a padded cube, a border, RGBA32F or a mipmapped texture in rows whose LOD "
                   "clamps leave one of two filters and more than its words hold";
        return -EOPNOTSUPP;
    }
    /* a pass that makes the levels is no draw of the texture yet */
    cap->move_due = !pot_image && (c->mipmap_pass ||
                                   poulsback_resource_texture_move(b->resource, &c->moves, false));
    int e = texture_words_image(cap, b->resource, 0, layout, sampler, &view, pot_image,
                                pot_image != NULL, pot_gen, t, refusal);
    if (!e && t->form.stride_mip_linear)
        t->form.linear = 1;
    if (!e && sampler->lod_bias < own_bias && !container)
        t->lod_copy = (uint8_t)(31 + (int)roundf(CLAMP(own_bias * 8.0f, -31.0f, 32.0f)) -
                                (int)sgx535_texture_words_bias(&t->words));
    if (!e && container)
        t->form.apron = SGX535_FS_APRON_CONTAINER;
    /* The full view's second words, for a read of a one-plane format whose clamps USE applies: a
     * fraction of one under a LINEAR mip filter, or a MIN_LOD that the words start below. The
     * sampler's bias is USE's then, too. Where the ordinary words only lack the bias of a read at a
     * LOD of its own, such reads alone take these. */
    uint32_t own_word = t->words.word[0];
    const bool clamped = early || (sampler->mip_filter == SGX535_MIP_LINEAR &&
                                   (min_fractional || max_fractional)),
               roomless = !e && stage == MESA_SHADER_FRAGMENT &&
                          !sgx535_texture_word0_explicit(&own_word, t->lod_rebase, t->lod_copy);
    /* (a container's own lambda applies fractional clamps already) */
    if (!e && !container && layout->target == SGX535_TEXTURE_2D && !stride && layout->planes == 1 &&
        (clamped || roomless) && isfinite(s->min_lod) && isfinite(s->max_lod) &&
        isfinite(s->lod_bias) && !t->form.decode &&
        !(sampler->min_filter == SGX535_FILTER_NEAREST &&
          sampler->mag_filter == SGX535_FILTER_LINEAR) &&
        !t->form.linear && !t->form.wrap[0] && !t->form.wrap[1]) {
        struct poulsback_fragment_texture full = {0};
        struct sgx535_texture_sampler unclamped = *sampler;
        const struct sgx535_texture_view full_view = {b->first_level, b->last_level, 0};
        unclamped.min_lod = unclamped.lod_bias = 0.0f;
        const int other =
            texture_words_image(cap, b->resource, 0, layout, &unclamped, &full_view, pot_image,
                                pot_image != NULL, pot_gen, &full, refusal);
        if (!other) {
            struct pipe_sampler_state clamps = *s;
            if (sampler->mip_filter == SGX535_MIP_NEAREST)
                clamps.min_lod = below_half(s->min_lod), clamps.max_lod = below_half(s->max_lod);
            t->lod_words = full.words;
            lod_state(t, &clamps, b->resource->screen);
            t->form.fractional_lod_clamp = (clamped ? 1 : 3) + (s->lod_bias != 0.0f);
        } else if (other != -EOPNOTSUPP) {
            e = other;
        }
    }
    /* Words that drop a MIN_LOD between 0.5 and 1 have the unit magnify level 0, which GL does at
     * no LOD, so the program's own LINEAR filter stays for it: nearer to GL's blend of levels 0 and
     * 1 than NEAREST on noise, about as near on hard edges, further off on a smooth ramp. The unit
     * does not filter RGBA32F. Compressed sRGB keeps NEAREST where the unit decodes the other sRGB
     * formats itself: there USE decodes it texel by texel (srgb_form). */
    if (!e && stage == MESA_SHADER_FRAGMENT && mixed_filters && nearest && !one_level &&
        layout->planes != 4 && s->min_lod > 0.5f && s->min_lod < 1.0f && sampler->min_lod < 1.0f &&
        !padded_volume &&
        (!t->form.padded_cube || t->form.padded_cube == SGX535_FS_PADDED_POT_CHAIN) &&
        !t->form.stride_mip_linear && !t->form.linear && !t->form.wrap[0] && !t->form.wrap[1] &&
        !t->form.wrap[2] &&
        !(t->form.decode == SGX535_FS_DECODE_ALWAYS && facts_of(b->resource)->srgb))
        sgx535_texture_words_magnify_linear(&t->words);
    if (pot_image)
        poulsback_ws_image_unref(pot_image);
    return e;
}

/* S as the words of a depth read, whose filters and what wraps the unit lacks are USE's. False: it
 * has none. */
static bool depth_sampler(const struct pipe_sampler_state *s,
                          struct sgx535_texture_sampler *sampler,
                          struct poulsback_fragment_texture *t)
{
    const bool nearest = s->min_img_filter == PIPE_TEX_FILTER_NEAREST &&
                         s->mag_img_filter == PIPE_TEX_FILTER_NEAREST;
    *sampler = (struct sgx535_texture_sampler){.min_filter = SGX535_FILTER_NEAREST,
                                               .mag_filter = SGX535_FILTER_NEAREST,
                                               .mip_filter = SGX535_MIP_NONE,
                                               .wrap = {0, 0, SGX535_WRAP_CLAMP_TO_EDGE}};
    return !s->unnormalized_coords && s->max_anisotropy <= 1 &&
           wrap(s->wrap_s, nearest, true, &sampler->wrap[0], &t->form.wrap[0]) &&
           wrap(s->wrap_t, nearest, true, &sampler->wrap[1], &t->form.wrap[1]);
}

/* A packed depth chain: one nearest descriptor per level. A compare passes per tap before filtering
 * (GL 2.1 3.8.14). GL_CLAMP under nearest filters alone is CLAMP_TO_EDGE. */
static int depth_chain(struct poulsback_context *c, const struct poulsback_sampler_binding *b,
                       struct poulsback_fragment_texture *t, const char **refusal,
                       struct poulsback_texture_capture *cap,
                       const struct sgx535_texture_layout *layout)
{
    const struct pipe_sampler_state *s = &b->sampler;
    struct pipe_resource *r = b->resource;
    struct poulsback_ws_image *image = NULL;
    struct sgx535_texture_sampler sampler;
    uint64_t va = 0;
    int e;
    *refusal = "a packed depth chain's view or sampler";
    if ((r->format != PIPE_FORMAT_Z24X8_UNORM && r->format != PIPE_FORMAT_Z16_UNORM &&
         r->format != PIPE_FORMAT_Z24_UNORM_S8_UINT) ||
        b->target != r->target || b->first_layer || b->last_layer ||
        b->first_level > b->last_level || b->last_level > r->last_level ||
        b->last_level >= layout->levels || r == c->fb.zsbuf.texture || c->depth_copy ||
        !depth_sampler(s, &sampler, t))
        return -EOPNOTSUPP;
    e = poulsback_resource_image_acquire(r, &image);
    if (!e)
        e = poulsback_ws_image_gpu(image, &t->handle, &va);
    for (unsigned k = b->first_level; !e && k <= b->last_level; k++) {
        const unsigned relative = k - b->first_level;
        const struct sgx535_texture_view one = {k, k, 0};
        const float size[2] = {(float)MAX2(r->width0 >> k, 1u), (float)MAX2(r->height0 >> k, 1u)};
        if (va > UINT32_MAX ||
            core_of(r)->texture_words(layout, &sampler, &one, (uint32_t)va,
                                      &t->level_words[relative][0]) != SGX535_TEXTURE_OK)
            e = -EOPNOTSUPP;
        memcpy(t->level_size[relative], size, sizeof(size));
    }
    if (!e && !capture_hold(cap, r, image, NULL, false, 0))
        e = -EOPNOTSUPP, *refusal = "more textures than an operation holds";
    if (e == -EBUSY) /* mapped by this thread: the draw is refused, the context goes on */
        e = -EOPNOTSUPP, *refusal = "a texture mapped by the drawing thread";
    if (e) {
        if (image)
            poulsback_ws_image_unref(image);
        return e;
    }
    levels_form(t, s, c->base.screen, b->last_level - b->first_level + 1u);
    t->form.result = SGX535_FS_RESULT_D24S8;
    t->form.compare =
        s->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE ? (uint8_t)(s->compare_func + 1u) : 0;
    t->words = t->level_words[0][0];
    t->width = MAX2(r->width0 >> b->first_level, 1u);
    t->height = MAX2(r->height0 >> b->first_level, 1u);
    return 0;
}

/* A single-level depth view: its planes read as a stride surface (rows 32 pixels apart), of
 * B8G8R8A8 whose words USE decodes before it filters or compares, or of the floats themselves on a
 * core that keeps the stencil apart. The frame's own depth attachment is refused. */
static int depth_texture(struct poulsback_context *c, const struct poulsback_sampler_binding *b,
                         struct poulsback_fragment_texture *t, const char **refusal,
                         struct poulsback_texture_capture *cap)
{
    const struct pipe_sampler_state *s = &b->sampler;
    const bool nearest = s->min_img_filter == PIPE_TEX_FILTER_NEAREST &&
                         s->mag_img_filter == PIPE_TEX_FILTER_NEAREST;
    const bool bilinear =
        s->min_img_filter == PIPE_TEX_FILTER_LINEAR && s->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
    const struct sgx535_texture_view view = {0, 0, 0};
    struct sgx535_texture_sampler sampler;
    struct pipe_resource *r = b->resource;
    struct sgx535_texture_layout layout;
    struct poulsback_ws_depth *depth = NULL;
    const bool floats = sgx_frame_core_of(c->core)->stencil_apart;
    uint64_t va = 0;
    int e;
    if (r->last_level && !poulsback_resource_texture(r, &layout))
        return depth_chain(c, b, t, refusal, cap, &layout);
    *refusal =
        "an unsupported depth texture form, the frame's own depth, or an unsupported sampler";
    if (c->depth_copy && r != c->depth_copy->src.resource)
        return -EOPNOTSUPP;
    if (!poulsback_texture_flat(b->target) || b->first_level || b->last_level || b->first_layer ||
        b->last_layer || r->last_level || r == c->fb.zsbuf.texture ||
        !depth_sampler(s, &sampler, t))
        return -EOPNOTSUPP;
    e = poulsback_resource_depth_acquire(r, c->render, &depth);
    if (!e)
        e = poulsback_ws_depth_gpu(depth, &t->handle, &va);
    *refusal = "a depth texture's words";
    /* The unit reads rows: planes that a kept job or open chain had pinned tiled are detiled now,
     * or the draw is refused. */
    if (!e && poulsback_ws_depth_tiled(depth)) {
        /* pinned (EBUSY) is "not this time"; an allocation or mapping failure is the
         * capacity or loss path's */
        e = poulsback_ws_depth_untile(depth);
        if (e == -EBUSY)
            e = -EOPNOTSUPP, *refusal = "a tiled depth's planes";
    }
    if (!e &&
        (core_of(r)->texture_layout(&layout, SGX535_TEXTURE_2D,
                                    floats ? SGX535_TEXEL_R32_FLOAT : SGX535_TEXEL_B8G8R8A8_UNORM,
                                    r->width0, r->height0, 1, 0, true) != SGX535_TEXTURE_OK ||
         va > UINT32_MAX ||
         core_of(r)->texture_words(&layout, &sampler, &view, (uint32_t)va, &t->words) !=
             SGX535_TEXTURE_OK))
        e = -EOPNOTSUPP;
    if (!e && !capture_hold(cap, r, NULL, depth, false, 0))
        e = -EOPNOTSUPP, *refusal = "more textures than an operation holds";
    if (e) {
        if (depth)
            poulsback_ws_depth_unref(depth);
        return e;
    }
    t->form.result = floats ? SGX535_FS_RESULT_F32 : SGX535_FS_RESULT_D24S8;
    /* USE filters on either core: interpolated packed bytes would lose the carries between them. */
    t->form.linear = bilinear;
    t->form.compare =
        s->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE ? (uint8_t)(s->compare_func + 1u) : 0;
    t->width = r->width0;
    t->height = r->height0;
    if (!nearest && !bilinear) {
        /* the LOD chooses the filter, as in a chain of this one level */
        const float size[2] = {(float)r->width0, (float)r->height0};
        levels_form(t, s, c->base.screen, 1);
        t->level_words[0][0] = t->words;
        memcpy(t->level_size[0], size, sizeof(size));
    }
    return 0;
}

/* Mesa only quantizes the summed bias; GL clamps it to +-MAX_TEXTURE_LOD_BIAS. */
static float clamped_lod_bias(const struct poulsback_context *c, const struct pipe_sampler_state *s)
{
    const float max = c->base.screen->caps.max_texture_lod_bias;
    return s->lod_bias > max ? max : s->lod_bias < -max ? -max : s->lod_bias;
}

static bool one_or_two_channels(enum pipe_format format)
{
    return format == PIPE_FORMAT_R8_UNORM || format == PIPE_FORMAT_R8G8_UNORM ||
           format == PIPE_FORMAT_L8_UNORM || format == PIPE_FORMAT_A8_UNORM ||
           format == PIPE_FORMAT_I8_UNORM || format == PIPE_FORMAT_L8A8_UNORM;
}

/* B's sampler, which has two filters, with one for both where its LOD clamps leave one: GL
 * magnifies up to a LOD of 0, or of 0.5 under a LINEAR magnification beside NEAREST_MIPMAP_* (GL
 * 4.6 8.14.1). The words have no fraction of a minimum LOD. A padded volume under a mip filter
 * keeps both under a MAX_LOD: USE clamps its LOD, and only that form takes a shader's bias. A core
 * that has any size pads none. */
static void clamped_filter(struct poulsback_sampler_binding *b)
{
    struct pipe_sampler_state *s = &b->sampler;
    const bool volume = b->target == PIPE_TEXTURE_3D &&
                        s->min_mip_filter != PIPE_TEX_MIPFILTER_NONE && b->resource &&
                        !facts_of(b->resource)->any_size &&
                        (npot(b->resource) || b->resource->depth0 & (b->resource->depth0 - 1u));
    const float most =
        s->mag_img_filter == PIPE_TEX_FILTER_LINEAR && s->min_mip_filter != PIPE_TEX_MIPFILTER_NONE
            ? 0.5f
            : 0.0f;
    if (s->min_lod > most)
        s->mag_img_filter = s->min_img_filter;
    else if (s->max_lod <= most && !volume)
        s->min_img_filter = s->mag_img_filter, s->min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
}

/* Whether the unit filters B LINEAR under WRAP on the coordinate as given, at level 0's own texels:
 * a 2D BGRA8 or BGRX8 view in the stride layout, not sRGB. LEVELS, for a size that is no power of
 * two, admits RECT, RGBA8, RGBX8 and those of one or two 8-bit channels too, and level 0 of a chain
 * without a mip filter, in rows or in tiles, as the core stores such a size. Of two filters the one
 * that the LOD clamps leave counts (clamped_filter), as in the capture of a fragment read; a vertex
 * read's capture asks only where both are the same. Its size into *WIDTH and *HEIGHT. */
static bool unit_linear(const struct poulsback_sampler_binding *b, enum pipe_tex_wrap wrap,
                        bool levels, uint32_t *width, uint32_t *height)
{
    struct poulsback_sampler_binding clamped;
    const struct pipe_sampler_state *s = &b->sampler;
    struct pipe_resource *r = b->resource;
    struct sgx535_texture_layout layout;
    uint32_t stride;
    const enum pipe_format format = util_format_linear(b->format);
    if (!r || s->wrap_s != wrap || s->wrap_t != wrap || b->target != r->target ||
        (b->target != PIPE_TEXTURE_2D && (!levels || b->target != PIPE_TEXTURE_RECT)) ||
        !poulsback_sampler_view_compatible(r->format, b->format) ||
        util_format_is_srgb(b->format) ||
        (format != PIPE_FORMAT_B8G8R8A8_UNORM && format != PIPE_FORMAT_B8G8R8X8_UNORM &&
         (!levels || (format != PIPE_FORMAT_R8G8B8A8_UNORM &&
                      format != PIPE_FORMAT_R8G8B8X8_UNORM && !one_or_two_channels(format)))) ||
        b->first_level || b->first_layer || b->last_layer ||
        s->compare_mode != PIPE_TEX_COMPARE_NONE || s->unnormalized_coords || s->max_anisotropy > 1)
        return false;
    if (s->min_img_filter != s->mag_img_filter) {
        clamped = *b;
        clamped_filter(&clamped);
        s = &clamped.sampler;
    }
    if (s->min_img_filter != PIPE_TEX_FILTER_LINEAR || s->mag_img_filter != PIPE_TEX_FILTER_LINEAR)
        return false;
    if (!poulsback_resource_texture(r, &layout)
            ? !levels || s->min_mip_filter != PIPE_TEX_MIPFILTER_NONE
            : b->last_level || r->last_level || !stride_sampled(r, &layout, &stride))
        return false;
    *width = r->width0, *height = r->height0;
    return true;
}

bool poulsback_context_box_texture(const struct poulsback_sampler_binding *b, uint32_t *width,
                                   uint32_t *height)
{
    return npot(b->resource) &&
           (!facts_of(b->resource)->any_size ||
            poulsback_resource_shadow_disqualified(b->resource)) &&
           unit_linear(b, PIPE_TEX_WRAP_REPEAT, false, width, height);
}

bool poulsback_context_bias_texture(const struct poulsback_sampler_binding *b, uint32_t *width,
                                    uint32_t *height)
{
    return npot(b->resource) && unit_linear(b, PIPE_TEX_WRAP_CLAMP_TO_EDGE, true, width, height);
}

bool poulsback_context_stride_bias_texture(const struct poulsback_sampler_binding *b,
                                           uint32_t *width, uint32_t *height)
{
    return unit_linear(b, PIPE_TEX_WRAP_CLAMP_TO_EDGE, false, width, height);
}

/* BOX: every coordinate lies in the texel-centre box (poulsback_context_box_texture). */
static int colour_texture(struct poulsback_context *c, struct poulsback_texture_capture *cap,
                          mesa_shader_stage stage, const struct poulsback_sampler_binding *b,
                          bool mixed_filters, bool box, struct poulsback_fragment_texture *t,
                          const char **refusal)
{
    const struct pipe_sampler_state *s = &b->sampler;
    struct pipe_resource *r = b->resource;
    const bool nearest = s->min_img_filter == PIPE_TEX_FILTER_NEAREST &&
                         s->mag_img_filter == PIPE_TEX_FILTER_NEAREST,
               linear = s->min_img_filter == PIPE_TEX_FILTER_LINEAR &&
                        s->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
    struct sgx535_texture_sampler sampler = {
        .min_filter = s->min_img_filter == PIPE_TEX_FILTER_LINEAR ? SGX535_FILTER_LINEAR
                                                                  : SGX535_FILTER_NEAREST,
        .mag_filter = s->mag_img_filter == PIPE_TEX_FILTER_LINEAR ? SGX535_FILTER_LINEAR
                                                                  : SGX535_FILTER_NEAREST,
        .mip_filter = SGX535_MIP_NONE,
        .lod_bias = clamped_lod_bias(c, s),
        .min_lod = s->min_lod,
        .srgb = util_format_is_srgb(b->format)};
    struct sgx535_texture_layout layout;
    const bool laid_out = r && !poulsback_resource_texture(r, &layout);
    *refusal = "a texture other than a B8G8R8A8 or B8G8R8X8 2D image of one level or a texture "
               "in the GPU's twiddled or stride layout, or a view of another format";
    const enum pipe_format linear_format = util_format_linear(b->format);
    if (!r || b->target != r->target || !poulsback_sampler_view_compatible(r->format, b->format) ||
        (!laid_out &&
         ((linear_format != PIPE_FORMAT_B8G8R8A8_UNORM &&
           linear_format != PIPE_FORMAT_B8G8R8X8_UNORM) ||
          (b->target != PIPE_TEXTURE_2D && b->target != PIPE_TEXTURE_RECT &&
           b->target != PIPE_TEXTURE_1D) ||
          b->first_level || b->last_level || b->first_layer || b->last_layer || r->last_level)))
        return -EOPNOTSUPP;
    *refusal = "a sampler without a form (shadow, anisotropy, unnormalized coordinates, a "
               "mirrored clamp)";
    if (s->compare_mode != PIPE_TEX_COMPARE_NONE || s->unnormalized_coords || s->max_anisotropy > 1)
        return -EOPNOTSUPP;
    sampler.wrap[2] = SGX535_WRAP_CLAMP_TO_EDGE;
    /* An image under REPEAT or MIRRORED_REPEAT whose size the unit wraps, or any under two filters
     * where its rows hold one: its twiddled shadow under the unit's wraps, with its own minification
     * and magnification filters. */
    const bool short_rows = !laid_out && !nearest && !linear && !facts_of(r)->rows_two_filters;
    if (!laid_out && !sampler.srgb && b->target == PIPE_TEXTURE_2D &&
        (short_rows ||
         ((s->wrap_s == PIPE_TEX_WRAP_REPEAT || s->wrap_s == PIPE_TEX_WRAP_MIRROR_REPEAT ||
           s->wrap_t == PIPE_TEX_WRAP_REPEAT || s->wrap_t == PIPE_TEX_WRAP_MIRROR_REPEAT) &&
          unit_wraps(r))) &&
        r->width0 <= SGX535_TEXTURE_MAX_SIZE && r->height0 <= SGX535_TEXTURE_MAX_SIZE &&
        s->wrap_s != PIPE_TEX_WRAP_CLAMP_TO_BORDER && s->wrap_t != PIPE_TEX_WRAP_CLAMP_TO_BORDER &&
        (nearest || (s->wrap_s != PIPE_TEX_WRAP_CLAMP && s->wrap_t != PIPE_TEX_WRAP_CLAMP))) {
        uint8_t tw0 = 0, tw1 = 0;
        if (twiddled_wrap(s->wrap_s, nearest, &tw0) && twiddled_wrap(s->wrap_t, nearest, &tw1)) {
            struct sgx535_texture_sampler hw = sampler;
            hw.wrap[0] = tw0, hw.wrap[1] = tw1;
            const int e = shadow_texture(cap, r, false, &hw, t, refusal);
            if (e != 1)
                return e;
        }
    }
    if (!laid_out && (!wrap(s->wrap_s, nearest, true, &sampler.wrap[0], &t->form.wrap[0]) ||
                      !wrap(s->wrap_t, nearest, true, &sampler.wrap[1], &t->form.wrap[1])))
        return -EOPNOTSUPP;
    if (!laid_out && !nearest && !linear && (short_rows || t->form.wrap[0] || t->form.wrap[1]))
        two_filters_form(t, stage, s, r->screen, &sampler);
    if (!laid_out && linear && stage == MESA_SHADER_FRAGMENT && !sampler.srgb &&
        b->target == PIPE_TEXTURE_2D) {
        /* MIRRORED_REPEAT folds onto [0, 1], where the taps across the fold are CLAMP_TO_EDGE's. */
        if ((t->form.wrap[0] == SGX535_FS_WRAP_HW || t->form.wrap[0] == SGX535_FS_WRAP_MIRRORED) &&
            (t->form.wrap[1] == SGX535_FS_WRAP_HW || t->form.wrap[1] == SGX535_FS_WRAP_MIRRORED)) {
            /* the fold's coordinate carries the unit's 1/128-texel bias (APRON constants) */
            if (t->form.wrap[0] == SGX535_FS_WRAP_MIRRORED ||
                t->form.wrap[1] == SGX535_FS_WRAP_MIRRORED)
                t->form.apron = SGX535_FS_APRON_BIAS;
            return image_texture(c, cap, r, &sampler, t, refusal);
        }
        /* Inside the box REPEAT's taps are CLAMP_TO_EDGE's; the vertex program adds the unit's
         * 1/128-texel bias. */
        if (box && t->form.wrap[0] == SGX535_FS_WRAP_REPEAT &&
            t->form.wrap[1] == SGX535_FS_WRAP_REPEAT) {
            t->form.wrap[0] = t->form.wrap[1] = SGX535_FS_WRAP_HW;
            return image_texture(c, cap, r, &sampler, t, refusal);
        }
        /* REPEAT wraps in USE, then the unit filters the apron copy, whose border holds the
         * taps across each edge; without one, the USE filters */
        if (t->form.wrap[0] == SGX535_FS_WRAP_REPEAT && t->form.wrap[1] == SGX535_FS_WRAP_REPEAT) {
            const int e = shadow_texture(cap, r, true, &sampler, t, refusal);
            if (e != 1)
                return e;
        }
    }
    if (!laid_out && linear)
        bilinear_form(&sampler, t, false);
    return laid_out
               ? laid_out_texture(c, cap, stage, b, mixed_filters, &layout, &sampler, t, refusal)
               : image_texture(c, cap, r, &sampler, t, refusal);
}

static int texture(struct poulsback_context *c, mesa_shader_stage stage,
                   const struct poulsback_sampler_binding *binding, bool box,
                   struct poulsback_fragment_texture *t, const char **refusal,
                   struct poulsback_texture_capture *cap)
{
    const bool mixed_filters = binding->sampler.min_img_filter != binding->sampler.mag_img_filter;
    struct poulsback_sampler_binding clamped;
    const struct poulsback_sampler_binding *b = binding;
    if (stage == MESA_SHADER_FRAGMENT && mixed_filters) {
        clamped = *binding;
        clamped_filter(&clamped);
        b = &clamped;
    }
    const bool depth =
        b->resource && b->format == b->resource->format &&
        (b->format == PIPE_FORMAT_Z16_UNORM || b->format == PIPE_FORMAT_Z24X8_UNORM ||
         b->format == PIPE_FORMAT_Z24_UNORM_S8_UINT);
    uint8_t channels[4];
    uint32_t width, height;
    const uint32_t layouts = p_atomic_read(&poulsback_resource_layouts);
    int e = depth ? depth_texture(c, b, t, refusal, cap)
                  : colour_texture(c, cap, stage, b, mixed_filters, box, t, refusal);
    if (layouts != p_atomic_read(&poulsback_resource_layouts)) {
        /* another context may have twiddled it between the looks at its layout and its image */
        memset(t, 0, sizeof(*t));
        return texture(c, stage, binding, box, t, refusal, cap);
    }
    /* what a vertex read's explicit LOD does with a word's bias is not measured */
    t->rows_bias = !e && !depth && stage == MESA_SHADER_FRAGMENT
                       ? (uint8_t)sgx535_texture_rows_bias(&t->words)
                       : 0u;
    /* a coordinate the program computes reaches the unit lower than an iterated one: the
     * program adds the NPOT axes' bias (docs/internals/mesa/resources.md#linear-coordinate-bias).
     * Two filters here are both in the words: none is left to clamp, and a vertex read's LOD
     * clamps may be those of its view alone (lod_use). */
    if (!e && !depth && !t->form.apron && !t->form.linear && !t->form.wrap[0] && !t->form.wrap[1] &&
        b->sampler.min_img_filter == b->sampler.mag_img_filter &&
        poulsback_context_bias_texture(b, &width, &height)) {
        t->form.apron = SGX535_FS_APRON_BIAS;
        poulsback_metrics_bias(POULSBACK_METRICS_BIAS_MAP, 1);
    }
    t->level0 =
        b->sampler.min_img_filter == b->sampler.mag_img_filter &&
        (b->sampler.min_mip_filter == PIPE_TEX_MIPFILTER_NONE || b->first_level == b->last_level);
    format_channels(b->format, channels);
    /* the border colour (st's, in the format's RGBA) under the view's swizzle; st leaves it
     * unclamped for a normalized format too, whose texels lie in [0, 1] */
    const bool normalized = !util_format_is_float(b->format);
    for (unsigned k = 0; !e && k < 4; k++) {
        const unsigned s = b->swizzle[k];
        float v = s <= PIPE_SWIZZLE_W   ? b->sampler.border_color.f[s]
                  : s == PIPE_SWIZZLE_0 ? 0.0f
                                        : 1.0f;
        if (normalized)
            v = CLAMP(v, 0.0f, 1.0f);
        t->form.swizzle[k] = swizzle(s, channels);
        memcpy(&t->border[k], &v, 4);
    }
    return e;
}

/* The stipple pattern. Its unit holds no binding of st's, so the unit cache is left alone. */
int poulsback_context_stipple_capture(struct poulsback_context *c,
                                      struct poulsback_fragment_texture *t, const char **refusal,
                                      struct poulsback_texture_capture *cap)
{
    struct poulsback_sampler_binding b = {
        .sampler = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                    .wrap_t = PIPE_TEX_WRAP_REPEAT,
                    .wrap_r = PIPE_TEX_WRAP_REPEAT,
                    .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                    .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
                    .min_mip_filter = PIPE_TEX_MIPFILTER_NONE},
        .target = PIPE_TEXTURE_2D,
        .format = PIPE_FORMAT_A8_UNORM,
        .swizzle = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W},
        .resource = c->stipple.texture};
    memset(t, 0, sizeof(*t));
    return texture(c, MESA_SHADER_FRAGMENT, &b, false, t, refusal, cap);
}
int poulsback_context_target_texture_capture(struct poulsback_context *c,
                                             struct poulsback_fragment_texture *t,
                                             const char **refusal,
                                             struct poulsback_texture_capture *cap)
{
    const struct sgx535_texture_sampler nearest = {
        {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE},
        SGX535_FILTER_NEAREST,
        SGX535_FILTER_NEAREST,
        SGX535_MIP_NONE,
        0,
        0,
        0.0f,
        0.0f};
    const struct sgx535_texture_view view = {0, 0, 0};
    struct pipe_resource *r = c->fb.cbufs[0].texture;
    struct sgx535_texture_layout layout, level;
    struct poulsback_ws_target place;
    memset(t, 0, sizeof(*t));
    if (!r || poulsback_context_target_place(c, &place))
        return -EOPNOTSUPP;
    if (poulsback_resource_texture(r, &layout))
        return stride_texture(cap, r, &nearest, t, refusal);
    /* a level or face where it lies: rows of its pitch, or twiddled */
    const unsigned width = u_minify(r->width0, c->fb.cbufs[0].level),
                   height = u_minify(r->height0, c->fb.cbufs[0].level);
    *refusal = "a texture target's words";
    if (core_of(r)->texture_layout(&level, SGX535_TEXTURE_2D, layout.format, width, height, 1, 0,
                                   !place.twiddled) != SGX535_TEXTURE_OK ||
        (!place.twiddled && level.level_pitch[0] != place.stride))
        return -EOPNOTSUPP;
    int e = texture_words(cap, r, place.offset, &level, &nearest, &view, t, refusal);
    /* An A8 target's alpha is its read's one byte. */
    if (!e) {
        format_channels(c->fb.cbufs[0].format, t->form.swizzle);
        t->width = width;
        t->height = height;
    }
    return e;
}

int poulsback_context_slice_texture(struct pipe_resource *r, unsigned level,
                                    struct poulsback_fragment_texture *t,
                                    struct poulsback_texture_capture *cap, const char **refusal)
{
    const struct sgx535_texture_sampler sampler = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE},
        .min_filter = SGX535_FILTER_NEAREST,
        .mag_filter = SGX535_FILTER_NEAREST};
    const struct sgx535_texture_view view = {0, 0, 0};
    struct sgx535_texture_layout full, physical;
    memset(t, 0, sizeof(*t));
    if (r->target != PIPE_TEXTURE_3D)
        return stride_texture(cap, r, &sampler, t, refusal);
    *refusal = "a volume level's words";
    if (poulsback_resource_texture(r, &full) || level >= full.levels ||
        core_of(r)->texture_layout(&physical, SGX535_TEXTURE_3D, full.format,
                                   MAX2(full.width >> level, 1u), MAX2(full.height >> level, 1u),
                                   MAX2(full.depth >> level, 1u), 0, false) != SGX535_TEXTURE_OK)
        return -EOPNOTSUPP;
    int e = texture_words(cap, r, full.level_offset[level], &physical, &sampler, &view, t, refusal);
    if (!e) {
        t->width = physical.width;
        t->height = physical.height;
        t->depth = physical.depth;
    }
    return e;
}
static bool target_format(enum pipe_format format, uint8_t *out)
{
    switch (poulsback_texture_texel(format)) {
    case SGX535_TEXEL_B8G8R8A8_UNORM:
    case SGX535_TEXEL_B8G8R8X8_UNORM:
        *out = POULSBACK_FRAME_TARGET_B8G8R8A8;
        return true;
    case SGX535_TEXEL_B5G6R5_UNORM:
        *out = POULSBACK_FRAME_TARGET_R5G6B5;
        return true;
    case SGX535_TEXEL_B5G5R5A1_UNORM:
        *out = POULSBACK_FRAME_TARGET_A1R5G5B5;
        return true;
    case SGX535_TEXEL_B4G4R4A4_UNORM:
        *out = POULSBACK_FRAME_TARGET_A4R4G4B4;
        return true;
    case SGX535_TEXEL_U8:
        *out =
            format == PIPE_FORMAT_R8_UNORM ? POULSBACK_FRAME_TARGET_R8 : POULSBACK_FRAME_TARGET_A8;
        return format == PIPE_FORMAT_A8_UNORM || format == PIPE_FORMAT_R8_UNORM;
    case SGX535_TEXEL_U8U8:
        *out = POULSBACK_FRAME_TARGET_R8G8;
        return format == PIPE_FORMAT_R8G8_UNORM;
    default:
        return false;
    }
}
/* The frame's target in its image (poulsback_ws_render_submit_engine): a stride image whole, or a
 * level or face of the framebuffer's size of a texture in EMGD's layouts: a stride level in rows of
 * its pitch, or a twiddled level or face, square, a power of two; RGBA8, a 16-bit form or A8
 * (stride levels only), which the PBE packs. Below 16 only without depth. A mixed framebuffer
 * renders the top-left part. */
static int place_of(const struct poulsback_context *c, const struct pipe_framebuffer_state *fb,
                    struct poulsback_ws_target *out)
{
    const struct pipe_surface *s = &fb->cbufs[0];
    struct poulsback_resource_view view;
    struct poulsback_ws_target place = {0};
    const enum poulsback_mixed_framebuffer mixed = poulsback_surface_mixed(fb);
    place.mixed = mixed != POULSBACK_MIXED_NONE;
    place.mixed_pitch = mixed == POULSBACK_MIXED_AXES;
    if (s->texture && s->texture->target == PIPE_TEXTURE_3D) {
        /* the slice's staging image, of the framebuffer's size */
        const struct pipe_resource *r = s->texture;
        if (!poulsback_surface_slice_format(r->format) || !poulsback_surface_format(s) ||
            s->level > r->last_level || s->first_layer != s->last_layer ||
            s->first_layer >= u_minify(r->depth0, s->level) ||
            (!mixed && (fb->width != u_minify(r->width0, s->level) ||
                        fb->height != u_minify(r->height0, s->level))))
            return -EOPNOTSUPP;
        place.stride = (4u * fb->width + 127u) & ~127u;
        place.span = (uint64_t)place.stride * fb->height;
        *out = place;
        return 0;
    }
    if (!s->texture || s->first_layer != s->last_layer ||
        poulsback_resource_view_get(s->texture, s->level, s->first_layer, &view) ||
        view.planes != 1)
        return -EOPNOTSUPP;
    const bool laid_out = !poulsback_resource_texture(s->texture, NULL);
    /* a mixed framebuffer's area: the top-left part of its level (poulsback_surface_mixed) */
    if (!mixed && (fb->width != view.width || fb->height != view.height))
        return -EOPNOTSUPP;
    place.offset = view.offset;
    place.span = view.span;
    place.stride = view.pitch;
    if (!laid_out) {
        if (s->level || s->first_layer || s->last_layer)
            return -EOPNOTSUPP;
        /* An import's rows may be wider than its width's: a frame ends there under a depth of the
         * same pitch only, and the draws' own load samples none. A drawable over 2048 is drawn
         * through its stage, whose copies take any pitch. */
        if (view.width <= SGX535_TEXTURE_MAX_SIZE && view.height <= SGX535_TEXTURE_MAX_SIZE &&
            view.pitch != ((view.width * 4u + 127u) & ~127u))
            return -EOPNOTSUPP;
        *out = place;
        return 0;
    }
    if (!target_format((enum pipe_format)view.format, &place.format))
        return -EOPNOTSUPP;
    if (view.layout != SGX535_TEXTYPE_STRIDE) {
        /* A canonical BGRA8 level spanning one row has no y address bits;
         * its twiddle and the PBE's linear x addresses are identical. */
        const bool contiguous = view.layout == SGX535_TEXTYPE_2D &&
                                view.format == PIPE_FORMAT_B8G8R8A8_UNORM && !fb->zsbuf.texture &&
                                view.span == (uint64_t)view.width * 4u;
        if (contiguous && view.width != view.height) {
            place.stride = (view.width * 4u + 127u) & ~127u;
            *out = place;
            return 0;
        }
        if (sgx_frame_core_of(c->core)->lacks & SGX_FRAME_LACKS_LEVEL_PARTS &&
            (view.width < 16 || fb->width != view.width || fb->height != view.height))
            return -EOPNOTSUPP;
        /* FBADDR holds no low bits: a packed 16-bit cube face can start
         * between two words. */
        const bool small_colour =
            view.width && view.width <= 8 && view.height == view.width && !fb->zsbuf.texture &&
            !(view.offset & 3u) && view.format != PIPE_FORMAT_A8_UNORM &&
            view.format != PIPE_FORMAT_R8_UNORM && view.format != PIPE_FORMAT_R8G8_UNORM &&
            poulsback_scene_color_format(view.format) == PIPE_FORMAT_B8G8R8A8_UNORM;
        /* A padded cube face's frame covers its top-left part, except in a packed small level,
         * which the colour copy draws. */
        const bool padded = view.level_width != 0;
        const uint32_t level_width = padded ? view.level_width : view.width,
                       level_height = padded ? view.level_height : view.height;
        if (level_width != level_height ||
            (level_width < 16 &&
             (padded || (!small_colour && !poulsback_context_mipmap_target(c)))) ||
            (level_width & (level_width - 1)) || place.format >= POULSBACK_FRAME_TARGET_A8)
            return -EOPNOTSUPP;
        place.twiddled = true;
        if (mixed || padded) {
            place.level_width = level_width;
            place.level_height = level_height;
        }
    }
    *out = place;
    return 0;
}

int poulsback_context_target_place(const struct poulsback_context *c,
                                   struct poulsback_ws_target *out)
{
    if (poulsback_context_depth_only(c)) {
        if (!c->depth_only_sink || c->scene_target != c->depth_only_sink)
            return -EOPNOTSUPP;
        *out = (struct poulsback_ws_target){0};
        return 0;
    }
    return place_of(c, &c->fb, out);
}

/* Whether FB's one colour target is a level or face of a 2D or cube texture in EMGD's
 * twiddled layouts that has no target words (place_of) in a format whose one-level stride
 * image has them: a non-square or A8 level, or a small one place_of does not take. Its
 * frames draw into such an image of its format and the level's size (the context's
 * colour_copy), a mixed framebuffer into its top-left part. */
bool poulsback_context_copied_target(const struct poulsback_context *c,
                                     const struct pipe_framebuffer_state *fb)
{
    const struct pipe_surface *s = &fb->cbufs[0];
    struct poulsback_resource_view view;
    struct poulsback_ws_target place;
    return fb->nr_cbufs == 1 && s->texture && s->texture->target != PIPE_TEXTURE_3D &&
           !poulsback_resource_texture(s->texture, NULL) && s->first_layer == s->last_layer &&
           !poulsback_resource_view_get(s->texture, s->level, s->first_layer, &view) &&
           view.planes == 1 && view.layout != SGX535_TEXTYPE_STRIDE &&
           (poulsback_surface_mixed(fb) ||
            (fb->width == view.width && fb->height == view.height)) &&
           target_format((enum pipe_format)view.format, &place.format) && place_of(c, fb, &place);
}

/* Whether a draw into LAYER of LEVEL of R, without depth, has target words; where it has none the
 * CPU copies a blit instead. */
int poulsback_context_level_target(const struct poulsback_context *c, struct pipe_resource *r,
                                   unsigned level, unsigned layer)
{
    struct poulsback_resource_view view;
    struct pipe_framebuffer_state fb = {0};
    struct poulsback_ws_target place;
    if (r->target == PIPE_TEXTURE_3D) {
        if (level > r->last_level || !facts_of(r)->volume_slices)
            return -EOPNOTSUPP;
        view.width = u_minify(r->width0, level);
        view.height = u_minify(r->height0, level);
    } else if (poulsback_resource_view_get(r, level, layer, &view)) {
        return -EOPNOTSUPP;
    }
    fb.width = view.width;
    fb.height = view.height;
    fb.nr_cbufs = 1;
    fb.cbufs[0] = (struct pipe_surface){.texture = r,
                                        .format = r->format,
                                        .level = level,
                                        .first_layer = (uint16_t)layer,
                                        .last_layer = (uint16_t)layer};
    return place_of(c, &fb, &place);
}

/* A staged slice's writer is not on the canonical BO's fence. */
static int slice_ready(struct poulsback_context *c, struct pipe_resource *r)
{
    int ret;
    if (!r || (r->target != PIPE_TEXTURE_3D &&
               !((r->target == PIPE_TEXTURE_2D ||
                  (r->target == PIPE_TEXTURE_1D && r->format != PIPE_FORMAT_Z16_UNORM)) &&
                 r->last_level &&
                 (r->format == PIPE_FORMAT_Z16_UNORM || r->format == PIPE_FORMAT_Z24X8_UNORM ||
                  r->format == PIPE_FORMAT_Z24_UNORM_S8_UINT))))
        return 0;
    ret = poulsback_resource_slice_access(r, &c->base);
    if (ret != 1)
        return ret;
    ret = poulsback_context_flush_frame(c);
    if (ret)
        return ret;
    ret = poulsback_resource_slice_access(r, &c->base);
    return ret == 1 ? -EBUSY : ret;
}
/* Unit words kept while binding and image are the same; 1: derive them again. The image is acquired
 * and held per draw, so a mapped one still refuses. */
static int cached_image_hold(struct poulsback_texture_capture *cap, struct pipe_resource *r,
                             const struct poulsback_texture_kept *kept,
                             struct poulsback_fragment_texture *t, const char **refusal)
{
    struct poulsback_ws_image *image = NULL;
    uint64_t gen = 0, va = 0;
    uint32_t handle = 0;
    const int aq = !kept->shadow ? poulsback_resource_image_acquire(r, &image)
                   : kept->t.form.apron == SGX535_FS_APRON_COPY
                       ? poulsback_resource_apron_acquire(r, NULL, &gen, &image)
                   : kept->t.form.apron == SGX535_FS_APRON_CONTAINER
                       ? poulsback_resource_container_acquire(r, NULL, &gen, &image)
                       : poulsback_resource_pot_acquire(r, NULL, &gen, &image);
    /* texture_words names the refusal */
    if (aq == -EOPNOTSUPP || aq == -EBUSY || aq == -EAGAIN)
        return 1;
    if (aq)
        return aq;
    const bool same = kept->shadow ? (gen == kept->shadow_gen) : (image == kept->image);
    /* an image freed and another made at its address may take its handle: the words hold the
     * storage's GPU address, which must be the same too */
    if (!same || poulsback_ws_image_gpu(image, &handle, &va) || handle != kept->t.handle ||
        va != kept->va) {
        poulsback_ws_image_unref(image);
        return 1;
    }
    if (!capture_hold(cap, r, image, NULL, kept->shadow, kept->shadow_gen)) {
        poulsback_ws_image_unref(image);
        *refusal = "more textures than an operation holds";
        return -EOPNOTSUPP;
    }
    memcpy(t, &kept->t, poulsback_fragment_texture_bytes(&kept->t));
    return 0;
}
static int unit_cached(struct poulsback_context *c, uint32_t u, uint32_t binds, bool box,
                       struct poulsback_fragment_texture *t, const char **refusal,
                       struct poulsback_texture_capture *cap)
{
    struct poulsback_texture_unit *k = &c->texture_unit[u];
    if (!k->resource || k->binds != binds || k->kept.box != box)
        return 1;
    int e = slice_ready(c, k->resource);
    if (e)
        return e;
    if (!k->resource) /* it ended the frame, and with it words of a texture without its copy */
        return 1;
    return cached_image_hold(cap, k->resource, &k->kept, t, refusal);
}
static bool sampler_equal(const struct pipe_sampler_state *a, const struct pipe_sampler_state *b)
{
    if (a->wrap_s != b->wrap_s || a->wrap_t != b->wrap_t || a->wrap_r != b->wrap_r ||
        a->min_img_filter != b->min_img_filter || a->min_mip_filter != b->min_mip_filter ||
        a->mag_img_filter != b->mag_img_filter)
        return false;
    if (memcmp(&a->border_color, &b->border_color, sizeof(a->border_color)))
        return false;
    if (a->lod_bias != b->lod_bias || a->min_lod != b->min_lod || a->max_lod != b->max_lod ||
        a->max_anisotropy != b->max_anisotropy)
        return false;
    return a->compare_mode == b->compare_mode && a->compare_func == b->compare_func &&
           a->unnormalized_coords == b->unnormalized_coords &&
           a->border_color_is_integer == b->border_color_is_integer;
}
/* Fibonacci hashing: half as many textures as entries, made one after another, never collide. */
static uint32_t texture_cache_index(const struct pipe_resource *r)
{
    return (uint32_t)poulsback_resource_serial(r) * 0x9e3779b1u /
           (UINT32_MAX / POULSBACK_TEXTURE_CACHE_SIZE + 1u);
}
/* Whether E is of B's texture, view and sampler. */
static bool cache_entry_of(const struct poulsback_texture_cache_entry *e,
                           const struct poulsback_sampler_binding *b)
{
    return e->valid && e->key.resource == b->resource &&
           e->resource_serial == poulsback_resource_serial(b->resource) &&
           e->key.target == b->target && e->key.format == b->format &&
           e->key.first_level == b->first_level && e->key.last_level == b->last_level &&
           e->key.first_layer == b->first_layer && e->key.last_layer == b->last_layer &&
           !memcmp(e->key.swizzle, b->swizzle, sizeof(e->key.swizzle)) &&
           sampler_equal(&e->key.sampler, &b->sampler);
}
static int binding_cache_lookup(struct poulsback_context *c,
                                const struct poulsback_sampler_binding *b, bool box,
                                struct poulsback_fragment_texture *t, const char **refusal,
                                struct poulsback_texture_capture *cap)
{
    const struct poulsback_texture_cache_entry *e =
        &c->texture_cache[texture_cache_index(b->resource)];
    if (e->kept.box != box || !cache_entry_of(e, b))
        return 1;
    return cached_image_hold(cap, b->resource, &e->kept, t, refusal);
}
const struct poulsback_fragment_texture *
poulsback_context_container_kept(const struct poulsback_context *c,
                                 const struct poulsback_sampler_binding *b)
{
    if (!c->container_seen || !b->resource)
        return NULL;
    const struct poulsback_texture_cache_entry *e =
        &c->texture_cache[texture_cache_index(b->resource)];
    const struct poulsback_fragment_texture *t = &e->kept.t;
    /* no LOD clamp or bias, which the words of a read without USE would lack */
    return t->form.apron == SGX535_FS_APRON_CONTAINER && t->form.container_unit_lod == 3u &&
                   t->form.wrap[0] != SGX535_FS_WRAP_MIRRORED &&
                   t->form.wrap[1] != SGX535_FS_WRAP_MIRRORED && cache_entry_of(e, b)
               ? t
               : NULL;
}
bool poulsback_context_container_direct(struct poulsback_fragment_texture *t)
{
    if (t->form.apron != SGX535_FS_APRON_CONTAINER)
        return false;
    /* the words clamp each axis that USE would wrap */
    t->form.apron = SGX535_FS_APRON_NONE;
    t->form.container_unit_lod = 0;
    memset(t->form.wrap, SGX535_FS_WRAP_HW, sizeof(t->form.wrap));
    return true;
}
static uint32_t capture_find_colour(const struct poulsback_texture_capture *cap,
                                    const struct pipe_resource *r, uint32_t tex_handle,
                                    uint64_t *va)
{
    for (uint32_t i = 0; i < cap->count; i++) {
        uint32_t handle = 0;
        if (cap->resource[i] == r && cap->image[i] &&
            !poulsback_ws_image_gpu(cap->image[i], &handle, va) && handle == tex_handle)
            return i;
    }
    return cap->count;
}
static void kept_copy(struct poulsback_texture_kept *to, const struct poulsback_texture_kept *from)
{
    memcpy(to, from,
           offsetof(struct poulsback_texture_kept, t) + poulsback_fragment_texture_bytes(&from->t));
}
static void unit_take(struct poulsback_context *c, uint32_t u, uint32_t binds,
                      struct pipe_resource *r, const struct poulsback_texture_kept *kept)
{
    struct poulsback_texture_unit *k = &c->texture_unit[u];
    pipe_resource_reference(&k->resource, r);
    k->binds = binds;
    kept_copy(&k->kept, kept);
}
static void unit_keep(struct poulsback_context *c, uint32_t u, uint32_t binds, bool box,
                      const struct poulsback_sampler_binding *b,
                      const struct poulsback_fragment_texture *t,
                      const struct poulsback_texture_capture *cap)
{
    /* a depth read's words or refusal follow the frame's depth target and copy, which no key
     * holds: it is captured again at each draw */
    if (t->form.result == SGX535_FS_RESULT_D24S8 || t->form.result == SGX535_FS_RESULT_F32)
        return;
    uint64_t va = 0;
    const uint32_t i = capture_find_colour(cap, b->resource, t->handle, &va);
    if (i >= cap->count)
        return;
    const struct poulsback_texture_kept kept = {
        .shadow = cap->shadow[i],
        .box = box,
        .move_due = cap->move_due,
        .shadow_gen = cap->shadow_gen[i],
        .va = va,
        .image = cap->shadow[i] ? NULL : cap->image[i],
        .t = *t,
    };
    unit_take(c, u, binds, b->resource, &kept);
    c->container_seen |= t->form.apron == SGX535_FS_APRON_CONTAINER;
    c->texture_move_due |= kept.move_due;
    struct poulsback_texture_cache_entry *e = &c->texture_cache[texture_cache_index(b->resource)];
    e->valid = true;
    e->resource_serial = poulsback_resource_serial(b->resource);
    e->key = *b;
    kept_copy(&e->kept, &kept);
}
/* What the unit cannot do alone from vertex words is made in USE (sgx535_vertex_nir_texture). NULL,
 * or what the unit is instead of a texture the stage reads. */
static const char *vertex_texture_refusal(const struct poulsback_sampler_binding *b)
{
    struct sgx535_texture_layout layout;
    const bool cube = b->target == PIPE_TEXTURE_CUBE, volume = b->target == PIPE_TEXTURE_3D;
    const bool laid_out = b->resource && !poulsback_resource_texture(b->resource, &layout);
    const enum sgx535_texture_target want = cube     ? SGX535_TEXTURE_CUBE
                                            : volume ? SGX535_TEXTURE_3D
                                                     : SGX535_TEXTURE_2D;
    if ((b->target != PIPE_TEXTURE_2D && b->target != PIPE_TEXTURE_RECT &&
         b->target != PIPE_TEXTURE_1D && !cube && !volume) ||
        !b->resource || (laid_out && layout.target != want))
        return "a vertex texture other than a 1D, 2D, rectangle, cube or 3D one (an array)";
    return NULL;
}
/* NULL, or the first thing the captured read lacks for a vertex form (sgx535_vertex_sampler). */
static const char *vertex_form_refusal(const struct poulsback_fragment_texture *t,
                                       const struct pipe_sampler_state *s,
                                       enum pipe_texture_target target)
{
    const struct sgx535_fs_sampler *f = &t->form;
    /* a compare of a 1D, 2D or rectangle texture, bordered too (USE reads the border's depth):
     * no GLSL 1.20 or ARB program reaches a vertex compare of a cube */
    if (f->compare && (target == PIPE_TEXTURE_CUBE || target == PIPE_TEXTURE_3D))
        return "a vertex texture read that needs USE: a depth compare of a cube";
    if (f->result == SGX535_FS_RESULT_U16X4 && !f->decode_linear && !t->vertex_levels &&
        (s->min_img_filter != PIPE_TEX_FILTER_NEAREST ||
         s->mag_img_filter != PIPE_TEX_FILTER_NEAREST ||
         s->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR))
        return "a vertex texture read that needs USE: an sRGB view filtered by the unit outside "
               "the per-level form";
    /* (neither is made for a vertex unit: its LOD clamps are USE's, lod_use) */
    if (f->fractional_lod_clamp || f->padded_cube == SGX535_FS_PADDED_POT_CHAIN)
        return "a vertex texture read that needs USE: a fragment-only level choice";
    if (f->apron && f->apron != SGX535_FS_APRON_BIAS)
        return "a vertex texture read that needs USE: a texture copy with an apron";
    return NULL;
}
/* Whether GL (ES 2.0 3.7.7) reads a vertex LOD up to 0.5 as magnification, where the texture
 * unit's magnification ends at 0: min NEAREST_MIPMAP_*, mag LINEAR. */
static bool vertex_lod_cutoff(const struct pipe_sampler_state *s)
{
    return s->min_img_filter == PIPE_TEX_FILTER_NEAREST &&
           s->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
           s->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
}
/* What B's LOD clamps settle for every read, stated in B, so that no form asks at each read. A
 * lambda never past the cutoff magnifies and one always past it minifies. One that is always the
 * same whole level, or past the last, reads that level alone, and the view then starts there, as a
 * form counts texels by the size of the view's first level. */
static void settle_lod(struct poulsback_sampler_binding *b)
{
    struct pipe_sampler_state *s = &b->sampler;
    const float least = MIN2(s->min_lod, s->max_lod), cutoff = vertex_lod_cutoff(s) ? 0.5f : 0.0f,
                last = (float)(b->last_level - b->first_level),
                level = least >= last                                   ? last
                        : least == s->max_lod && floorf(least) == least ? least
                                                                        : 0.0f;
    if (s->max_lod <= cutoff) {
        s->min_img_filter = s->mag_img_filter;
        s->min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
    } else if (least > cutoff)
        s->mag_img_filter = s->min_img_filter;
    if (level < 1.0f || s->min_mip_filter == PIPE_TEX_MIPFILTER_NONE ||
        (b->target != PIPE_TEXTURE_2D && b->target != PIPE_TEXTURE_1D))
        return;
    b->first_level = b->last_level = b->first_level + (uint32_t)level;
    s->min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
    s->lod_bias = s->min_lod = s->max_lod = 0.0f;
}
/* Whether USE takes GL's lambda for a vertex read: under a bias, under a minimum LOD that leaves
 * more than one level or a fractional maximum inside the view, for the cutoff pair under any clamp,
 * and for a cube's levels under a minimum LOD of 1 or more; the words then have no bias or minimum
 * LOD and name the whole view. A minimum LOD would move the words' first level, from which the unit
 * counts an explicit LOD, and which has to be 0 in a cube's words. Not measured: whether a vertex
 * read's replace adds a word's bias. */
static bool vertex_lod_use(const struct poulsback_sampler_binding *b)
{
    const struct pipe_sampler_state *s = &b->sampler;
    const float last = (float)(b->last_level - b->first_level);
    const bool clamped =
        (s->min_lod > 0.0f && s->min_lod < last && s->min_lod < s->max_lod) ||
        (s->max_lod > 0.0f && s->max_lod < last && floorf(s->max_lod) != s->max_lod) ||
        (b->target == PIPE_TEXTURE_CUBE && last > 0.0f && s->min_lod >= 1.0f);
    return (s->min_mip_filter != PIPE_TEX_MIPFILTER_NONE ||
            s->min_img_filter != s->mag_img_filter) &&
           (s->lod_bias != 0.0f || clamped ||
            (vertex_lod_cutoff(s) && (s->min_lod > 0.0f || s->max_lod < last)));
}
void poulsback_context_texture_units_release(struct poulsback_context *c)
{
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        pipe_resource_reference(&c->texture_unit[u].resource, NULL);
}
static void kept_words_drop(struct poulsback_context *c)
{
    poulsback_context_texture_units_release(c);
    for (uint32_t i = 0; i < POULSBACK_TEXTURE_CACHE_SIZE; i++)
        c->texture_cache[i].valid = false;
}
int poulsback_context_textures_capture(struct poulsback_context *c, mesa_shader_stage stage,
                                       uint32_t mask, uint32_t box_units,
                                       struct poulsback_fragment_texture *t, const char **refusal,
                                       struct poulsback_texture_capture *cap)
{
    if (!mask)
        return 0;
    const uint32_t binds = poulsback_sampler_bank_binds(c->samplers);
    /* the cache is the fragment units' */
    const bool cached = stage == MESA_SHADER_FRAGMENT;
    const uint32_t layouts = p_atomic_read(&poulsback_resource_layouts);
    if (unlikely(c->texture_layouts != layouts)) {
        kept_words_drop(c);
        c->texture_layouts = layouts;
    }
    cap->no_memory = false;
    for (uint32_t left = mask; left; left &= left - 1u) {
        const uint32_t u = (uint32_t)__builtin_ctz(left);
        struct poulsback_sampler_binding b;
        int e;
        const bool box = cached && (box_units >> u & 1u);
        e = cached ? unit_cached(c, u, binds, box, &t[u], refusal, cap) : 1;
        if (e <= 0) {
            if (e)
                return e;
            continue;
        }
        if (cached) {
            pipe_resource_reference(&c->texture_unit[u].resource, NULL);
            c->texture_unit[u].kept.image = NULL;
            c->texture_unit[u].kept.shadow = false;
            c->texture_unit[u].kept.shadow_gen = 0;
        }
        e = cached ? poulsback_sampler_binding_peek(c->samplers, stage, u, &b)
                   : poulsback_sampler_binding(c->samplers, stage, u, &b);
        if (e) {
            *refusal = "a sampler unit without a state and view";
            return e == -ENOENT ? -EOPNOTSUPP : e;
        }
        e = slice_ready(c, b.resource);
        if (e) {
            if (!cached)
                pipe_resource_reference(&b.resource, NULL);
            return e;
        }
        if (cached) {
            e = binding_cache_lookup(c, &b, box, &t[u], refusal, cap);
            if (!e) {
                /* unit_keep would store the same again */
                unit_take(c, u, binds, b.resource,
                          &c->texture_cache[texture_cache_index(b.resource)].kept);
                continue;
            }
            if (e < 0)
                return e;
        }
        memset(&t[u], 0, sizeof(t[u]));
        cap->move_due = false;
        if (stage == MESA_SHADER_VERTEX)
            settle_lod(&b);
        const char *why = stage == MESA_SHADER_VERTEX ? vertex_texture_refusal(&b) : NULL;
        const bool lod_use = stage == MESA_SHADER_VERTEX && vertex_lod_use(&b);
        if (why) {
            *refusal = why;
            e = -EOPNOTSUPP;
        } else if (lod_use) { /* words without a bias or LOD clamp, over the whole view */
            struct poulsback_sampler_binding plain = b;
            plain.sampler.lod_bias = plain.sampler.min_lod = 0.0f;
            plain.sampler.max_lod = (float)(b.last_level - b.first_level);
            e = texture(c, stage, &plain, box, &t[u], refusal, cap);
        } else
            e = texture(c, stage, &b, box, &t[u], refusal, cap);
        if (!e && stage == MESA_SHADER_VERTEX) {
            if ((why = vertex_form_refusal(&t[u], &b.sampler, b.target))) {
                *refusal = why;
                e = -EOPNOTSUPP;
            } else {
                t[u].lod_cutoff = vertex_lod_cutoff(&b.sampler);
                t[u].lod_use = lod_use;
                /* GL's lambda in USE reads the sampler's own (a level choice's, lod_use's) */
                lod_state(&t[u], &b.sampler, c->base.screen);
                t[u].vertex_target = b.target == PIPE_TEXTURE_CUBE ? SGX535_VERTEX_TARGET_CUBE
                                     : b.target == PIPE_TEXTURE_3D ? SGX535_VERTEX_TARGET_3D
                                                                   : SGX535_VERTEX_TARGET_2D;
            }
        }
        if (!e && cached) {
            unit_keep(c, u, binds, box, &b, &t[u], cap);
            c->texture_no_memory |= cap->no_memory;
        }
        if (!cached)
            pipe_resource_reference(&b.resource, NULL);
        if (e)
            return e;
    }
    return 0;
}

bool poulsback_context_samples(const struct poulsback_context *c, const struct pipe_resource *r)
{
    for (uint32_t i = 0; r && i < c->frame_texture_count; i++)
        if (c->frame_texture[i] == r)
            return true;
    return false;
}

void poulsback_context_picture_ended(struct poulsback_context *c)
{
    /* A newly sampled texture cannot move until its second picture. */
    c->moves.pack = c->moves.pressure;
    c->moves.pressure = false;
    c->moves.picture++;
    c->moves.bytes = 0;
    c->picture_frames = 0;
    if (!c->texture_move_due)
        return;
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; u++)
        if (c->texture_unit[u].kept.move_due)
            pipe_resource_reference(&c->texture_unit[u].resource, NULL);
    for (uint32_t i = 0; i < POULSBACK_TEXTURE_CACHE_SIZE; i++)
        c->texture_cache[i].valid &= !c->texture_cache[i].kept.move_due;
    c->texture_move_due = false;
}

int poulsback_context_textures_release(struct poulsback_context *c)
{
    int e = 0;
    if (c->texture_no_memory) {
        kept_words_drop(c);
        c->texture_no_memory = false;
    }
    while (c->frame_texture_count) {
        uint32_t i = --c->frame_texture_count;
        int cleanup = c->frame_image[i] ? poulsback_ws_image_unref(c->frame_image[i])
                                        : poulsback_ws_depth_unref(c->frame_depth[i]);
        if (!e)
            e = cleanup;
        pipe_resource_reference(&c->frame_texture[i], NULL);
    }
    return e;
}

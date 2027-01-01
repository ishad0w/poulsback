// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_texture.h"
#include "poulsback_resource.h"
#include "sgx_frame_core.h"
#include "util/format/u_format.h"
#include "util/macros.h"
#include "util/u_math.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static const unsigned texture_hints =
    PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY | PIPE_RESOURCE_FLAG_MAP_UNSYNCHRONIZED;

enum sgx535_texel_format poulsback_texture_texel(enum pipe_format format)
{
    switch (format) {
    case PIPE_FORMAT_B8G8R8A8_UNORM:
    case PIPE_FORMAT_B8G8R8A8_SRGB: /* the UNORM twin, decoded by the sampler */
        return SGX535_TEXEL_B8G8R8A8_UNORM;
    case PIPE_FORMAT_B8G8R8X8_UNORM:
    case PIPE_FORMAT_B8G8R8X8_SRGB:
        return SGX535_TEXEL_B8G8R8X8_UNORM;
    case PIPE_FORMAT_B5G6R5_UNORM:
        return SGX535_TEXEL_B5G6R5_UNORM;
    case PIPE_FORMAT_B5G5R5X1_UNORM: /* the same storage, sampled and blended as opaque */
    case PIPE_FORMAT_B5G5R5A1_UNORM:
        return SGX535_TEXEL_B5G5R5A1_UNORM;
    case PIPE_FORMAT_B4G4R4A4_UNORM:
        return SGX535_TEXEL_B4G4R4A4_UNORM;
    case PIPE_FORMAT_L8_UNORM:
    case PIPE_FORMAT_A8_UNORM:
    case PIPE_FORMAT_I8_UNORM:
    case PIPE_FORMAT_R8_UNORM:
        return SGX535_TEXEL_U8;
    case PIPE_FORMAT_L8A8_UNORM:
    case PIPE_FORMAT_R8G8_UNORM:
        return SGX535_TEXEL_U8U8;
    case PIPE_FORMAT_DXT1_RGB: /* the view's channels make its alpha one */
    case PIPE_FORMAT_DXT1_RGBA:
    case PIPE_FORMAT_DXT1_SRGB:
    case PIPE_FORMAT_DXT1_SRGBA:
        return SGX535_TEXEL_DXT1;
    case PIPE_FORMAT_DXT3_RGBA:
    case PIPE_FORMAT_DXT3_SRGBA:
        return SGX535_TEXEL_DXT3;
    case PIPE_FORMAT_DXT5_RGBA:
    case PIPE_FORMAT_DXT5_SRGBA:
        return SGX535_TEXEL_DXT5;
    case PIPE_FORMAT_R16G16B16A16_FLOAT:
        return SGX535_TEXEL_R16G16B16A16_FLOAT;
    case PIPE_FORMAT_R32G32B32A32_FLOAT:
        return SGX535_TEXEL_R32G32B32A32_FLOAT;
    default:
        return SGX535_TEXEL_NONE;
    }
}

const struct poulsback_texture_facts *poulsback_texture_facts(enum sgx_use_core core)
{
    static const struct poulsback_texture_facts facts[SGX_USE_CORES] = {
        [SGX_USE_SGX535] = {.rows_two_filters = true,
                            .srgb = true,
                            .volume_slices = true,
                            .drawn_squares = true,
                            .any_block_order = true},
        [SGX_USE_SGX545] = {.any_size = true, .any_pitch = true}};
    return &facts[core];
}

static uint32_t minify(uint32_t size, unsigned level)
{
    return size >> level ? size >> level : 1u;
}

static uint32_t poulsback_texture_image_format(enum pipe_format format)
{
    switch (format) {
    case PIPE_FORMAT_B8G8R8A8_UNORM:
        return POULSBACK_IMAGE_FORMAT_ARGB8888;
    case PIPE_FORMAT_B8G8R8X8_UNORM:
        return POULSBACK_IMAGE_FORMAT_XRGB8888;
    default:
        return 0;
    }
}
bool poulsback_texture_wide_depth(const struct pipe_resource *t)
{
    return t->target == PIPE_TEXTURE_2D && t->bind == PIPE_BIND_DEPTH_STENCIL &&
           (t->width0 > 2048 || t->height0 > 2048) && t->width0 <= POULSBACK_2D_MAX_WIDTH_32BPP &&
           t->height0 <= POULSBACK_2D_MAX_DIM;
}
bool poulsback_texture_depth_capture(const struct pipe_resource *t,
                                     struct poulsback_depth_capture_description *out)
{
    uint32_t format;
    const unsigned allowed = PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW;
    if (!t || !poulsback_texture_flat(t->target) || !t->width0 || !t->height0 ||
        (t->target == PIPE_TEXTURE_1D && t->height0 != 1) ||
        ((t->width0 > 2048 || t->height0 > 2048) && !poulsback_texture_wide_depth(t)) ||
        t->depth0 != 1 || t->array_size != 1 || t->last_level || t->nr_samples > 1 ||
        t->nr_storage_samples > 1 || t->nr_sparse_levels || t->compression_rate ||
        (t->flags & ~texture_hints) || t->next || t->usage != PIPE_USAGE_DEFAULT || !t->bind ||
        (t->bind & ~allowed))
        return false;
    if (t->format == PIPE_FORMAT_Z16_UNORM)
        format = POULSBACK_DEPTH_CAPTURE_D16;
    else if (t->format == PIPE_FORMAT_Z24_UNORM_S8_UINT)
        format = POULSBACK_DEPTH_CAPTURE_D24S8;
    else if (t->format == PIPE_FORMAT_Z24X8_UNORM)
        format = POULSBACK_DEPTH_CAPTURE_D24X8;
    else
        return false;
    *out = (struct poulsback_depth_capture_description){format, t->width0, t->height0};
    return true;
}
bool poulsback_texture_one_level(const struct pipe_resource *t)
{
    return t->width0 && t->height0 && t->depth0 == 1 && t->array_size == 1 && !t->last_level &&
           t->nr_samples <= 1 && t->nr_storage_samples <= 1 && !t->nr_sparse_levels &&
           !t->compression_rate && !(t->flags & ~texture_hints);
}
bool poulsback_texture_linear_layout(const struct pipe_resource *t, uint32_t stride,
                                     struct poulsback_ws_layout *out)
{
    uint64_t row;
    /* CUSTOM is our Mesa patch's mark on a Wayland window's image, never a format capability. */
    const unsigned allowed = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SHARED | PIPE_BIND_LINEAR |
                             PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SAMPLER_VIEW |
                             PIPE_BIND_CUSTOM;
    if (!t || !poulsback_texture_flat(t->target) || !poulsback_texture_image_format(t->format) ||
        !poulsback_texture_one_level(t) || (t->bind & ~allowed) || t->next)
        return false;
    row = ((uint64_t)t->width0 * 4u + 127u) & ~UINT64_C(127);
    const bool given = stride != 0;
    if (!stride) {
        if (row > UINT32_MAX)
            return false;
        stride = (uint32_t)row;
    }
    if ((stride & 127u) || (uint64_t)t->width0 * 4u > stride ||
        (uint64_t)stride * t->height0 > POULSBACK_IMAGE_MAX_BYTES)
        return false;
    /* The wide stage draws an image past 2048, and its 2D copies take rows of at most
     * POULSBACK_2D_MAX_STRIDE bytes and 4095 of them. An import keeps its own pitch; the stage
     * refuses to bind one it cannot copy (poulsback_context_wide_bind). */
    if (!given && (t->width0 > 2048 || t->height0 > 2048) &&
        (stride > POULSBACK_2D_MAX_STRIDE || t->height0 > POULSBACK_2D_MAX_DIM))
        return false;
    *out = (struct poulsback_ws_layout){
        t->width0, t->height0, stride, poulsback_texture_image_format(t->format), 0, 0};
    return true;
}

/* Mesa's DRI3 loader keeps a window's own, flippable modifier list only when the driver names
 * LINEAR here. YUV formats are lowered into planes and sampled as external images. */
void poulsback_texture_query_modifiers(struct pipe_screen *screen, enum pipe_format format, int max,
                                       uint64_t *modifiers, unsigned int *external_only, int *count)
{
    (void)screen;
    const bool yuv = util_format_is_yuv(format);
    *count = format == PIPE_FORMAT_B8G8R8X8_UNORM || format == PIPE_FORMAT_B8G8R8A8_UNORM ||
             format == PIPE_FORMAT_R8_UNORM || format == PIPE_FORMAT_R8G8_UNORM || yuv;
    if (*count && max > 0) {
        modifiers[0] = POULSBACK_IMAGE_MOD_LINEAR;
        if (external_only)
            external_only[0] = yuv;
    }
}
bool poulsback_texture_import_rgb16(enum pipe_format format)
{
    return format == PIPE_FORMAT_B5G6R5_UNORM || format == PIPE_FORMAT_B5G5R5A1_UNORM ||
           format == PIPE_FORMAT_B4G4R4A4_UNORM;
}
/* Mesa asks this before it imports a dma-buf, so it takes more than the list above: a 16-bit form
 * named there would make a window of it one with modifiers. */
bool poulsback_texture_modifier_supported(struct pipe_screen *screen, uint64_t modifier,
                                          enum pipe_format format, bool *external_only)
{
    uint64_t linear;
    unsigned external = 0;
    int count;
    poulsback_texture_query_modifiers(screen, format, 1, &linear, &external, &count);
    if (external_only)
        *external_only = count && external;
    return modifier == POULSBACK_IMAGE_MOD_LINEAR &&
           (count || poulsback_texture_import_rgb16(format));
}
int poulsback_texture_view(const struct sgx535_texture_layout *texture,
                           const struct poulsback_image_info *linear, enum pipe_format format,
                           uint64_t storage_bytes, unsigned level, unsigned layer,
                           struct poulsback_resource_view *out)
{
    struct poulsback_resource_view view = {0};
    int ret = -EINVAL;
    view.format = format;
    if (texture) {
        const struct sgx535_texture_layout *t = texture;
        /* a 3D slice is no render target */
        if (t->target == SGX535_TEXTURE_3D) {
            ret = -EOPNOTSUPP;
            return ret;
        }
        if (level >= t->levels || layer >= t->faces)
            return ret;
        /* a padded cube's face lies in the stored level's top-left corner */
        view.width = minify(t->logical_width, level);
        view.height = minify(t->logical_height, level);
        if (t->logical_width != t->width) {
            view.level_width = minify(t->width, level);
            view.level_height = minify(t->height, level);
        }
        view.pitch = t->level_pitch[level];
        view.layout = t->type;
        view.planes = t->planes;
        view.plane_bytes = t->plane_bytes;
        view.offset = sgx535_texture_offset(t, 0, layer, level);
        view.span = t->level_bytes[level];
    } else {
        if (level || layer)
            return ret;
        view.width = linear->width;
        view.height = linear->height;
        view.pitch = linear->stride;
        view.layout = SGX535_TEXTYPE_STRIDE;
        view.planes = 1;
        view.span = (uint64_t)view.pitch * view.height;
    }
    if (view.offset > storage_bytes || !view.span ||
        view.span + (view.planes - 1u) * view.plane_bytes > storage_bytes - view.offset) {
        ret = -EPROTO;
        return ret;
    }
    *out = view;
    return 0;
}

/* Above 512 a side, what the CPU writes or reads there costs more than the unit's wrap and filter
 * save. A small 32-bit one is drawn in short frames, which load rows without a quad. */
bool poulsback_texture_drawn_square(enum sgx_use_core core, const struct pipe_resource *t)
{
    unsigned least;
    switch (t->format) {
    case PIPE_FORMAT_B8G8R8A8_UNORM:
    case PIPE_FORMAT_B8G8R8X8_UNORM:
        least = 128;
        break;
    case PIPE_FORMAT_B5G6R5_UNORM:
    case PIPE_FORMAT_B4G4R4A4_UNORM:
    case PIPE_FORMAT_B5G5R5A1_UNORM:
    case PIPE_FORMAT_B5G5R5X1_UNORM:
        least = 32;
        break;
    default:
        return false;
    }
    return poulsback_texture_facts(core)->drawn_squares && t->target == PIPE_TEXTURE_2D &&
           !t->last_level && t->usage == PIPE_USAGE_DEFAULT &&
           t->bind == (PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW) &&
           (t->flags & PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY) && t->width0 == t->height0 &&
           t->width0 >= least && t->width0 <= 512 && util_is_power_of_two_nonzero(t->width0);
}

bool poulsback_texture_layout(enum sgx_use_core core, const struct pipe_resource *t,
                              struct sgx535_texture_layout *out)
{
    const struct sgx_frame_core *const frame = sgx_frame_core_of(core);
    /* Depth chains keep Gallium's packed low-24-bit words, so they take the BGRA8 stride layout.
     * The one-level depth template checks the rest. */
    if ((t->format == PIPE_FORMAT_Z24X8_UNORM || t->format == PIPE_FORMAT_Z16_UNORM ||
         t->format == PIPE_FORMAT_Z24_UNORM_S8_UINT) &&
        t->last_level) {
        struct pipe_resource one = *t;
        struct poulsback_depth_capture_description depth;
        one.last_level = 0;
        return t->target != PIPE_TEXTURE_RECT && !t->nr_samples && !t->nr_storage_samples &&
               (t->bind & PIPE_BIND_SAMPLER_VIEW) &&
               poulsback_texture_depth_capture(&one, &depth) &&
               frame->texture_layout(out, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM, t->width0,
                                     t->height0, 1, t->last_level, true) == SGX535_TEXTURE_OK;
    }
    const unsigned allowed = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
    const enum sgx535_texel_format format = poulsback_texture_texel(t->format);
    enum sgx535_texture_target target;
    switch (t->target) {
    case PIPE_TEXTURE_RECT:
    case PIPE_TEXTURE_2D:
    case PIPE_TEXTURE_1D: /* read at t 1/2 (nir_lower_tex's lower_1d) */
        target = SGX535_TEXTURE_2D;
        break;
    case PIPE_TEXTURE_CUBE:
        target = SGX535_TEXTURE_CUBE;
        break;
    case PIPE_TEXTURE_3D:
        target = SGX535_TEXTURE_3D;
        break;
    default:
        return false;
    }
    /* The PBE writes MONO8 and MONO16 to stride rows only, so a render target of one level is a
     * stride level. st binds RENDER_TARGET to every renderable texture, and a stride chain cannot
     * be sampled across its levels, so a chain stays twiddled and a draw into its level takes the
     * frame's fallback. */
    const bool mono_target =
        target == SGX535_TEXTURE_2D && !t->last_level && (t->bind & PIPE_BIND_RENDER_TARGET) &&
        (t->format == PIPE_FORMAT_R8_UNORM || t->format == PIPE_FORMAT_R8G8_UNORM);
    if (!format || !(t->bind & (mono_target ? PIPE_BIND_RENDER_TARGET : PIPE_BIND_SAMPLER_VIEW)) ||
        (t->bind & ~allowed) || (t->flags & ~texture_hints) || t->nr_samples > 1 ||
        t->nr_storage_samples > 1 || t->nr_sparse_levels || t->compression_rate || t->next ||
        t->array_size != (target == SGX535_TEXTURE_CUBE ? 6u : 1u) ||
        (target != SGX535_TEXTURE_3D && t->depth0 != 1) ||
        (t->target == PIPE_TEXTURE_RECT && t->last_level) ||
        (target == SGX535_TEXTURE_2D && !t->last_level &&
         (t->format == PIPE_FORMAT_B8G8R8A8_UNORM || t->format == PIPE_FORMAT_B8G8R8X8_UNORM)))
        return false;
    /* DXT with a side not a power of two: decoded stride levels, or a cube decoded into a
     * padded one, where the core has no levels of that size */
    if (!poulsback_texture_facts(core)->any_size && target != SGX535_TEXTURE_3D &&
        util_format_is_compressed(t->format) && !(t->bind & PIPE_BIND_RENDER_TARGET) &&
        sgx535_texture_layout_encoded(out, target, format, t->width0, t->height0, t->last_level) ==
            SGX535_TEXTURE_OK)
        return true;
    /* the PBE writes stride rows at any size */
    return frame->texture_layout(
               out, target, format, t->width0, t->height0, t->depth0, t->last_level,
               mono_target || (target == SGX535_TEXTURE_2D && !t->last_level &&
                               (t->bind & PIPE_BIND_RENDER_TARGET))) == SGX535_TEXTURE_OK;
}

bool poulsback_texture_storage_bytes(const struct sgx535_texture_layout *layout, uint32_t *out)
{
    const uint64_t bytes = ((uint64_t)layout->size + 127u) & ~UINT64_C(127);
    if (!layout->size || bytes > POULSBACK_IMAGE_MAX_BYTES)
        return false;
    *out = (uint32_t)bytes;
    return true;
}

bool poulsback_texture_box_valid(const struct sgx535_texture_layout *layout, unsigned level,
                                 const struct pipe_box *box)
{
    uint32_t layers;
    if (!box || level >= layout->levels || box->x < 0 || box->y < 0 || box->z < 0 ||
        box->width <= 0 || box->height <= 0 || box->depth <= 0)
        return false;
    layers =
        layout->target == SGX535_TEXTURE_3D ? minify(layout->logical_depth, level) : layout->faces;
    return (uint64_t)(unsigned)box->x + (uint64_t)(unsigned)box->width <=
               minify(layout->logical_width, level) &&
           (uint64_t)(unsigned)box->y + (uint64_t)(unsigned)box->height <=
               minify(layout->logical_height, level) &&
           (uint64_t)(unsigned)box->z + (uint64_t)(unsigned)box->depth <= layers;
}

static struct sgx535_texture_box texture_box(const struct pipe_box *b)
{
    return (struct sgx535_texture_box){(uint32_t)b->x,     (uint32_t)b->y,      (uint32_t)b->z,
                                       (uint32_t)b->width, (uint32_t)b->height, (uint32_t)b->depth};
}

/* A box on an encoded level's blocks: whole blocks, or up to the level's edge. */
static bool encoded_box(const struct sgx535_texture_layout *layout, unsigned level,
                        const struct sgx535_texture_box *b, uint32_t *pitch, uint32_t *offset)
{
    const uint32_t w = minify(layout->logical_width, level),
                   h = minify(layout->logical_height, level);
    if ((b->x | b->y) % 4u || (b->width % 4u && b->x + b->width != w) ||
        (b->height % 4u && b->y + b->height != h) || b->z + b->depth > layout->faces)
        return false;
    *pitch = (w + 3u) / 4u * layout->encoded_block_bytes;
    *offset = layout->encoded_offset[level] + b->z * layout->encoded_face_bytes +
              b->y / 4u * *pitch + b->x / 4u * layout->encoded_block_bytes;
    return true;
}

/* Writes box B's blocks to LAYOUT's storage and their decoded texels to the level. */
static bool encoded_write(const struct sgx535_texture_layout *layout, void *storage, unsigned level,
                          const struct sgx535_texture_box *b, const uint8_t *src, unsigned stride,
                          uintptr_t layer_stride)
{
    const uint32_t nx = (b->width + 3u) / 4u, ny = (b->height + 3u) / 4u,
                   row = nx * layout->encoded_block_bytes, pitch = nx * 16u;
    /* an RGB view's channels make its alpha one */
    const enum pipe_format format = layout->encoded == SGX535_TEXEL_DXT1   ? PIPE_FORMAT_DXT1_RGBA
                                    : layout->encoded == SGX535_TEXEL_DXT3 ? PIPE_FORMAT_DXT3_RGBA
                                                                           : PIPE_FORMAT_DXT5_RGBA;
    uint32_t level_pitch, offset;
    uint8_t *texels;
    bool ok = true;
    if (!encoded_box(layout, level, b, &level_pitch, &offset) || stride < row)
        return false;
    texels = malloc((size_t)pitch * ny * 4u);
    if (!texels)
        return false;
    for (uint32_t z = 0; ok && z < b->depth; z++) {
        const uint8_t *face = src + (size_t)z * layer_stride;
        struct sgx535_texture_box one = *b;
        one.z = b->z + z, one.depth = 1;
        util_format_unpack_rgba_8unorm_rect(format, texels, pitch, face, stride, nx * 4u, ny * 4u);
        for (uint32_t y = 0; y < ny; y++)
            memcpy((uint8_t *)storage + offset + z * layout->encoded_face_bytes + y * level_pitch,
                   face + (size_t)y * stride, row);
        ok = sgx535_texture_upload(layout, storage, level, &one, layout->format, texels, pitch,
                                   pitch * ny * 4u) == SGX535_TEXTURE_OK;
    }
    free(texels);
    return ok;
}

void *poulsback_texture_staging(const struct sgx535_texture_layout *layout, const void *storage,
                                unsigned level, const struct pipe_box *box, bool read,
                                unsigned *stride, uintptr_t *layer_stride, void *reuse,
                                size_t reuse_bytes)
{
    const struct sgx535_texture_box b = texture_box(box);
    const uint32_t block = layout->encoded ? 4u : layout->block,
                   row = layout->encoded ? (b.width + 3u) / 4u * layout->encoded_block_bytes
                                         : (b.width + block - 1u) / block * layout->element_bytes *
                                               layout->planes,
                   rows = (b.height + block - 1u) / block;
    uint32_t pitch, offset;
    uint8_t *p;
    if (layout->encoded && !encoded_box(layout, level, &b, &pitch, &offset))
        return NULL;
    const size_t bytes = (size_t)row * rows * b.depth;
    p = bytes && bytes <= reuse_bytes ? reuse : malloc(bytes);
    if (!p)
        return NULL;
    *stride = row;
    *layer_stride = (uintptr_t)row * rows;
    if (layout->encoded) {
        for (uint32_t z = 0; read && z < b.depth; z++)
            for (uint32_t y = 0; y < rows; y++)
                memcpy(p + *layer_stride * z + (size_t)y * row,
                       (const uint8_t *)storage + offset + z * layout->encoded_face_bytes +
                           y * pitch,
                       row);
        return p;
    }
    if (read && sgx535_texture_readback(layout, storage, level, &b, layout->format, p, row,
                                        (uint32_t)*layer_stride) != SGX535_TEXTURE_OK) {
        if (p != reuse)
            free(p);
        return NULL;
    }
    return p;
}

void *poulsback_texture_rows(const struct sgx535_texture_layout *layout, void *storage,
                             unsigned level, const struct pipe_box *box, unsigned *stride)
{
    if (layout->type != SGX535_TEXTYPE_STRIDE || layout->planes > 1u || layout->encoded ||
        layout->format == SGX535_TEXEL_R8G8B8A8_UNORM ||
        layout->format == SGX535_TEXEL_B8G8R8X8_UNORM)
        return NULL;
    *stride = layout->level_pitch[level];
    return (uint8_t *)storage + sgx535_texture_offset(layout, 0, 0, level) +
           (size_t)(unsigned)box->y * *stride + (size_t)(unsigned)box->x * layout->element_bytes;
}

void poulsback_texture_order_blocks(enum sgx_use_core core, enum pipe_format format,
                                    uint8_t *blocks, size_t bytes)
{
    if (poulsback_texture_facts(core)->any_block_order ||
        (format != PIPE_FORMAT_DXT3_RGBA && format != PIPE_FORMAT_DXT5_RGBA))
        return;
    /* the alpha, then two end colours and 16 indices */
    for (uint8_t *at = blocks + 8; at < blocks + bytes; at += 16) {
        uint32_t word[2];
        memcpy(word, at, 8);
        const uint32_t first = word[0] & 0xffffu, second = word[0] >> 16;
        if (first < second) { /* 0 and 1 change places, and so do 2 and 3 */
            word[0] = first << 16 | second;
            word[1] ^= 0x55555555u;
        } else if (first == second && word[1] & word[1] >> 1 & 0x55555555u) {
            word[1] = 0; /* one colour, which index 3 would not read */
        } else {
            continue;
        }
        memcpy(at, word, 8);
    }
}

bool poulsback_texture_write(const struct sgx535_texture_layout *layout, void *storage,
                             unsigned level, const struct pipe_box *box, const void *src,
                             unsigned stride, uintptr_t layer_stride)
{
    const struct sgx535_texture_box b = texture_box(box);
    if (layout->encoded)
        return encoded_write(layout, storage, level, &b, src, stride, layer_stride);
    return layer_stride <= UINT32_MAX &&
           sgx535_texture_upload(layout, storage, level, &b, layout->format, src, stride,
                                 (uint32_t)layer_stride) == SGX535_TEXTURE_OK;
}

/* The shifts and widths of a format's channels in its little-endian element, lowest first; returns
 * their number, 0 for a format the filter does not take. */
static unsigned channels(enum sgx535_texel_format format, uint8_t shift[4], uint8_t bits[4])
{
    unsigned widths, count = 0, at = 0; /* a nibble per channel, the lowest first */
    switch (format) {
    case SGX535_TEXEL_B8G8R8A8_UNORM:
    case SGX535_TEXEL_B8G8R8X8_UNORM:
        widths = 0x8888u;
        break;
    case SGX535_TEXEL_U8:
        widths = 0x8u;
        break;
    case SGX535_TEXEL_U8U8:
        widths = 0x88u;
        break;
    case SGX535_TEXEL_B5G6R5_UNORM:
        widths = 0x565u;
        break;
    case SGX535_TEXEL_B5G5R5A1_UNORM:
        widths = 0x1555u;
        break;
    case SGX535_TEXEL_B4G4R4A4_UNORM:
        widths = 0x4444u;
        break;
    default:
        return 0;
    }
    for (; widths; widths >>= 4, count++) {
        shift[count] = (uint8_t)at, bits[count] = (uint8_t)(widths & 15u);
        at += widths & 15u;
    }
    return count;
}

bool poulsback_texture_filters(const struct sgx535_texture_layout *layout)
{
    uint8_t shift[4], bits[4];
    return channels(layout->format, shift, bits) != 0;
}

/* An element of N bytes, its coordinates clamped to the level. */
static uint32_t element(const uint8_t *p, uint32_t w, uint32_t h, uint32_t d, unsigned n,
                        uint32_t x, uint32_t y, uint32_t z)
{
    uint32_t v = 0;
    x = x < w ? x : w - 1, y = y < h ? y : h - 1, z = z < d ? z : d - 1;
    p += (((size_t)z * h + y) * w + x) * n;
    for (unsigned k = 0; k < n; k++)
        v |= (uint32_t)p[k] << (8u * k);
    return v;
}

/* A level's element offsets per axis. Each table repeats its last entry, so that the footprint 2i,
 * 2i + 1 on an axis of size 1 is the one element twice. */
struct mip_axes {
    uint32_t x[SGX535_TEXTURE_MAX_SIZE + 1], y[SGX535_TEXTURE_MAX_SIZE + 1],
        z[SGX535_TEXTURE_MAX_SIZE_3D + 1];
};

static bool mip_axes(const struct sgx535_texture_layout *layout, unsigned level, uint32_t w,
                     uint32_t h, uint32_t d, struct mip_axes *a)
{
    if (!sgx535_texture_axes(layout, level, a->x, a->y, a->z))
        return false;
    a->x[w] = a->x[w - 1], a->y[h] = a->y[h - 1], a->z[d] = a->z[d - 1];
    return true;
}

/* The box filter on whole elements: the even channels in one lane and the odd ones, shifted down,
 * in the other, so each channel's sum has room below the next. KEEP: the bits taken from the
 * destination (stencil). SET: the bits stored as one (an X channel). */
struct mip_filter {
    uint32_t even, odd, round_even, round_odd, keep, set;
    unsigned odd_shift, log2n;
};

static ALWAYS_INLINE uint32_t mip_load(const uint8_t *p, unsigned bytes)
{
    uint16_t v16;
    uint32_t v32;
    if (bytes == 1)
        return *p;
    if (bytes == 2)
        return memcpy(&v16, p, 2), v16;
    return memcpy(&v32, p, 4), v32;
}

static ALWAYS_INLINE void mip_store(uint8_t *p, unsigned bytes, uint32_t v)
{
    const uint16_t v16 = (uint16_t)v;
    if (bytes == 1)
        *p = (uint8_t)v;
    else if (bytes == 2)
        memcpy(p, &v16, 2);
    else
        memcpy(p, &v, 4);
}

static ALWAYS_INLINE void mip_add(const struct mip_filter *f, const uint8_t *row, uint32_t a,
                                  uint32_t b, unsigned bytes, bool depth16, uint32_t *even,
                                  uint32_t *odd)
{
    uint32_t u = mip_load(row + a, bytes), v = mip_load(row + b, bytes);
    if (depth16)
        u = z16_of_z24(u & Z24_MAX), v = z16_of_z24(v & Z24_MAX);
    *even += (u & f->even) + (v & f->even);
    *odd += (u >> f->odd_shift & f->odd) + (v >> f->odd_shift & f->odd);
}

/* One level's work: NW x NH elements of layers or slices Z0 to Z1. */
struct mip_step {
    const uint8_t *src;
    const struct mip_axes *s, *d;
    uint8_t *dst;
    uint32_t nw, nh, z0, z1;
};

/* BYTES, VOLUME and DEPTH16 are constant in each caller, so each form's loop is straight. DEPTH16
 * averages 24-bit depth as 16-bit values. */
static ALWAYS_INLINE void mip_level(const struct mip_filter filter, unsigned bytes, bool volume,
                                    bool depth16, const struct mip_step step)
{
    /* copies: stores into DST do not reload them */
    const struct mip_filter *f = &filter;
    const struct mip_axes *s = step.s, *d = step.d;
    for (uint32_t z = step.z0; z <= step.z1; z++) {
        const uint8_t *z0 = step.src + s->z[volume ? 2 * z : z],
                      *z1 = step.src + s->z[volume ? 2 * z + 1 : z];
        for (uint32_t y = 0; y < step.nh; y++) {
            const uint32_t y0 = s->y[2 * y], y1 = s->y[2 * y + 1];
            uint8_t *q = step.dst + d->z[z] + d->y[y];
            for (uint32_t x = 0; x < step.nw; x++) {
                const uint32_t a = s->x[2 * x], b = s->x[2 * x + 1];
                uint32_t even = f->round_even, odd = f->round_odd, v;
                mip_add(f, z0 + y0, a, b, bytes, depth16, &even, &odd);
                mip_add(f, z0 + y1, a, b, bytes, depth16, &even, &odd);
                if (volume) {
                    mip_add(f, z1 + y0, a, b, bytes, depth16, &even, &odd);
                    mip_add(f, z1 + y1, a, b, bytes, depth16, &even, &odd);
                }
                v = (even >> f->log2n & f->even) | (odd >> f->log2n & f->odd) << f->odd_shift;
                if (depth16)
                    v = z24_of_z16((uint16_t)v);
                if (f->keep)
                    v |= mip_load(q + d->x[x], bytes) & f->keep;
                mip_store(q + d->x[x], bytes, v | f->set);
            }
        }
    }
}

int poulsback_texture_mipmap(const struct sgx535_texture_layout *layout, void *storage,
                             unsigned base, unsigned last, unsigned first_layer,
                             unsigned last_layer, unsigned depth_bits)
{
    const bool volume = layout->target == SGX535_TEXTURE_3D;
    const unsigned bytes = layout->element_bytes;
    uint8_t shift[4] = {0}, bits[4] = {24};
    const unsigned count = depth_bits ? 1u : channels(layout->format, shift, bits);
    struct mip_filter f = {.log2n = volume ? 3u : 2u,
                           .keep = depth_bits == 32 ? 0xff000000u : 0u,
                           .set = layout->format == SGX535_TEXEL_B8G8R8X8_UNORM ? 0xff000000u : 0u,
                           .odd_shift = shift[1]};
    uint32_t w = minify(layout->logical_width, base), h = minify(layout->logical_height, base);
    uint32_t d = volume ? minify(layout->logical_depth, base) : layout->faces;
    const struct pipe_box box = {.width = (int)w,
                                 .height = (int)h,
                                 .z = (int16_t)(volume ? 0 : first_layer),
                                 .depth = (int16_t)(volume ? d : last_layer - first_layer + 1u)};
    struct mip_axes *axes, *s, *a;
    if (last >= layout->levels || base > last || first_layer > last_layer || !count ||
        (depth_bits && (bytes != 4 || volume)) || !poulsback_texture_box_valid(layout, base, &box))
        return -EINVAL;
    if (depth_bits == 16)
        bits[0] = 16;
    for (unsigned c = 0; c < count; c++) {
        const uint32_t half = 1u << f.log2n >> 1, mask = (1u << bits[c]) - 1u;
        if (c & 1)
            f.odd |= mask << (shift[c] - shift[1]), f.round_odd += half << (shift[c] - shift[1]);
        else
            f.even |= mask << shift[c], f.round_even += half << shift[c];
    }
    axes = malloc(2 * sizeof(*axes));
    if (!axes)
        return -ENOMEM;
    s = axes, a = axes + 1;
    if (!mip_axes(layout, base, w, h, d, s)) {
        free(axes);
        return -EINVAL;
    }
    for (unsigned level = base + 1; level <= last; level++) {
        const uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        const uint32_t nd = volume && d > 1 ? d / 2 : d;
        const struct mip_step step = {.src = (const uint8_t *)storage +
                                             layout->level_offset[level - 1],
                                      .s = s,
                                      .d = a,
                                      .dst = (uint8_t *)storage + layout->level_offset[level],
                                      .nw = nw,
                                      .nh = nh,
                                      .z0 = volume ? 0 : first_layer,
                                      .z1 = volume ? nd - 1 : last_layer};
        struct mip_axes *t;
        if (!mip_axes(layout, level, nw, nh, nd, a)) {
            free(axes);
            return -EINVAL;
        }
        if (depth_bits == 16)
            mip_level(f, 4, false, true, step);
        else if (bytes == 4 && volume)
            mip_level(f, 4, true, false, step);
        else if (bytes == 4 && !depth_bits) /* RGBA8's lanes as constants */
            mip_level((struct mip_filter){0x00ff00ffu, 0x00ff00ffu, 0x00020002u, 0x00020002u, 0,
                                          f.set, 8, 2},
                      4, false, false, step);
        else if (bytes == 4)
            mip_level(f, 4, false, false, step);
        else if (bytes == 2)
            mip_level(f, 2, volume, false, step);
        else
            mip_level(f, 1, volume, false, step);
        t = s, s = a, a = t, w = nw, h = nh, d = nd;
    }
    free(axes);
    return 0;
}

static unsigned resample_channels(enum sgx535_texel_format format, uint8_t shift[4],
                                  uint8_t bits[4])
{
    return channels(format == SGX535_TEXEL_R8G8B8A8_UNORM ? SGX535_TEXEL_B8G8R8A8_UNORM : format,
                    shift, bits);
}

static void store_element(uint8_t *p, uint32_t w, unsigned n, uint32_t x, uint32_t y, uint32_t v)
{
    uint8_t *dst = p + ((size_t)y * w + x) * n;
    for (unsigned k = 0; k < n; k++)
        dst[k] = (uint8_t)(v >> (k * 8u));
}

struct axis_map {
    uint32_t *i0;
    uint32_t *i1;
    uint8_t *w1;
};

static void axis_free(struct axis_map *m)
{
    free(m->i0);
    free(m->i1);
    free(m->w1);
    *m = (struct axis_map){0};
}

static bool axis_build(uint32_t s, uint32_t d, struct axis_map *m)
{
    m->i0 = malloc((size_t)d * sizeof(*m->i0));
    m->i1 = malloc((size_t)d * sizeof(*m->i1));
    m->w1 = malloc((size_t)d * sizeof(*m->w1));
    if (!m->i0 || !m->i1 || !m->w1) {
        axis_free(m);
        return false;
    }
    const int64_t max_num = s > 1u ? (int64_t)2u * (int64_t)d * (int64_t)(s - 1u) : 0;
    for (uint32_t i = 0; i < d; i++) {
        if (s <= 1u) {
            m->i0[i] = m->i1[i] = 0u;
            m->w1[i] = 0u;
            continue;
        }
        int64_t num = (int64_t)(2u * i + 1u) * (int64_t)s - (int64_t)d;
        num = num < 0 ? 0 : num > max_num ? max_num : num;
        const uint64_t pos = ((uint64_t)num * 128u + d / 2u) / d;
        const uint32_t idx = (uint32_t)(pos >> 8);
        m->i0[i] = idx;
        m->i1[i] = idx + 1u < s ? idx + 1u : s - 1u;
        m->w1[i] = (uint8_t)(pos & 255u);
    }
    return true;
}

int poulsback_texture_pot_level(const struct sgx535_texture_layout *src_layout,
                                const void *src_storage, unsigned src_level,
                                const struct sgx535_texture_layout *dst_layout, unsigned dst_level,
                                bool container, void **out_pixels, uint32_t *out_stride)
{
    if (!src_layout || !src_storage || !dst_layout || !out_pixels || !out_stride ||
        src_layout->target != SGX535_TEXTURE_2D || dst_layout->target != SGX535_TEXTURE_2D ||
        src_layout->format != dst_layout->format || src_layout->depth != 1u ||
        dst_layout->depth != 1u || dst_layout->encoded != SGX535_TEXEL_NONE ||
        src_level >= src_layout->levels || dst_level >= dst_layout->levels ||
        src_layout->element_bytes < 1u || src_layout->element_bytes > 4u ||
        dst_layout->element_bytes != src_layout->element_bytes)
        return -EINVAL;
    *out_pixels = NULL;
    *out_stride = 0;

    uint8_t shift[4] = {0}, bits[4] = {0};
    const unsigned count = container ? 0u : resample_channels(src_layout->format, shift, bits);
    if (!container && !count)
        return -EOPNOTSUPP;

    const unsigned bytes = src_layout->element_bytes;
    const uint32_t sw = minify(src_layout->width, src_level);
    const uint32_t sh = minify(src_layout->height, src_level);
    const uint32_t dw = minify(dst_layout->width, dst_level);
    const uint32_t dh = minify(dst_layout->height, dst_level);

    const struct pipe_box src_box = {.width = (int)sw, .height = (int)sh, .depth = 1};
    /* a DXT chain's levels are its decoded texels, the blocks lie behind them */
    struct sgx535_texture_layout texels = *src_layout;
    texels.encoded = SGX535_TEXEL_NONE;
    unsigned src_stride = 0;
    uintptr_t src_layer = 0;
    uint8_t *src = poulsback_texture_staging(&texels, src_storage, src_level, &src_box, true,
                                             &src_stride, &src_layer, NULL, 0);
    if (!src)
        return -ENOMEM;

    int ret = -ENOMEM;
    uint8_t *dst = malloc((size_t)dw * dh * bytes);
    struct axis_map ax = {0}, ay = {0};
    if (!dst)
        goto out;
    if (container) {
        for (uint32_t y = 0; y < dh; y++) {
            const uint8_t *row = src + (size_t)(y < sh ? y : sh - 1u) * src_stride;
            for (uint32_t x = 0; x < dw; x++)
                store_element(dst, dw, bytes, x, y,
                              element(row, sw, 1u, 1u, bytes, x < sw ? x : sw - 1u, 0u, 0u));
        }
    } else {
        if (!axis_build(sw, dw, &ax) || !axis_build(sh, dh, &ay))
            goto out;
        for (uint32_t y = 0; y < dh; y++) {
            const uint8_t *rows[2] = {src + (size_t)ay.i0[y] * src_stride,
                                      src + (size_t)ay.i1[y] * src_stride};
            const uint32_t wy[2] = {256u - ay.w1[y], ay.w1[y]};
            for (uint32_t x = 0; x < dw; x++) {
                const uint32_t wx[2] = {256u - ax.w1[x], ax.w1[x]};
                uint32_t tap[4], w[4];
                for (unsigned ky = 0; ky < 2u; ky++) {
                    for (unsigned kx = 0; kx < 2u; kx++) {
                        const uint32_t sx = kx ? ax.i1[x] : ax.i0[x];
                        tap[ky * 2u + kx] = element(rows[ky], sw, 1u, 1u, bytes, sx, 0u, 0u);
                        w[ky * 2u + kx] = wx[kx] * wy[ky];
                    }
                }
                uint32_t packed = 0;
                for (unsigned c = 0; c < count; c++) {
                    const uint32_t mask = (1u << bits[c]) - 1u;
                    uint32_t sum = 0;
                    for (unsigned k = 0; k < 4u; k++)
                        sum += ((tap[k] >> shift[c]) & mask) * w[k];
                    packed |= (((sum + 32768u) >> 16) & mask) << shift[c];
                }
                store_element(dst, dw, bytes, x, y, packed);
            }
        }
    }

    *out_pixels = dst;
    *out_stride = dw * bytes;
    dst = NULL;
    ret = 0;
out:
    axis_free(&ay);
    axis_free(&ax);
    free(dst);
    free(src);
    return ret;
}

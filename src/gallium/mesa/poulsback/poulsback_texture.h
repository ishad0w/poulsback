// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_TEXTURE_H
#define POULSBACK_TEXTURE_H

#include "pipe/p_state.h"
#include "poulsback_image.h"
#include "sgx535_texture_layout.h"
#include "sgx535_use_encode.h"
#include <stdbool.h>
#include <stdint.h>

#define Z24_MAX 16777215u
/* z24 = round(z16 * 16777215 / 65535) and z16 = round(z24 * 65535 / 16777215), without a 64-bit
 * division per pixel (the CPU is an i686). As 16777215 / 65535 = 256 + 1 / 257, z24 = z16 * 256 +
 * round(z16 / 257); the way back finds its quotient by comparison. */
static inline uint32_t z24_of_z16(uint16_t z16)
{
    return ((uint32_t)z16 << 8) + (2u * z16 + 257u) / 514u;
}
static inline uint16_t z16_of_z24(uint32_t z24)
{
    const uint32_t hi = z24 >> 8;
    const int n = (int)((z24 & 255u) * 257u + 32896u) - (int)hi;
    return (uint16_t)(hi + (n >= 65793) - (n < 0));
}
/* A float depth as 24 bits, rounded, and back. Every 24-bit value comes back as it was. */
static inline uint32_t z24_of_float(float z)
{
    return !(z > 0.0f) ? 0 : z >= 1.0f ? Z24_MAX : (uint32_t)((double)z * Z24_MAX + 0.5);
}
static inline float float_of_z24(uint32_t z24)
{
    return (float)((double)z24 / Z24_MAX);
}

/* What the texture unit of a core does itself. Where it does not, USE or a copy does it. */
struct poulsback_texture_facts {
    /* A texture of any size has levels, faces and slices, and the unit repeats, mirrors and picks
     * levels in it. False: of power-of-two sides alone, and another is stored in rows, padded or
     * decoded. */
    bool any_size;
    bool any_pitch;        /* rows of any pitch are read in place */
    bool rows_two_filters; /* rows can have a minification and another magnification filter */
    bool srgb;             /* the unit decodes sRGB */
    bool volume_slices;    /* the jobs that write a slice of a volume know its order */
    bool drawn_squares;    /* poulsback_texture_drawn_square has any */
    /* A DXT3 or DXT5 block has four colours in either order of its end colours. False: only with the
     * larger one first. */
    bool any_block_order;
};
const struct poulsback_texture_facts *poulsback_texture_facts(enum sgx_use_core core);

/* Textures in EMGD's layouts (docs/hardware/3d.md#texture-memory): a mipmapped 2D texture, a cube
 * map or a 3D texture is stored as sgx535_texture_layout says, all its levels and faces in one
 * image that holds bytes only. A 2D B8G8R8A8 or B8G8R8X8 texture of one level stays a stride image,
 * which the frame also renders into, but for a square that it has drawn into
 * (poulsback_texture_drawn_square). CPU only: no Gallium context or GPU state. */

/* A target stored as one 2D image: st normalizes a rectangle's coordinates, and a 1D texture has
 * height 1. */
static inline bool poulsback_texture_flat(enum pipe_texture_target target)
{
    return target == PIPE_TEXTURE_2D || target == PIPE_TEXTURE_RECT || target == PIPE_TEXTURE_1D;
}
/* The stored form of a sampled format, SGX535_TEXEL_NONE for one without: EMGD's RGBA8 (sRGB as its
 * UNORM twin, the sampler decoding it), RGBA4, RGB5_A1 and RGB565 (which the PBE packs into as
 * render targets), L8, A8 and I8 as U8 and LA8 as U88 (the hardware's channel replication), and
 * DXT1, DXT3 and DXT5 (twiddled only: a power-of-two size; a cube of one level), and RGBA16F and
 * RGBA32F in two or four planes. R8 and R8G8 are U8 and U88. DXT of another size is stored decoded
 * (sgx535_texture_layout_encoded). */
enum sgx535_texel_format poulsback_texture_texel(enum pipe_format format);

struct poulsback_resource_view;
struct poulsback_depth_capture_description;

/* A window's depth attachment over 2048 on an axis, at most 4064 wide and 4095 high: it has no
 * planes of its own, as the wide stage draws with its own
 * (docs/internals/mesa/frames.md#wide-window-stage). */
bool poulsback_texture_wide_depth(const struct pipe_resource *t);
bool poulsback_texture_depth_capture(const struct pipe_resource *t,
                                     struct poulsback_depth_capture_description *out);
/* A single-sampled 2D level and layer, with texturing hints only. */
bool poulsback_texture_one_level(const struct pipe_resource *t);
bool poulsback_texture_linear_layout(const struct pipe_resource *t, uint32_t stride,
                                     struct poulsback_ws_layout *out);
/* LINEAR is the only modifier. */
struct pipe_screen;
void poulsback_texture_query_modifiers(struct pipe_screen *, enum pipe_format, int max, uint64_t *,
                                       unsigned int *, int *);
/* The 16-bit RGB forms whose dma-buf imports as a sampled texture. */
bool poulsback_texture_import_rgb16(enum pipe_format);
bool poulsback_texture_modifier_supported(struct pipe_screen *, uint64_t, enum pipe_format, bool *);
int poulsback_texture_view(const struct sgx535_texture_layout *texture,
                           const struct poulsback_image_info *linear, enum pipe_format format,
                           uint64_t storage_bytes, unsigned level, unsigned layer,
                           struct poulsback_resource_view *out);

/* Whether T, a square colour texture of one level, is twiddled from the first time on that the chip
 * draws into it (poulsback_resource_target, docs/internals/mesa/resources.md#drawn-squares): the 3D
 * core writes it in place, and the texture unit wraps and filters what it wrote. */
bool poulsback_texture_drawn_square(enum sgx_use_core core, const struct pipe_resource *t);

/* The layout of a sampled texture, or of a one-level R8 or R8G8 render target. FALSE for another
 * use or format, and for a B8G8R8A8 or B8G8R8X8 2D texture of one level, which is an image. A
 * render target of one 2D level has a stride layout. The rest is as CORE stores it. */
bool poulsback_texture_layout(enum sgx_use_core core, const struct pipe_resource *t,
                              struct sgx535_texture_layout *out);

/* The layout's size rounded up to 128 bytes; FALSE above POULSBACK_IMAGE_MAX_BYTES. */
bool poulsback_texture_storage_bytes(const struct sgx535_texture_layout *layout, uint32_t *out);

/* z and depth are cube faces or 3D slices. */
bool poulsback_texture_box_valid(const struct sgx535_texture_layout *layout, unsigned level,
                                 const struct pipe_box *box);

/* A linear copy of BOX for a transfer, read from STORAGE when READ, in rows of the box's width
 * (DXT: rows of blocks). It is REUSE when that has room, else a new allocation; NULL without
 * memory. */
void *poulsback_texture_staging(const struct sgx535_texture_layout *layout, const void *storage,
                                unsigned level, const struct pipe_box *box, bool read,
                                unsigned *stride, uintptr_t *layer_stride, void *reuse,
                                size_t reuse_bytes);

/* BOX's first texel in STORAGE when a transfer can use the layout's own rows, *STRIDE bytes apart:
 * linear, of one plane and in the format's own bytes. NULL otherwise. */
void *poulsback_texture_rows(const struct sgx535_texture_layout *layout, void *storage,
                             unsigned level, const struct pipe_box *box, unsigned *stride);

/* Puts BYTES of FORMAT's blocks into the order that CORE's unit reads right, before they are stored:
 * DXT3 and DXT5 where it lacks any_block_order. The colours stay the same, the bytes do not. */
void poulsback_texture_order_blocks(enum sgx_use_core core, enum pipe_format format,
                                    uint8_t *blocks, size_t bytes);

/* Writes linear rows into BOX; FALSE when the layout refuses the box. */
bool poulsback_texture_write(const struct sgx535_texture_layout *layout, void *storage,
                             unsigned level, const struct pipe_box *box, const void *src,
                             unsigned stride, uintptr_t layer_stride);

/* Whether poulsback_texture_mipmap can average the layout's format. */
bool poulsback_texture_filters(const struct sgx535_texture_layout *layout);

/* Makes levels BASE + 1 to LAST, each from the one above by a 2 x 2 (3D: 2 x 2 x 2) box filter, in
 * the faces or the 2D layer from FIRST_LAYER to LAST_LAYER. DEPTH_BITS: 16 or 24 averages depth at
 * that precision, 32 averages 24-bit depth and keeps the level's stencil, 0 filters colour. */
int poulsback_texture_mipmap(const struct sgx535_texture_layout *layout, void *storage,
                             unsigned base, unsigned last, unsigned first_layer,
                             unsigned last_layer, unsigned depth_bits);

/* A level of an NPOT chain made into a level of its POT shadow, in a new linear buffer that the
 * caller frees: resampled, or with CONTAINER copied unscaled into the top-left corner, its last
 * column and row repeated into the rest. Reads of a container scale their coordinates by N/P
 * (poulsback_resource_container_acquire). */
int poulsback_texture_pot_level(const struct sgx535_texture_layout *src_layout,
                                const void *src_storage, unsigned src_level,
                                const struct sgx535_texture_layout *dst_layout, unsigned dst_level,
                                bool container, void **out_pixels, uint32_t *out_stride);

#endif

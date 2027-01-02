// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef SGX_TEXTURE_LAYOUT_H
#define SGX_TEXTURE_LAYOUT_H

#include <stdbool.h>
#include <stdint.h>

/* SGX535 texture memory as EMGD stores it (docs/hardware/3d.md#texture-memory): where each level,
 * face and plane lives, and the conversion of linear texel rows into it and back. Little-endian
 * (x86) memory.
 *
 * Twiddled (POT 2D, cube, 3D): element bits interleave y, x, z from the lowest bit, an axis
 * dropping out when its bits run out, so a non-square level is min(w, h) squares along the long
 * axis. An element is a texel, or a 4x4 block for DXT. Stride (NPOT 2D, or on request): rows padded
 * to 32 texels. Levels follow each other with no padding; a mipmapped texture stores the whole
 * chain down to 1x1 (EMGD allocates it whatever the uploaded levels). Cube faces follow in GL order
 * (+X, -X, +Y, -Y, +Z, -Z), each with all its levels. RGBA16F and RGBA32F are split into 2 or 4
 * planes, each a complete texture of one F1616 or F32 element, 64-byte aligned.
 *
 * An SGX545 has the same levels, faces, planes and rows, but twiddles only the inside of a tile: a
 * level is rows of square tiles, their side the level's least side (a volume's depth counts, too)
 * rounded up to a power of two, at most 16 texels, and is padded to whole tiles. So any size has
 * levels, faces and slices, and nothing is padded to a power of two. The step from face to face is a
 * multiple of 4 bytes there, which a small chain of 1- or 2-byte texels is not; a single level of
 * 1x1 has its faces one texel apart. */

#define SGX_TEXTURE_MAX_LEVELS 12u /* 2048 down to 1 */
#define SGX_TEXTURE_MAX_SIZE 2048u /* 2D and cube */
#define SGX_TEXTURE_MAX_SIZE_3D 256u

enum sgx_texture_status { SGX_TEXTURE_OK = 0, SGX_TEXTURE_INVALID };

enum sgx_texture_target { SGX_TEXTURE_2D, SGX_TEXTURE_CUBE, SGX_TEXTURE_3D };

/* Texel data an upload takes or a readback writes, named as Gallium's formats
 * (component order from the lowest bit for packed formats, from the lowest
 * byte otherwise). sRGB formats use their UNORM twin; L8, A8, I8 and R8 are
 * U8, L8A8 and R8G8 are U8U8. */
enum sgx_texel_format {
    SGX_TEXEL_NONE = 0,
    SGX_TEXEL_R8G8B8A8_UNORM,
    SGX_TEXEL_B8G8R8A8_UNORM,
    SGX_TEXEL_B8G8R8X8_UNORM,
    SGX_TEXEL_B5G6R5_UNORM,
    SGX_TEXEL_B4G4R4A4_UNORM,
    SGX_TEXEL_B5G5R5A1_UNORM,
    SGX_TEXEL_U8,
    SGX_TEXEL_U8U8,
    SGX_TEXEL_R16G16B16A16_FLOAT,
    SGX_TEXEL_R32G32B32A32_FLOAT,
    SGX_TEXEL_R32_FLOAT, /* an SGX545's depth */
    SGX_TEXEL_DXT1,
    SGX_TEXEL_DXT3,
    SGX_TEXEL_DXT5,
    SGX_TEXEL_FORMAT_COUNT
};

/* DOUTT1 TEXTYPE (31:29) and TEXFORMAT (28:24) of the stored form. */
enum sgx_texture_type {
    SGX_TEXTYPE_2D = 0,
    SGX_TEXTYPE_3D = 1,
    SGX_TEXTYPE_CEM = 2,
    SGX_TEXTYPE_STRIDE = 3
};
/* An SGX545's rows, whose pitch the words hold; a layout has SGX_TEXTYPE_STRIDE. */
#define SGX545_TEXTYPE_ROWS 6u

enum sgx_texture_hw_format {
    SGX_TEXFORMAT_U8 = 0,
    SGX_TEXFORMAT_A4R4G4B4 = 2,
    SGX_TEXFORMAT_A1R5G5B5 = 4,
    SGX_TEXFORMAT_R5G6B5 = 5,
    SGX_TEXFORMAT_U88 = 7,
    SGX_TEXFORMAT_U16 = 9,
    SGX_TEXFORMAT_B8G8R8A8 = 12,
    SGX_TEXFORMAT_F1616 = 17,
    SGX_TEXFORMAT_F32 = 18,
    SGX535_TEXFORMAT_DXT1 = 20,
    SGX535_TEXFORMAT_DXT3 = 21, /* by elimination: EMGD used 20 for DXT1, 22 for DXT5 */
    SGX535_TEXFORMAT_DXT5 = 22
};

/* An SGX545's numbers where they are others; the high bit names its second bank of formats. */
enum sgx545_texture_hw_format {
    SGX545_TEXFORMAT_BANK = 32,
    SGX545_TEXFORMAT_DXT1 = SGX545_TEXFORMAT_BANK + 8,
    SGX545_TEXFORMAT_DXT3 = SGX545_TEXFORMAT_BANK + 9,
    SGX545_TEXFORMAT_DXT5 = SGX545_TEXFORMAT_BANK + 10
};

struct sgx_texture_layout {
    enum sgx_texture_target target;
    enum sgx_texel_format format;
    enum sgx_texture_type type;
    uint32_t tile;       /* the largest side of an SGX545's tiles in texels; 0 on an SGX535 */
    uint8_t hw_format;   /* enum sgx_texture_hw_format, enum sgx545_texture_hw_format */
    bool chan_replicate; /* DOUTT0 CHANREPLICATE: U8 and U88 */
    /* A stride surface whose row pitch (level_pitch[0]) is not the implicit one: its words carry
     * the pitch (DOUTT0 STRIDE). */
    bool explicit_pitch;
    uint32_t width; /* level 0, texels, as stored: a power of two for a cube or volume */
    uint32_t height;
    /* The size the texture is addressed by: below width and height only for a padded cube or
     * volume. */
    uint32_t logical_width;
    uint32_t logical_height;
    uint32_t depth;                                /* stored 3D slices, else 1 */
    uint32_t logical_depth;                        /* addressed 3D slices, else 1 */
    uint32_t levels;                               /* 1, or the whole chain */
    uint32_t faces;                                /* 6 for a cube, else 1 */
    uint32_t planes;                               /* 1, 2 (RGBA16F) or 4 (RGBA32F) */
    uint32_t block;                                /* texels per element side: 4 for DXT, else 1 */
    uint32_t element_bytes;                        /* one plane's element */
    uint32_t level_offset[SGX_TEXTURE_MAX_LEVELS]; /* within a face */
    uint32_t level_bytes[SGX_TEXTURE_MAX_LEVELS];
    uint32_t level_pitch[SGX_TEXTURE_MAX_LEVELS]; /* stride row bytes, 0 when twiddled */
    uint32_t face_bytes;  /* the cube face step: a face's levels (2048-byte aligned
                           * for a mipmapped cube above 8x8, above 16x16 at 1 byte;
                           * below, an SGX545's is 4-byte aligned) */
    uint32_t plane_bytes; /* the plane step */
    uint32_t size;        /* bytes of storage */
    /* An encoded texture: FORMAT's levels hold these DXT blocks decoded, the blocks kept after them
     * for CPU reads and partial writes. */
    enum sgx_texel_format encoded; /* SGX_TEXEL_NONE otherwise */
    uint32_t encoded_block_bytes;
    uint32_t encoded_offset[SGX_TEXTURE_MAX_LEVELS]; /* face 0's */
    uint32_t encoded_face_bytes;                     /* the blocks' face step */
};

/* A region of one level: x, y in texels; z and depth in slices (3D) or faces
 * (cube, GL order), as Gallium's pipe_box. It lies inside the level's logical
 * size. DXT regions start on a block and end on a block or the level's edge. */
struct sgx_texture_box {
    uint32_t x, y, z;
    uint32_t width, height, depth;
};

/* The layout of a texture: last_level 0 stores one level, any other the whole chain. A 2D texture
 * is stride when stride is set or when a side is not a power of two.
 *
 * A cube of one plane and no compression whose side N is not a power of two is a padded cube: the
 * stored cube of the next power of two P (width and height P; the texture unit's size field holds
 * log2 only), its logical level l (N >> l, at least 1) in the top-left corner of stored level l (P
 * >> l). A single-plane uncompressed NPOT volume pads each dimension independently. Transfers
 * address the logical level, twiddle against the stored one and never write the texels around it.
 *
 * Refused: sizes above the limits, a compressed or multi-plane NPOT cube or volume
 * (sgx535_texture_layout_encoded takes a DXT cube), stride DXT. */
enum sgx_texture_status sgx535_texture_layout_init(struct sgx_texture_layout *layout,
                                                   enum sgx_texture_target target,
                                                   enum sgx_texel_format format, uint32_t width,
                                                   uint32_t height, uint32_t depth,
                                                   uint32_t last_level, bool stride);

/* An encoded layout: a DXT FORMAT texture with a side not a power of two, 2D or a cube.
 * No known form samples its blocks (DXT is twiddled by block on power-of-two sides), so its levels
 * are RGBA8 ones, stride levels for 2D and a padded cube's for a cube, which the CPU fills from the
 * blocks (logical size, kept after them face by face). Refused: other formats and targets,
 * power-of-two sizes. */
enum sgx_texture_status sgx535_texture_layout_encoded(struct sgx_texture_layout *layout,
                                                      enum sgx_texture_target target,
                                                      enum sgx_texel_format format, uint32_t width,
                                                      uint32_t height, uint32_t last_level);

/* A one-level 2D stride layout of one plane at a given row PITCH in bytes, as a foreign buffer (a
 * decoded video plane) stores it: level_pitch[0] = PITCH and size = PITCH x height, unrounded. A
 * pitch equal to the implicit one (width padded to 32 texels) gives the implicit form's words. Any
 * other is an explicit pitch (the texture stride extension of SGX535 rev 121: DOUTT0 STRIDE): a
 * multiple of 4 bytes, at least a row of texels, at most 16 KiB and at most 8192 texels (the TAG's
 * pixel limit). Refused: formats of several planes or blocks, and sizes above the limits. */
enum sgx_texture_status sgx535_texture_layout_pitched(struct sgx_texture_layout *layout,
                                                      enum sgx_texel_format format, uint32_t width,
                                                      uint32_t height, uint32_t pitch);

/* The same for an SGX545. Its layouts are never padded (the logical size is the stored one), and it
 * samples DXT blocks at any size, so it needs no encoded layout. Refused: sizes above the limits, a
 * cube with unlike sides, rows of DXT blocks. A pitch may be up to 32 KiB. */
enum sgx_texture_status sgx545_texture_layout_init(struct sgx_texture_layout *layout,
                                                   enum sgx_texture_target target,
                                                   enum sgx_texel_format format, uint32_t width,
                                                   uint32_t height, uint32_t depth,
                                                   uint32_t last_level, bool stride);
enum sgx_texture_status sgx545_texture_layout_pitched(struct sgx_texture_layout *layout,
                                                      enum sgx_texel_format format, uint32_t width,
                                                      uint32_t height, uint32_t pitch);

/* Byte offset of a surface (DOUTT2 = storage address + offset): plane, cube
 * face (0 otherwise) and level. */
uint32_t sgx_texture_offset(const struct sgx_texture_layout *layout, uint32_t plane, uint32_t face,
                            uint32_t level);

/* The byte offsets of a whole level's elements from its first one
 * (sgx_texture_offset), per axis: tx[x] below its logical width, ty[y]
 * below its logical height, tz[z] below its logical depth (3D) or its faces;
 * element (x, y, z) is at their sum. False for a level the layout lacks or a
 * DXT layout. */
bool sgx_texture_axes(const struct sgx_texture_layout *layout, uint32_t level, uint32_t *tx,
                      uint32_t *ty, uint32_t *tz);

/* Writes box of level from linear src rows (src_stride bytes apart; slices or
 * faces src_layer_stride apart; DXT rows are block rows) into storage
 * (layout->size bytes). src_format must have the layout's stored format; X
 * channels are stored as 255. Bytes outside the box are untouched. */
enum sgx_texture_status sgx_texture_upload(const struct sgx_texture_layout *layout, void *storage,
                                           uint32_t level, const struct sgx_texture_box *box,
                                           enum sgx_texel_format src_format, const void *src,
                                           uint32_t src_stride, uint32_t src_layer_stride);

/* Reads box of level into linear dst rows, in any format with the layout's
 * stored format (the exact inverse of an upload); other formats refuse. */
enum sgx_texture_status sgx_texture_readback(const struct sgx_texture_layout *layout,
                                             const void *storage, uint32_t level,
                                             const struct sgx_texture_box *box,
                                             enum sgx_texel_format dst_format, void *dst,
                                             uint32_t dst_stride, uint32_t dst_layer_stride);

#endif

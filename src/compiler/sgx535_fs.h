// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The fragment backend's scalar IR and its programs (docs/internals/compiler/fragment.md). Each
 * instruction is a value later ones name by index. Per-pixel conditions are values, 1.0 or 0.0, for
 * SEL and KILL; IF and loops need conditions uniform per task, except in the per-pixel loops
 * fs_flow.c admits. A value that crosses a loop iteration or an IF's merge goes through VAR stores
 * and loads. */
#ifndef POULSBACK_SGX535_FS_H
#define POULSBACK_SGX535_FS_H
#include "sgx535_loop_budget.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_use_encode.h"
#include <stdbool.h>

#define SGX535_FS_MAX_INSTRUCTIONS 2048u
/* 2,047 instructions, so that every BR displacement in a body fits. */
#define SGX535_FS_MAX_WORDS 4094u
#define SGX535_FS_MAX_VARYINGS 10u /* TC0-9 */
#define SGX535_FS_MAX_SAMPLERS 16u
#define SGX535_FS_MAX_VARS 64u
#define SGX535_FS_MAX_CONSTANTS 128u /* SA words, sa0 included */
/* The constant buffer dwords a program reads: its own uniforms, of which GL allows half as many,
 * and behind them the state that st/mesa adds. A draw's copy has as many words, arrays included. */
#define SGX535_FS_UNIFORM_DWORDS 8192u
#define SGX535_FS_MAX_STRIDE_LEVELS 12u /* of a 2048-sided chain */
#define SGX535_FS_MAX_CUBE_LEVELS 11u   /* of a padded cube's chain (2047-sided) */
#define SGX535_FS_MAX_VOLUME_LEVELS 8u  /* of a padded volume's chain (128 texels on an axis) */
#define SGX535_FS_MAX_ITERATIONS SGX535_PIXEL_PDS_MAX_ITERATIONS
#define SGX535_FS_TEMPS 64u
#define SGX535_FS_MAX_DEPTH 32u          /* nested IF and loops */
#define SGX535_FS_MAX_MEMORY_WORDS 4096u /* a program's read-only arrays, in F32 dwords */

enum sgx535_fs_op {
    SGX535_FS_CONST = 0, /* imm: F32 bits; index 1 (compile_spilling): made in a temporary */
    SGX535_FS_INPUT,     /* index: varying, comp: component */
    SGX535_FS_UNIFORM,   /* index: constant buffer dword; comp 1: an int, 2: a bool the upload
                          * converts */
    SGX535_FS_SYSTEM,    /* index: enum sgx535_fs_system */
    SGX535_FS_MOV,
    SGX535_FS_ADD,
    SGX535_FS_MUL,
    SGX535_FS_MAD, /* src0 * src1 + src2 */
    SGX535_FS_MIN = 8,
    SGX535_FS_MAX,
    SGX535_FS_RCP,
    SGX535_FS_RSQ,
    SGX535_FS_LOG2,
    SGX535_FS_EXP2,
    SGX535_FS_FRACT, /* x - floor(x), imm 1: -0 - floor(x) */
    SGX535_FS_DDX,
    SGX535_FS_DDY = 16,
    SGX535_FS_SLT, /* 1.0 when src0 < src1, else 0.0 */
    SGX535_FS_SGE,
    SGX535_FS_SEQ, /* SEQ, SNE: imm 1: operands never both infinite (integers, Booleans) */
    SGX535_FS_SNE,
    SGX535_FS_SEL,       /* src0 != 0 ? src1 : src2 */
    SGX535_FS_TEX,       /* index: sampler; src: coordinates, then LOD, bias or gradients,
                          * then a shadow read's depth reference (imm 1) */
    SGX535_FS_TEXC,      /* comp of TEX src0 */
    SGX535_FS_KILL = 24, /* the pixel is discarded where src0 != 0 */
    SGX535_FS_OUTPUT,    /* index: enum sgx535_fs_output; src0 */
    SGX535_FS_STORE,     /* VAR index = src0; imm 1: only when the draw's cap has ended a loop */
    SGX535_FS_LOAD,      /* the current value of VAR index. comp 1, also of a STORE: only for a loop
                          * that the cap ends before any round, and dropped where there is no room */
    SGX535_FS_IF,        /* src0 != 0; imm 1: the per-pixel guard around the loops */
    SGX535_FS_ELSE,
    SGX535_FS_ENDIF,
    SGX535_FS_LOOP, /* imm 1: a per-pixel loop, else uniform per task. index: a bound of its rounds
                     * for the program's price alone, 0: not known */
    SGX535_FS_BREAK = 32,
    SGX535_FS_CONTINUE,
    SGX535_FS_ENDLOOP,
    SGX535_FS_TEXSIZE, /* index: sampler, comp: 0 width, 1 height, 2 depth (texels, F32) */
    SGX535_FS_FETCH,   /* src0: F32 dword index into the program's constant memory; four lanes.
                        * comp 0: index 1 for a constant table's word whose index is a fold candidate
                        * also without a quad (sgx535_fs_fold_candidates).
                        * comp 1: no source, index the dword index (a uniform vec4 read from the
                        * constant buffer behind the memory words). imm 1: a branch condition may
                        * read it, so the program runs in the quad's invalid pixels (no .skipinv) */
    SGX535_FS_FETCHC,  /* comp of FETCH src0. imm 1, 2: an int or a bool uniform, of dword index in
                        * the constant buffer (sgx535_fs_fold_candidates) */
    /* Local memory: each instance has STRIDE bytes in the draw's area (SGX535_FS_CONSTANT_LOCAL),
     * STRIDE a multiple of four, at most SGX535_USE_LOCAL_MAX_STRIDE. LOCAL_INDEX: the dword index
     * of F32 src0 under the mask in imm, for the accesses only. LOCAL_LOAD and LOCAL_STORE: one
     * dword at index src0 plus the byte offset in imm (STRIDE << 16 | offset, STRIDE the same in
     * all); a store writes src1, index 1: the backend's own, of a spilled value. Refused with
     * per-pixel flow. */
    SGX535_FS_LOCAL_INDEX,
    SGX535_FS_LOCAL_LOAD,
    SGX535_FS_LOCAL_STORE,
};
enum sgx535_fs_system {
    SGX535_FS_FRAG_X, /* gl_FragCoord, window y down flipped to GL's y up */
    SGX535_FS_FRAG_Y,
    SGX535_FS_FRAG_Z,
    SGX535_FS_FRAG_W,
    SGX535_FS_FRONT_FACING, /* 1.0 or 0.0 */
};
enum sgx535_fs_output {
    SGX535_FS_COLOR_R,
    SGX535_FS_COLOR_G,
    SGX535_FS_COLOR_B,
    SGX535_FS_COLOR_A,
    SGX535_FS_DEPTH,
};
enum sgx535_fs_tex {
    SGX535_FS_TEX_IMPLICIT, /* LOD from the quad's derivatives */
    SGX535_FS_TEX_BIAS,     /* src[dim]: bias */
    SGX535_FS_TEX_LOD,      /* src[dim]: LOD */
    /* the backend's: an implicit read in per-pixel flow, of a unit in key level0 */
    SGX535_FS_TEX_LEVEL0,
};

struct sgx535_fs_instruction {
    uint8_t op;
    uint8_t comp;   /* INPUT, TEXC component; TEX form */
    uint8_t dim;    /* TEX: coordinates, 1-3 */
    uint8_t mod[4]; /* per source: SGX535_USE_NEG | SGX535_USE_ABS */
    uint8_t use;    /* a TEX in the program: no early read is left or takes its coordinate */
    uint16_t index;
    uint16_t src[4];
    uint32_t imm;
};

static inline unsigned sgx535_fs_sources(const struct sgx535_fs_instruction *in)
{
    switch (in->op) {
    case SGX535_FS_MAD:
    case SGX535_FS_SEL:
        return 3;
    case SGX535_FS_ADD:
    case SGX535_FS_MUL:
    case SGX535_FS_LOCAL_STORE:
    case SGX535_FS_MIN:
    case SGX535_FS_MAX:
    case SGX535_FS_SLT:
    case SGX535_FS_SGE:
    case SGX535_FS_SEQ:
    case SGX535_FS_SNE:
        return 2;
    case SGX535_FS_TEX:
        return (unsigned)in->dim +
               (in->comp == SGX535_FS_TEX_BIAS || in->comp == SGX535_FS_TEX_LOD ? 1u : 0u) +
               (in->imm ? 1u : 0u);
    case SGX535_FS_MOV:
    case SGX535_FS_RCP:
    case SGX535_FS_RSQ:
    case SGX535_FS_LOG2:
    case SGX535_FS_EXP2:
    case SGX535_FS_FRACT:
    case SGX535_FS_DDX:
    case SGX535_FS_DDY:
    case SGX535_FS_TEXC:
    case SGX535_FS_KILL:
    case SGX535_FS_OUTPUT:
    case SGX535_FS_STORE:
    case SGX535_FS_IF:
    case SGX535_FS_FETCHC:
    case SGX535_FS_LOCAL_INDEX:
    case SGX535_FS_LOCAL_LOAD:
        return 1;
    case SGX535_FS_FETCH:
        return in->comp ? 0 : 1;
    default:
        return 0;
    }
}

/* What the texture unit returns for a sampler: its channels, in order
 * (docs/re/findings/fragment-state-and-textures.md#textures). */
enum sgx535_fs_result {
    SGX535_FS_RESULT_U8X4,  /* one dword; R, G, B, A in bytes 2, 1, 0, 3 (B8G8R8A8, 565, 4444,
                             * 5551, DXT) */
    SGX535_FS_RESULT_U8,    /* byte 0 (CHANREPLICATE): L8, A8, I8 */
    SGX535_FS_RESULT_U88,   /* bytes 0, 1: L8A8 */
    SGX535_FS_RESULT_U16,   /* the low half, 0-65535: depth16 */
    SGX535_FS_RESULT_F32,   /* one F32: normalized depth, stored as F32 */
    SGX535_FS_RESULT_F16X4, /* two F1616 planes, R G then B A, low half first: RGBA16F */
    SGX535_FS_RESULT_F32X4, /* four F32 planes: RGBA32F */
    SGX535_FS_RESULT_D24S8, /* one dword of a D24S8 depth plane read as B8G8R8A8: the depth in
                             * bytes 0-2, the stencil in byte 3 (channel 0: the depth, NEAREST) */
    SGX535_FS_RESULT_U16X4, /* a gamma read: four U16 in two dwords, B G then R A, low half first */
};
/* GL's R, G, B, A from a read's channels: the view's swizzle and the format's (L8 R R R 1, A8 0 0 0
 * R, the depth modes). */
enum sgx535_fs_swizzle {
    SGX535_FS_SWIZZLE_SAME,
    SGX535_FS_SWIZZLE_R,
    SGX535_FS_SWIZZLE_G,
    SGX535_FS_SWIZZLE_B,
    SGX535_FS_SWIZZLE_A,
    SGX535_FS_SWIZZLE_ZERO,
    SGX535_FS_SWIZZLE_ONE,
};
/* A wrap made in USE before the read. BORDER: the sampler clamps to the edge, and a nearest
 * coordinate below 0 or at least 1 reads the border colour; a bilinear read takes the border per
 * tap. CLAMP is GL_CLAMP under a bilinear read: the coordinate clamped to [0, 1], then as
 * BORDER. */
enum sgx535_fs_wrap {
    SGX535_FS_WRAP_HW,
    SGX535_FS_WRAP_REPEAT,
    SGX535_FS_WRAP_MIRRORED,
    SGX535_FS_WRAP_BORDER,
    SGX535_FS_WRAP_CLAMP,
};
enum sgx535_fs_decode {
    SGX535_FS_DECODE_NONE,      /* the texture unit's GAMMA, behind its filter */
    SGX535_FS_DECODE_DEPENDENT, /* GAMMA for a direct read, USE for any other */
    SGX535_FS_DECODE_ALWAYS,    /* USE for every read of the unit */
};
/* A cube of a side N that is not a power of two lies in the corners of the cube of the side P above
 * it, level by level (HW-TEX-005). The unit still picks the face from the direction, so USE first
 * maps the direction into the logical texels
 * (docs/internals/compiler/fragment.md#padded-cube-reads). */
enum sgx535_fs_padded {
    SGX535_FS_PADDED_NONE,
    SGX535_FS_PADDED_REMAP,  /* one level, min and mag alike, so the unit's LOD does not matter */
    SGX535_FS_PADDED_FILTER, /* one level, min and mag differ: USE computes the LOD that picks */
    SGX535_FS_PADDED_CHAIN,  /* min and mag NEAREST, NEAREST_MIPMAP_NEAREST: USE picks the level */
    /* A power-of-two cube's chain of any length, whose directions need no map. The unit's own LOD
     * is a level off, either way, in a quad whose pixels lie on more than one face, so USE
     * computes GL's lambda and the unit reads at it; a read USE cannot make, one at a LOD of its own
     * (but under padded_min), or one that does not fit, is the unit's. */
    SGX535_FS_PADDED_POT_CHAIN,
    /* The same from a level above 0, or under a MIN_LOD of 1 or more. The unit finds face f at f
     * times the bytes of the chain its words name (HW-TEX-001), so the words name the chain from
     * level 0, and USE applies GL's bias and clamps from padded_first on. The
     * unit's read cannot stand in. */
    SGX535_FS_PADDED_POT_BASE,
};
/* A volume whose level l of max(N >> l, 1) texels an axis lies in the corner of a stored level of
 * max(P >> l, 1) (docs/internals/compiler/fragment.md#volume-reads). */
enum sgx535_fs_padded_volume {
    SGX535_FS_VOLUME_NONE,
    SGX535_FS_VOLUME_ALIKE,      /* min and mag alike: linear says which */
    SGX535_FS_VOLUME_MIN_LINEAR, /* min LINEAR, mag NEAREST */
    SGX535_FS_VOLUME_MAG_LINEAR, /* min NEAREST, mag LINEAR */
    SGX535_FS_VOLUME_MIP,        /* a mip filter: volume_levels, volume_filter */
};
/* volume_filter's bits. */
enum {
    SGX535_FS_VOLUME_FILTER_MIN_LINEAR = 1u,
    SGX535_FS_VOLUME_FILTER_MAG_LINEAR = 2u,
    SGX535_FS_VOLUME_FILTER_MIP_LINEAR = 4u, /* else NEAREST_MIPMAP_* */
};
/* Zero is a U8X4 texture read as it is. */
struct sgx535_fs_sampler {
    uint8_t result;     /* enum sgx535_fs_result */
    uint8_t swizzle[4]; /* enum sgx535_fs_swizzle per GL component */
    /* A shadow read: GL's function (NEVER 0 to ALWAYS 7) + 1, against the reference clamped to [0,
     * 1]; 0 reads the depth. */
    uint8_t compare;
    /* enum sgx535_fs_wrap. R is HW, or for a volume BORDER, a linear read's also CLAMP. HW for all
     * three of a cube. */
    uint8_t wrap[3];
    /* 1: the bilinear filter made in USE from four nearest reads, each wrapped; a volume's from two
     * slices of four */
    uint8_t linear;
    /* An sRGB view (U16X4) whose form cannot take the unit's gamma read: the storage (result
     * STORAGE) through words without GAMMA, decoded in USE; per tap under DECODE_LINEAR. */
    uint8_t decode; /* enum sgx535_fs_decode */
    uint8_t storage, decode_linear;
    /* 1: USE chooses between minification and magnification on a decoded chain (min
     * NEAREST_MIPMAP_NEAREST, mag LINEAR). Both reads run in every pixel. decode_linear is then 1
     * too. */
    uint8_t lod_select;
    /* A stride chain's levels, min and mag NEAREST under NEAREST_MIPMAP_NEAREST from level 0. The
     * unit cannot step along them, so every pixel reads each level through its own words. */
    uint8_t stride_levels;
    /* A nearest-filtered BGRA stride chain blended between adjacent levels. */
    uint8_t stride_mip_linear;
    uint8_t stride_spatial_linear; /* the bilinear filter in USE within each level */
    /* One more than the level that the LOD clamps hold a read of that chain at, but for a part of
     * the next: a read inside control flow takes it alone. 0: no such level. */
    uint8_t stride_held;
    /* A full-view descriptor, the LOD clamped in USE, by an even value with the sampler's bias added
     * there: 1 and 2 for every read, 3 and 4 for those at a LOD of their own alone, beside whose
     * words the others keep the unit's. */
    uint8_t fractional_lod_clamp;
    /* A packed depth chain, or one level read under two filters. Filters are 0 nearest, 1 linear;
     * mip is 0 none, 1 nearest, 2 linear. */
    uint8_t depth_levels, depth_min_linear, depth_mag_linear, depth_mip;
    /* enum sgx535_fs_padded, and the chain's levels (0 for a POT_CHAIN), whose sizes a padded
     * cube's read takes from SGX535_FS_CONSTANT_CUBE_SCALE */
    uint8_t padded_cube, padded_levels;
    uint8_t padded_first;  /* a POT_BASE read's first level, below padded_levels */
    uint8_t padded_min;    /* a POT_CHAIN read under a MIN_LOD below 1 that changes its level */
    uint8_t padded_volume; /* enum sgx535_fs_padded_volume */
    /* VOLUME_MIP's levels and filter bits */
    uint8_t volume_levels, volume_filter;
    uint8_t apron; /* enum sgx535_fs_apron */
    /* Container reads. Bit 0: the LOD clamps leave the view whole (min_lod <= 0, max_lod >= its
     * last level), so an axis pair the unit wraps reads at the unit's own LOD. Bit 1: the
     * sampler's bias is 0 too, so an implicit read has no bias to add, and one with a USE-wrapped
     * axis gives the unit its unwrapped coordinates' gradients. */
    uint8_t container_unit_lod;
};
/* A 2D texture the unit filters under CLAMP_TO_EDGE on a coordinate USE makes (an iterated one
 * keeps its own). COPY: a copy with a one-texel border of its wrapped neighbours (S and T REPEAT),
 * the coordinate wrapped, then mapped into it (SGX535_FS_CONSTANT_APRON). BIAS: no copy, only the
 * map's bias (S and T HW, or MIRRORED folded in USE). */
enum sgx535_fs_apron {
    SGX535_FS_APRON_NONE,
    SGX535_FS_APRON_COPY,
    SGX535_FS_APRON_BIAS,
    /* An NPOT chain read through its container: each level of N texels unscaled in the corner of a
     * POT level of P, its edge repeated. Each coordinate is wrapped, where N is not P (the unit
     * wraps an axis of N = P), then scaled by N/P. USE
     * computes GL's lambda from the unwrapped coordinates (SGX535_FS_CONSTANT_LOD) except
     * where container_unit_lod allows the unit's LOD or gradients; the unit's LOD is GL's at N to
     * 1/64. Exact at every level whose size is N/2^k. */
    SGX535_FS_APRON_CONTAINER,
};
enum sgx535_fs_interp {
    SGX535_FS_SMOOTH,
    SGX535_FS_FLAT, /* the triangle's last vertex (FLATSHADE vertex 2) */
};
struct sgx535_fs_varying {
    uint8_t interp, components; /* components 1-4; 0: not read */
    /* 0: F32 through a TC issue; 10 or 11: four U8 in one PA dword through
     * the V0 or V1 issue (USECOLFLOAT clear, USEFORMAT INT8),
     * R, G, B, A in bytes 2, 1, 0, 3 (the order V0's F32 form showed; the packed forms' device
     * read-backs agree, docs/internals/compiler/fragment.md#packed-col0) */
    uint8_t packed;
};
enum { SGX535_FS_PACKED_V0 = 10, SGX535_FS_PACKED_V1 = 11 };
struct sgx535_fs_key {
    uint8_t core; /* enum sgx_use_core; the epilogue is linked for the body's */
    struct sgx535_fs_varying varying[SGX535_FS_MAX_VARYINGS];
    struct sgx535_fs_sampler sampler[SGX535_FS_MAX_SAMPLERS];
    /* Bit v: F32 varying v lies in [0, 1] and may feed COLOR0 as UNORM8 bytes, within two steps of
     * 255 of the exact value before the epilogue and fog
     * (docs/internals/compiler/fragment.md#rounding): a clamped GL colour, whose precision is the
     * framebuffer's (GL 2.1 2.14.9), or an attribute of four normalized bytes that the vertex
     * program passes unchanged. */
    uint16_t unorm;
    /* 1 + the first of four constant-buffer dwords (sgx535_fs_color_uniform), else 0. The draw
     * holds the values of unorm_channels in [0, 1], so they may feed COLOR0 as bytes
     * (SGX535_FS_CONSTANT_UNIFORM_U8X4), within the same two steps. */
    uint16_t unorm_uniform;
    /* the channels the draw checked: bit k, or SGX535_FS_UNIFORM_SCALAR; a byte source of another
     * channel compiles F32 */
    uint8_t unorm_channels;
    /* 1 + the first of the fog colour's three constant-buffer dwords (sgx535_fs_fog_uniform) when
     * the draw holds them in [0, 1], else 0: the fog may then blend in bytes. */
    uint16_t unorm_fog;
    /* 1: no epilogue of the draw reads COLOR0's alpha (sgx535_fs_alpha_dead), so a straight-line
     * program drops the values only the alpha reads, and a colour with no byte form for its alpha
     * may take R's. */
    uint8_t alpha_dead;
    /* Bit k: dword k of sgx535_fs_products holds +0.0, or 1.0, in the draw's constant buffer and
     * the other factors are finite (sgx535_fs_product_bits), so its products may fold. */
    uint32_t zero_uniforms, one_uniforms;
    /* 1: the draw's matrix passes sgx535_fs_color_matrix_f16, so COLOR0 may be computed in
     * F16x2. */
    uint8_t color_matrix_f16;
    /* 1: the loops' bounds are not all known, so the body reports a cap exit through
     * SGX535_FS_CONSTANT_WITNESS. */
    uint8_t witness;
    /* 1: the target stands at a window column other than 0, so gl_FragCoord.x adds
     * SGX535_FS_CONSTANT_FRAG_X (docs/internals/mesa/frames.md#wide-window-stage). */
    uint8_t frag_origin;
    /* 1: the body leaves an issue free for the link's ZABS. A body that discards does so itself. */
    uint8_t zabs;
    /* 1: COLOR0's R and B outputs trade places, at no instruction, for a target whose tile holds
     * them exchanged. A fogged colour then takes the F32 fog. */
    uint8_t swap_rb;
    /* 1: what depends on uniforms and constants alone is left to the draw (struct
     * sgx535_fs_work), where the program loses no other form by it. */
    uint8_t compute;
    /* Bit u: whatever a read's LOD, GL takes unit u's texel from level 0 and through one filter, so
     * per-pixel flow, where no quad gives a LOD, reads its 2D implicit reads at level 0. */
    uint16_t level0;
    /* the constant words, up to SGX535_FS_BODY_CONSTANTS, that the body leaves free beside those of
     * the epilogue, as far as literals made where they are read can (compile_spilling) */
    uint8_t reserved;
};
/* Whether the pixel PDS takes ISSUES iterations, READS of them its own texture reads. */
static inline bool sgx535_fs_issues_fit(uint32_t issues, uint32_t reads)
{
    return issues <= SGX535_FS_MAX_ITERATIONS &&
           1u + issues + reads <= SGX535_PIXEL_PDS_MAX_OUTPUTS;
}
/* The texture-coordinate slot varying V iterates from. One packed from the colour (V0, V1) takes no
 * slot, so the later ones move down. */
static inline uint32_t sgx535_fs_tc(const struct sgx535_fs_key *k, uint32_t v)
{
    uint32_t tc = v;
    for (uint32_t u = 0; u < v; u++)
        tc -= k->varying[u].packed ? 1u : 0u;
    return tc;
}

/* Whether IN is a 2D read at the implicit LOD, without modifier or depth reference, whose
 * coordinates are components 2 *PAIR and 2 *PAIR + 1 of varying *V. */
static inline bool sgx535_fs_pair_read(const struct sgx535_fs_instruction *ir,
                                       const struct sgx535_fs_instruction *in, uint32_t *v,
                                       unsigned *pair)
{
    if (in->op != SGX535_FS_TEX || in->dim != 2 || in->comp != SGX535_FS_TEX_IMPLICIT ||
        in->mod[0] || in->mod[1] || in->imm)
        return false;
    const struct sgx535_fs_instruction *s = &ir[in->src[0]], *t = &ir[in->src[1]];
    *v = s->index, *pair = s->comp / 2u;
    return s->op == SGX535_FS_INPUT && t->op == SGX535_FS_INPUT && s->index == t->index &&
           !(s->comp & 1u) && t->comp == s->comp + 1u;
}

/* One DOUTT or smp each. */
static inline unsigned sgx535_fs_planes(const struct sgx535_fs_sampler *s)
{
    return s->result == SGX535_FS_RESULT_F32X4 ? 4u : s->result == SGX535_FS_RESULT_F16X4 ? 2u : 1u;
}

/* The most reads of the unit that one TEX becomes, under any key: of DIM coordinates, a
 * COMPARED one, in a program with per-pixel flow (PER_PIXEL) or without. The backend refuses to make
 * more (POULSBACK_SELFCHECK). */
static inline unsigned sgx535_fs_most_reads(unsigned dim, bool compared, bool per_pixel)
{
    if (per_pixel) /* the unit filters */
        return 1;
    /* a nearest read of each level of a chain, or else four texels of two levels and two slices, or
     * of four planes */
    return dim == 2 && !compared ? SGX535_FS_MAX_STRIDE_LEVELS * 4u : 16u;
}

/* In a TEXTURE or TEXTURE_DECODE constant's value: the words are an explicit LOD's read's, whose
 * bias a MIN_LOD may lower and two filters over rows raise (sgx535_texture_word0_explicit) */
#define SGX535_FS_TEXTURE_EXPLICIT 0x100u

/* An SA word the draw supplies; entry n is sa n, and sa0 is the constant memory's base. */
enum sgx535_fs_constant_kind {
    SGX535_FS_CONSTANT_NONE,
    SGX535_FS_CONSTANT_UNIFORM,     /* value: constant buffer dword */
    SGX535_FS_CONSTANT_UNIFORM_INT, /* value: constant buffer dword holding an int, as F32 */
    /* value: sampler << 2 | dimension, the size as F32; dimension 3: log2(width / 2), what a cube's
     * lambda adds for its size */
    SGX535_FS_CONSTANT_TEXSIZE,
    SGX535_FS_CONSTANT_LITERAL, /* value: the bits */
    /* value: sampler << 4 | plane << 2 | word, | SGX535_FS_TEXTURE_EXPLICIT */
    SGX535_FS_CONSTANT_TEXTURE,
    SGX535_FS_CONSTANT_FRAG_Y,     /* the target's height: y = height - y */
    SGX535_FS_CONSTANT_FRAG_YSIGN, /* -1.0 */
    SGX535_FS_CONSTANT_FACING,     /* 1: counter-clockwise front faces (g16 bit 0: not CW) */
    SGX535_FS_CONSTANT_EPILOGUE,   /* value: enum sgx535_fs_epilogue_word */
    /* value: constant buffer dword holding a bool, any nonzero true, as F32 1.0 or 0.0 */
    SGX535_FS_CONSTANT_UNIFORM_BOOL,
    /* value: sampler << 2 | GL component, the border colour's as F32 (the view's swizzle
     * applied) */
    SGX535_FS_CONSTANT_BORDER,
    /* The constant memory's power-of-two extent - 1, an index mask. */
    SGX535_FS_CONSTANT_MEMORY_MASK,
    /* value as TEXTURE's, for a read decoded in USE: word 0 without GAMMA, nearest but for
     * a DEPENDENT form without DECODE_LINEAR, whose filter is the unit's */
    SGX535_FS_CONSTANT_TEXTURE_DECODE,
    /* value: sampler << 4 | word, for a lod_select read's magnifying taps: level 0 alone */
    SGX535_FS_CONSTANT_TEXTURE_LEVEL0,
    /* value: sampler << 8 | level << 4 | plane << 2 | word, a chain level's own words */
    SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL,
    /* value: the texture reads inside the body's loops << 16 | the instructions there, for the
     * draw's loop cap as F32 (sgx535_loop_draw) */
    SGX535_FS_CONSTANT_LOOP_CAP,
    /* value: sampler << 5 | level << 1 | field: field 0 the level's logical size N, field 1 2 / its
     * stored size P (F32) */
    SGX535_FS_CONSTANT_CUBE_SCALE,
    /* value: the stride in bytes of the program's local area, whose address the word holds. One at
     * most. */
    SGX535_FS_CONSTANT_LOCAL,
    SGX535_FS_CONSTANT_LEVEL_SIZE,  /* sampler << 8 | level << 1 | axis */
    SGX535_FS_CONSTANT_LOD,         /* sampler << 2 | bias, MIN_LOD, MAX_LOD, bias limit (F32) */
    SGX535_FS_CONSTANT_TEXTURE_LOD, /* sampler << 4 | word, full-view descriptor */
    /* sampler << 4 | axis << 2 | part: a padded volume's map of logical into stored centres, N / P,
     * 0.5 / P, (N - 0.5) / P and 1 / P (F32; N the logical size, P the stored one) */
    SGX535_FS_CONSTANT_VOLUME_SCALE,
    /* value: the first of four constant buffer dwords (key unorm_uniform), packed as one B8G8R8A8
     * word by float_to_ubyte; the byte of a channel outside unorm_channels means nothing */
    SGX535_FS_CONSTANT_UNIFORM_U8X4,
    /* value: one constant buffer dword, its float_to_ubyte byte in all four bytes of the word */
    SGX535_FS_CONSTANT_UNIFORM_U8X1,
    /* value: low | high << 16, each a constant buffer dword to convert to binary16, or
     * SGX535_FS_F16_ZERO or SGX535_FS_F16_ONE: the two halves of the word */
    SGX535_FS_CONSTANT_UNIFORM_F16X2,
    /* sampler << 2 | axis << 1 | part (0 the scale, 1 the offset): an apron read's map c' = c n / p
     * + o / p, n the texture's size and p its copy's or container's (n without one). o is the bias,
     * for a copy plus its centred border (p - n) / 2. The bias, in texels: 1/128 on a wrapped or
     * folded axis, sgx535_fs_npot_bias_steps / 1024 on an NPOT axis the unit clamps (0 for a container), else 0
     * (docs/internals/mesa/resources.md#linear-coordinate-bias). */
    SGX535_FS_CONSTANT_APRON,
    /* The GPU address of the draw's truncation witness dword (key witness): a looped program stores
     * its round count there when a top passed the cap. */
    SGX535_FS_CONSTANT_WITNESS,
    /* the target's column 0 in the window, as F32 */
    SGX535_FS_CONSTANT_FRAG_X,
    /* value: the program's step whose result it is (struct sgx535_fs_work) */
    SGX535_FS_CONSTANT_COMPUTED,
};
/* The apron map's bias on an NPOT axis of N texels the unit clamps, in 1/1024 texel. Up to 1024
 * texels it is the least that puts every centre of a 1:1 read on its texel, for a varying and
 * gl_FragCoord alike; above, no bias is exact, and 15 had the least error at 1280 and 1920
 * (measured on a GMA 500). */
static inline uint32_t sgx535_fs_npot_bias_steps(uint32_t n)
{
    const uint32_t k = n / 64u + 1u;
    return n > 1024u ? 15u : k < 14u ? 14u : k > 16u ? 16u : k;
}
struct sgx535_fs_constant {
    uint32_t kind, value;
};

/* Arithmetic on uniforms and constants alone, made once for the draw in place of once a pixel (key
 * compute). A value is an input, or SGX535_FS_MAX_INPUTS + k for step k's result. */
#define SGX535_FS_MAX_INPUTS 128u
#define SGX535_FS_MAX_STEPS 128u
struct sgx535_fs_step {
    uint8_t op; /* enum sgx535_fs_op: MOV to MAX, SLT to SEL */
    uint8_t mod[3], src[3];
    uint8_t sa; /* the SA word the result goes to, 0: only later steps read it */
};
struct sgx535_fs_work {
    uint8_t inputs, steps;                                 /* no steps: no work */
    struct sgx535_fs_constant input[SGX535_FS_MAX_INPUTS]; /* uniforms, literals, texture sizes */
    struct sgx535_fs_step step[SGX535_FS_MAX_STEPS];
};
/* The steps' results behind the inputs in VALUE, with the bits the USSE would give them. False
 * where that is not certain: an operand or a result of arithmetic or of a test is a denormal, an
 * infinity or a NaN. Such a draw needs a program without key compute. */
bool sgx535_fs_compute(const struct sgx535_fs_work *,
                       uint32_t value[SGX535_FS_MAX_INPUTS + SGX535_FS_MAX_STEPS]);

enum { SGX535_FS_NO_VARYING = 0xff }; /* the position or the depth */
/* What an iteration interpolates: a texture coordinate, SGX535_FS_FROM_TC + its number (up to 9),
 * or one of the others. */
enum sgx535_fs_source {
    SGX535_FS_FROM_PACKED_V0, /* a packed varying's colour, one U8 dword */
    SGX535_FS_FROM_PACKED_V1,
    SGX535_FS_FROM_POSITION,
    SGX535_FS_FROM_ZABS,
    SGX535_FS_FROM_TC,
};
/* One pixel PDS issue: SOURCE iterated for the USE, perspective correct, or a non-dependent texture
 * read at SOURCE, projected. sgx535_pixel_pds_douti() writes its word. */
struct sgx535_fs_iteration {
    uint8_t source;     /* enum sgx535_fs_source */
    uint8_t varying;    /* the key's, or SGX535_FS_NO_VARYING */
    uint8_t components; /* interpolated for the USE */
    uint8_t interp;     /* enum sgx535_fs_interp */
    uint8_t texture, sampler;
    uint8_t pa, dwords; /* where the result lands */
};

enum sgx535_fs_status {
    SGX535_FS_OK = 0,
    SGX535_FS_ERR_ARGUMENT = -1,
    SGX535_FS_ERR_LIMIT = -2,       /* instructions, temporaries, constants */
    SGX535_FS_ERR_UNSUPPORTED = -3, /* a form the backend does not express */
};

/* How the epilogue forms COLOR0's B8G8R8A8 dword. */
enum sgx535_fs_color_form {
    SGX535_FS_COLOR_FLOAT,       /* color[]: four F32 operands, packed by two PCKU8F32 */
    SGX535_FS_COLOR_WORD,        /* color_word alone: a body of UNORM8 sources and products */
    SGX535_FS_COLOR_PACKED_WORD, /* color[] packed, then color_word with that dword as src[1] */
    /* color_pre into a temporary, then color_word with it as src[1] (and as src[2] unless
     * color_third) */
    SGX535_FS_COLOR_CHAINED_WORD,
    /* color[k]'s F16 half at byte color_lane[k] (0 or 2), packed by two PCKU8F16 */
    SGX535_FS_COLOR_F16,
};
struct sgx535_fs_program {
    uint8_t core; /* enum sgx_use_core */
    uint32_t words[SGX535_FS_MAX_WORDS];
    uint32_t instruction_count, temps, primary;
    /* the multiply-adds that read a temporary and a constant N mod 16 above it (declared_temps) */
    uint16_t distance[16];
    /* What a pixel runs that takes both sides of each if and every round of each loop up to its
     * bound (LOOP's index), an instruction that waits for memory (a local access's, a fetch's from
     * the draw's copy) counted as four. Compares two forms of a program. */
    uint32_t price;
    uint32_t iteration_count, constant_count;
    struct sgx535_fs_iteration iteration[SGX535_FS_MAX_ITERATIONS];
    struct sgx535_fs_constant constant[SGX535_FS_MAX_CONSTANTS];
    /* What the epilogue reads: operands in a temporary, PA, SA or a constant; kill is the temporary
     * of the discard flag (1.0) or 0xff. */
    struct sgx535_use_operand color[4], depth;
    uint8_t color_lane[4]; /* SGX535_FS_COLOR_F16 */
    uint8_t writes_depth, kill, uses_derivatives;
    uint8_t per_instance;
    uint8_t outer_guard; /* per-pixel flow with an if round its loops */
    uint8_t kill_pred;   /* p1 holds the passing condition */
    /* A read in uniform flow takes the coordinate's gradients there, for a level or a filter that
     * USE makes: a variant without that flow is far shorter. Not told of a container's read; one
     * at a LOD of its own takes none. */
    uint8_t level_in_flow;
    /* Key witness asked for a truncation witness the program lacks: it runs per-pixel flow, where
     * the store is not measured, or did not fit with one. */
    uint8_t unwitnessed;
    uint8_t color_form;
    /* COLOR_WORD, COLOR_PACKED_WORD: a MOV of src[1] or a SOP2 of src[1] and src[2], without its
     * destination and END */
    struct sgx535_use_instruction color_word;
    /* COLOR_CHAINED_WORD: the SOP2 before color_word, without its destination */
    struct sgx535_use_instruction color_pre;
    bool color_third;
    /* bit T: temporary T holds a texel that these instructions read */
    uint64_t color_temps;
    /* COLOR_CHAINED_WORD at scale 8: color_doubles SOP2s between color_pre and color_word, each
     * adding the temporary before it to itself into another, without sources and destination */
    uint8_t color_doubles;
    /* COLOR_CHAINED_WORD: the terms' largest scale (1, 2, 4 or 8), by which a source's error
     * grows */
    uint8_t color_scale;
    struct sgx535_use_instruction color_double[2];
    /* An F32 colour that has a byte form under key alpha_dead */
    uint8_t alpha_dead_bytes;
    /* A straight-line program with values that key alpha_dead would drop, or a byte form whose
     * alpha may cost a SOP2 of its own */
    uint8_t alpha_values;
    /* GL's fog (key unorm_fog): fog_src's bytes hold the fog colour's R, G and B and the factor in
     * the alpha, by which the epilogue blends the colour word with it; the alpha stays the colour
     * word's. FOG_SWAPPED: the factor weighs the fog colour, not the word */
    uint8_t fog, fog_swapped;
    struct sgx535_use_operand fog_src;
    struct sgx535_fs_work work; /* what its COMPUTED constants need */
    /* The IR instruction and the reason of a failed compile. */
    uint32_t failed_at;
    const char *reason;
};

/* Refuses marked per-pixel flow outside its contract (docs/internals/compiler/fragment.md#ir) and
 * sets out->per_instance inside it; LEVEL0 is the key's. The IR's flow must be balanced. */
enum sgx535_fs_status sgx535_fs_varying_flow(const struct sgx535_fs_instruction *ir, uint32_t count,
                                             uint32_t level0, struct sgx535_fs_program *out);

/* The first constant-buffer dword of the vec4 uniform whose channel k feeds COLOR0's channel k in a
 * byte form, or, where no vec4 fits, the one dword every such channel reads, or -1. *CHANNELS: bit
 * k for each channel that may read it, plus SGX535_FS_UNIFORM_SCALAR for the one dword. *BYTES
 * (or NULL): each channel is seen to be sums and products of it, texels and varyings alone, or a
 * constant, which bytes take whole, the constant where the alpha is not read. They take more, as
 * (1.0 - texel) x it, for which it is false. The draw sets key unorm_uniform to it + 1 when those
 * values lie in [0, 1]. */
#define SGX535_FS_UNIFORM_SCALAR 16u
int32_t sgx535_fs_color_uniform(const struct sgx535_fs_instruction *, uint32_t count,
                                uint8_t *channels, bool *bytes);
/* The varyings that COLOR0 reads through sums, products and clamps alone, each channel its own
 * component or the alpha: those whose bytes a byte form may take (key unorm). */
uint16_t sgx535_fs_color_varyings(const struct sgx535_fs_instruction *, uint32_t count);
/* The float uniform dwords whose +0.0 or 1.0 removes a product or a sum: dword[k] is bit k of keys
 * zero_uniforms and one_uniforms, of TERMS where the dword is only added, and of IDLE_ONES where its
 * 1.0 leaves every instruction: x * 1.0 + y takes one as x * u + y does. That is exact where
 * each BOUNDED dword is at most 2^SGX535_FS_BOUND_LOG2, each of UNITS reads a
 * sgx535_fs_sampler_finite and the coordinates are finite
 * (docs/internals/compiler/fragment.md#products-with-uniforms-of-0-and-1). */
#define SGX535_FS_PRODUCT_UNIFORMS 32u
#define SGX535_FS_BOUND_LOG2 16
struct sgx535_fs_products {
    uint16_t dword[SGX535_FS_PRODUCT_UNIFORMS], bounded[SGX535_FS_PRODUCT_UNIFORMS];
    uint32_t terms, idle_ones;
    uint16_t units;
    uint8_t count, bounded_count;
    bool lit; /* a sum of them is a factor itself, as light: bytes may take it once each 1.0 goes */
};
void sgx535_fs_products(const struct sgx535_fs_instruction *, uint32_t count,
                        struct sgx535_fs_products *);
/* The two keys for the DWORDS of CB0 (NULL: none); -0.0 and a dword past them do not count. */
void sgx535_fs_product_bits(const struct sgx535_fs_products *, const void *cb0, uint32_t dwords,
                            uint32_t *zero, uint32_t *one);
/* Whether a read at finite coordinates gives finite values whatever the texels: integer storage
 * without a border colour. At NaN or infinite ones, as behind a division by 0, a filter in USE
 * gives NaN. */
bool sgx535_fs_sampler_finite(const struct sgx535_fs_sampler *);
/* OUT: the program under those keys, COUNT instructions as before. */
void sgx535_fs_fold_products(const struct sgx535_fs_instruction *, uint32_t count, uint32_t zero,
                             uint32_t one, struct sgx535_fs_instruction *out);
/* COLOR0 as an affine map of at most three channels of 2D reads: rows 0-2 are R, G and B, row 3 a
 * constant alpha. term[r][k] multiplies channel k, or for k = 3 is the row's constant: a constant
 * buffer dword where bit 4 r + k of uniform is set, else F32 bits. False for any other form. */
struct sgx535_fs_color_matrix {
    uint32_t term[4][4];
    uint16_t uniform;
};
bool sgx535_fs_color_matrix(const struct sgx535_fs_instruction *, uint32_t count,
                            struct sgx535_fs_color_matrix *);
/* Whether M with the DWORDS of CB0 (NULL: none) stays within 2 LSB of F32 in F16x2 for every input
 * byte (docs/internals/compiler/fragment.md#error-bound). */
bool sgx535_fs_color_matrix_f16(const struct sgx535_fs_color_matrix *m, const void *cb0,
                                uint32_t dwords);
enum {
    SGX535_FS_F16_ONE = 0xfffeu,
    SGX535_FS_F16_ZERO = 0xffffu,
};
/* IEEE 754 binary32 bits to binary16, round to nearest even. */
static inline uint16_t sgx535_fs_f32_to_f16(uint32_t u)
{
    const uint32_t sign = u >> 16 & 0x8000u, mantissa = u & 0x7fffffu;
    const int exponent = (int)(u >> 23 & 0xffu) - 127 + 15;
    uint32_t out, rest, half;
    unsigned shift = 13u;
    if ((u >> 23 & 0xffu) == 0xffu)
        return (uint16_t)(sign | 0x7c00u | (mantissa ? 0x200u | mantissa >> 13 : 0u));
    if (exponent >= 31)
        return (uint16_t)(sign | 0x7c00u);
    if (exponent <= 0) { /* subnormal or zero */
        if (exponent < -10)
            return (uint16_t)sign;
        shift = (unsigned)(14 - exponent);
        out = (mantissa | 0x800000u) >> shift;
    } else
        out = (uint32_t)exponent << 10 | mantissa >> 13;
    rest = (exponent <= 0 ? mantissa | 0x800000u : mantissa) & ((UINT32_C(1) << shift) - 1u);
    half = UINT32_C(1) << (shift - 1u);
    if (rest > half || (rest == half && (out & 1u)))
        out++; /* a carry into the exponent is right: the next binade, or infinity */
    return (uint16_t)(sign | out);
}
/* Whether a read takes GL's component COMP as exactly 1.0: the view's ONE outside a border read in
 * USE. */
bool sgx535_fs_sampler_one(const struct sgx535_fs_sampler *s, unsigned comp);
/* The texel channels and float uniforms that make COLOR0's alpha 1.0 wherever each of them is.
 * False: the alpha is not provably 1.0. */
#define SGX535_FS_ALPHA_LEAVES 4u
struct sgx535_fs_alpha_one {
    uint8_t texels; /* the channels: unit and GL component each */
    uint8_t unit[SGX535_FS_ALPHA_LEAVES], comp[SGX535_FS_ALPHA_LEAVES];
    uint8_t uniforms; /* the uniforms: their constant-buffer dwords */
    uint16_t dword[SGX535_FS_ALPHA_LEAVES];
};
bool sgx535_fs_alpha_one(const struct sgx535_fs_instruction *, uint32_t count,
                         struct sgx535_fs_alpha_one *out);
/* The first constant-buffer dword of the fog colour when COLOR0 is GL's fog after a colour, or -1
 * (docs/internals/compiler/fragment.md#gls-fog-in-bytes). The draw sets key unorm_fog to it + 1
 * when its three values lie in [0, 1]. */
int32_t sgx535_fs_fog_uniform(const struct sgx535_fs_instruction *, uint32_t count);
/* A constant-buffer dword whose value a draw may fold into a variant. KIND: 2 a bool, folded by
 * being nonzero; 1 an int, by its bits; 0 a float, only when its bits are +0.0 (the key
 * SGX535_FS_FOLD_ZERO) or 1.0 (SGX535_FS_FOLD_ONE). */
#define SGX535_FS_FOLDS 8u
enum { SGX535_FS_FOLD_ZERO = 1, SGX535_FS_FOLD_ONE };
struct sgx535_fs_fold {
    uint16_t dword;
    uint8_t kind;
};
/* Set by host tests: no spilling to the local area (fs_emit.c compile_spilling). Only a
 * POULSBACK_SELFCHECK build reads it. */
extern bool sgx535_fs_no_spill;
/* The compiles after the first that spilling has cost since a test cleared it. Only a
 * POULSBACK_SELFCHECK build counts them. */
extern unsigned sgx535_fs_spill_rounds;
/* At most SGX535_FS_FOLDS dwords that discards, then selects, branches and EXP2s, then the indexes
 * of some fetches (docs/internals/compiler/fragment.md#fold-candidates) are computed from; returns
 * their count. This only chooses them: a fold is exact for any dword. */
uint32_t sgx535_fs_fold_candidates(const struct sgx535_fs_instruction *, uint32_t count,
                                   struct sgx535_fs_fold out[SGX535_FS_FOLDS]);
/* The body, without END; the epilogue follows it (sgx535_fs_link). Sources name earlier
 * instructions, and control flow must be balanced. */
enum sgx535_fs_status sgx535_fs_compile(const struct sgx535_fs_instruction *, uint32_t count,
                                        const struct sgx535_fs_key *, struct sgx535_fs_program *);
/* The same with every temporary in a register: no search for values to spill, whose every step is a
 * compile. */
enum sgx535_fs_status sgx535_fs_compile_registers(const struct sgx535_fs_instruction *,
                                                  uint32_t count, const struct sgx535_fs_key *,
                                                  struct sgx535_fs_program *);

/* The SA word for KIND and VALUE in TABLE, appended if new, or -1 when full. */
int sgx535_fs_constant(struct sgx535_fs_constant *table, uint32_t *count, uint32_t kind,
                       uint32_t value);
/* SOP2 with the factor selectors SEL (CSEL1, CSEL2, ASEL1, ASEL2) and their complements COMP. */
static inline struct sgx535_use_instruction
sgx535_fs_sop2(struct sgx535_use_operand src1, struct sgx535_use_operand src2, const uint8_t sel[4],
               const uint8_t comp[4], uint8_t cop, uint8_t aop)
{
    return (struct sgx535_use_instruction){.opcode = SGX535_USE_SOP2,
                                           .src = {{SGX535_USE_R, 0, 0}, src1, src2},
                                           .csel1 = sel[0],
                                           .csel2 = sel[1],
                                           .cmod1 = comp[0],
                                           .cmod2 = comp[1],
                                           .asel1 = sel[2],
                                           .asel2 = sel[3],
                                           .amod1 = comp[2],
                                           .amod2 = comp[3],
                                           .cop = cop,
                                           .aop = aop};
}
/* N free temporaries in a row among the first LIMIT of BUSY, now marked busy, with HIGH raised past
 * them; the first, or -1. */
int sgx535_fs_temps(bool *busy, unsigned limit, uint32_t *high, unsigned n);
/* The position's four or ZABS's three F32 components into PA. */
struct sgx535_fs_iteration sgx535_fs_iterate(enum sgx535_fs_source source, uint32_t pa);

/* An output variant. Discard and depth output come from the body; the alpha reference and the ISP
 * state are SA data, not variants. */
enum sgx535_fs_target {
    SGX535_FS_TARGET_B8G8R8A8,
    SGX535_FS_TARGET_RGB8, /* B8G8R8A8 memory, alpha 255: destination alpha reads one */
};
enum sgx535_fs_factor {
    SGX535_FS_ZERO,
    SGX535_FS_ONE,
    SGX535_FS_SRC_COLOR,
    SGX535_FS_ONE_MINUS_SRC_COLOR,
    SGX535_FS_DST_COLOR,
    SGX535_FS_ONE_MINUS_DST_COLOR,
    SGX535_FS_SRC_ALPHA,
    SGX535_FS_ONE_MINUS_SRC_ALPHA,
    SGX535_FS_DST_ALPHA,
    SGX535_FS_ONE_MINUS_DST_ALPHA,
    SGX535_FS_CONSTANT_COLOR,
    SGX535_FS_ONE_MINUS_CONSTANT_COLOR,
    SGX535_FS_CONSTANT_ALPHA,
    SGX535_FS_ONE_MINUS_CONSTANT_ALPHA,
    SGX535_FS_SRC_ALPHA_SATURATE,
};
enum sgx535_fs_equation {
    SGX535_FS_EQ_ADD,
    SGX535_FS_EQ_SUBTRACT,
    SGX535_FS_EQ_REVERSE_SUBTRACT,
    SGX535_FS_EQ_MIN,
    SGX535_FS_EQ_MAX,
};
enum sgx535_fs_rounding {
    SGX535_FS_ROUND_COMBINED, /* GL: the combined blend result is rounded */
    SGX535_FS_ROUND_TERMS,    /* each UNORM8 product is rounded before the equation */
};
/* Logic ops in GL's order CLEAR (0) to SET (15). */
struct sgx535_fs_epilogue_key {
    uint8_t target;
    uint8_t blend, rgb_src, rgb_dst, alpha_src, alpha_dst, rgb_eq, alpha_eq;
    uint8_t colormask; /* bit 0 R, 1 G, 2 B, 3 A */
    uint8_t logic, logic_op;
    uint8_t alpha_test;
    uint8_t rounding; /* enum sgx535_fs_rounding */
    /* An occlusion query counts only objects that keep their tag. On a key that writes no colour
     * and has no visibility effect the link then makes an opaque object that writes nothing, where
     * it would omit the pixel task; on any other key it ignores the bit
     * (docs/internals/compiler/fragment.md#suppressed-colour-and-occlusion-queries). */
    uint8_t keep_tag;
    /* The draw writes stencil under a mask smaller than the target (HW-SHADER-015): the link makes
     * a punch-through object with an always-pass atst8. A body with a visibility effect of its own
     * ignores the bit; one with an outer_guard is refused
     * (docs/internals/compiler/fragment.md#stencil-workaround-stencil_pt). */
    uint8_t stencil_pt;
    /* With stencil_pt: the faces' stencil references or masks differ, and atst8 feeds back one set,
     * so the program picks FEEDBACK0 and 1 or FEEDBACK2 and 3 by the face. Ignored where stencil_pt
     * is. */
    uint8_t two_face;
    /* The faces' stencil functions or operations differ, their reference and masks do not: the
     * program's own visibility test hands back both faces' words, and its instruction says so.
     * Ignored on a program without such a test
     * (docs/internals/compiler/fragment.md#stencil-operations-of-two-faces). */
    uint8_t two_sided;
    /* The alpha test changes colour only (poulsback_fragment_alpha_translucent), so it needs no ISP
     * feedback: a translucent object whose failing pixels store the target back. Ignored on a body
     * with discard or depth output and on a key with a blend or logic op
     * (docs/internals/compiler/fragment.md#translucent-alpha-test). */
    uint8_t alpha_translucent;
    /* A line or point. On a core with lines_feed_depth its discard or alpha test feeds back the
     * depth that it has anyway; other cores ignore the bit
     * (docs/internals/compiler/fragment.md#depth-output). */
    uint8_t not_triangle;
};
/* A zero colour mask, the logic op NOOP, or the blend ZERO, ONE with the add equation. */
bool sgx535_fs_epilogue_no_color(const struct sgx535_fs_epilogue_key *key);
/* The instructions an opaque link adds to PROGRAM's body for COLOR0, but for a pack's moves. */
uint32_t sgx535_fs_color_instructions(const struct sgx535_fs_program *program);
/* Whether PROGRAM decides on its pixel under KEY: a discard, an alpha test or a depth output. */
bool sgx535_fs_visibility(const struct sgx535_fs_program *program,
                          const struct sgx535_fs_epilogue_key *key);
/* Whether KEY never reads COLOR0's alpha (sgx535_fs_key alpha_dead). */
bool sgx535_fs_alpha_dead(const struct sgx535_fs_epilogue_key *key);
/* The value of SGX535_FS_CONSTANT_EPILOGUE. */
enum sgx535_fs_epilogue_word {
    SGX535_FS_BLEND_COLOR, /* B8G8R8A8 */
    SGX535_FS_FEEDBACK0,   /* sgx535_fs_feedback_words */
    SGX535_FS_FEEDBACK1,
    SGX535_FS_FEEDBACK2, /* the other face's words, for two_face */
    SGX535_FS_FEEDBACK3,
    SGX535_FS_EPILOGUE_WORDS
};
/* The SA words beside which a body has room for the epilogue of a one-sided test or blend. A stencil
 * update with two sides takes four words, and a constant blend colour one more: a draw refused for
 * them has the body made again with more room (sgx535_fs_key reserved). */
#define SGX535_FS_BODY_CONSTANTS (SGX535_FS_MAX_CONSTANTS - (SGX535_FS_FEEDBACK1 + 1u))
/* What costs a program more constants or instructions (the loops' witness, the fractional LOD clamp,
 * a cube chain's read in USE) is dropped above this count: with the words an epilogue adds, the
 * secondary attributes stay within 64. The link itself takes SGX535_FS_MAX_CONSTANTS; a higher
 * limit here would give larger programs the longer cube read. */
#define SGX535_FS_OPTIONAL_CONSTANTS (64u - SGX535_FS_EPILOGUE_WORDS)
#define SGX535_FS_MAX_EPILOGUE 32u
struct sgx535_fs_variant {
    uint32_t words[SGX535_FS_MAX_WORDS + 2u * SGX535_FS_MAX_EPILOGUE];
    uint32_t instruction_count, temps, primary;
    uint8_t core; /* enum sgx_use_core, whose words these are */
    uint32_t iteration_count, constant_count;
    struct sgx535_fs_iteration iteration[SGX535_FS_MAX_ITERATIONS];
    struct sgx535_fs_constant constant[SGX535_FS_MAX_CONSTANTS];
    /* ISPA 27:25: 0 opaque, 1 translucent, 2 translucent punch-through, 4 fast
     * punch-through, 5 depth feedback */
    uint8_t pass_type;
    uint8_t punchthrough; /* DOUTU1 PUNCHTHROUGH PHASE1 */
    /* Punch-through and depth feedback run in two phases: the words up to the visibility test, then
     * from instruction phase2 (even, so 16-byte aligned) the colour write; DOUTU1 EXE1 names it, or
     * on a core with phases the program's first instruction. 0: one phase. */
    uint32_t phase2;
    uint8_t colormask; /* effective ISP byte enables; zero may still need a pixel task */
    uint8_t no_color;  /* no colour or visibility effect: omit the pixel task */
    /* the first phase's pixels run one after another, each with branches of its own: the task's
     * word says so (DOUTU1 bit 26, or the task word of a core with phases) */
    uint8_t per_instance;
    uint8_t stencil_pt; /* the key's bit took effect */
    uint8_t two_face;   /* the key's bit took effect */
    const char *reason;
};
/* Whether PROGRAM leaves the pixel PDS an issue for a visibility test's ZABS. */
bool sgx535_fs_zabs_fits(const struct sgx535_fs_program *program);
/* The body followed by the epilogue for KEY, with its pixel PDS issues and SA layout. */
enum sgx535_fs_status sgx535_fs_link(const struct sgx535_fs_program *,
                                     const struct sgx535_fs_epilogue_key *,
                                     struct sgx535_fs_variant *);

/* VISTEST_STATE0 and 1, the ISP state atst8 and depthf hand back. */
struct sgx535_fs_feedback {
    uint8_t depth_func, depth_write;
    uint8_t stencil_func, stencil_ref, stencil_mask, stencil_writemask;
    uint8_t stencil_fail, stencil_zfail, stencil_zpass; /* KEEP 0 ... DECR_WRAP 7 */
    uint8_t back_func, back_fail, back_zfail, back_zpass;
    uint8_t alpha_func, alpha_ref;
    /* The other face's, for the second set of words of a key with two_face. */
    uint8_t back_ref, back_mask, back_writemask;
};
void sgx535_fs_feedback_words(const struct sgx535_fs_feedback *, uint32_t[2]);
#endif

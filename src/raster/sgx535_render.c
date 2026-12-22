// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_render.h"
#include <string.h>

static uint16_t append(struct sgx535_render_ir *ir, struct sgx535_fs_instruction in)
{
    uint16_t value = (uint16_t)ir->count++;
    ir->instruction[value] = in;
    return value;
}

static uint16_t binary(struct sgx535_render_ir *ir, uint8_t op, uint16_t a, uint16_t b)
{
    return append(ir, (struct sgx535_fs_instruction){.op = op, .src = {a, b}});
}

/* A x B, where value 1 is the constant 1.0 (sgx535_render_ir appends it second): a factor known to
 * be 1 adds no instruction, and a product that stays in bytes lets the compiler pass the texel's
 * bytes through. */
static uint16_t mul(struct sgx535_render_ir *ir, uint16_t a, uint16_t b)
{
    return a == 1 ? b : b == 1 ? a : binary(ir, SGX535_FS_MUL, a, b);
}

static uint16_t input(struct sgx535_render_ir *ir, unsigned varying, unsigned axis)
{
    return append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_INPUT,
                                                     .index = (uint16_t)varying,
                                                     .comp = (uint8_t)axis});
}

static uint16_t sample(struct sgx535_render_ir *ir, unsigned sampler, const uint16_t coordinate[2])
{
    return append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_TEX,
                                                     .index = (uint16_t)sampler,
                                                     .dim = 2,
                                                     .src = {coordinate[0], coordinate[1]}});
}

static uint16_t channel(struct sgx535_render_ir *ir, uint16_t texel, unsigned c)
{
    return append(ir, (struct sgx535_fs_instruction){
                          .op = SGX535_FS_TEXC, .comp = (uint8_t)c, .src = {texel}});
}

/* None's coverage is applied after the texture view's swizzle, so an xRGB
 * source is transparent outside its extent rather than opaque black. */
static uint16_t texture(struct sgx535_render_ir *ir, unsigned sampler, uint8_t repeat,
                        uint16_t component[4])
{
    uint16_t coordinate[2], coverage = 1;
    for (unsigned axis = 0; axis < 2; axis++) {
        coordinate[axis] = input(ir, sampler, axis);
        if (repeat == SGX535_RENDER_NORMAL)
            coordinate[axis] = append(ir, (struct sgx535_fs_instruction){
                                              .op = SGX535_FS_FRACT, .src = {coordinate[axis]}});
        else if (repeat == SGX535_RENDER_NONE) {
            uint16_t low = binary(ir, SGX535_FS_SGE, coordinate[axis], 0);
            uint16_t high = binary(ir, SGX535_FS_SLT, coordinate[axis], 1);
            coverage = mul(ir, coverage, binary(ir, SGX535_FS_MUL, low, high));
        }
    }
    uint16_t texel = sample(ir, sampler, coordinate);
    for (unsigned c = 0; c < 4; c++)
        component[c] = channel(ir, texel, c);
    ir->key.varying[sampler].components = 2;
    return coverage;
}

static void alpha_sampler(struct sgx535_fs_key *key, unsigned sampler)
{
    key->sampler[sampler].result = SGX535_FS_RESULT_U8;
    for (unsigned c = 0; c < 3; c++)
        key->sampler[sampler].swizzle[c] = SGX535_FS_SWIZZLE_ZERO;
    key->sampler[sampler].swizzle[3] = SGX535_FS_SWIZZLE_R;
}

static uint16_t constant(struct sgx535_render_ir *ir, uint32_t bits)
{
    return append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_CONST, .imm = bits});
}

static uint16_t mad(struct sgx535_render_ir *ir, uint16_t a, uint16_t b, uint16_t c)
{
    return append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_MAD, .src = {a, b, c}});
}

/* A video frame's decoded R, G and B. Y, U and V are the bytes' normalized values; the constants
 * are MATRIX's limited range (luma 16-235, chroma 16-240) as the nearest F32, the code offsets
 * folded in. The epilogue saturates the values the range leaves outside [0, 1]. */
static void video_decode(struct sgx535_render_ir *ir, unsigned source, unsigned matrix,
                         uint16_t rgb[3])
{
    uint16_t coordinate[2], y, u, v;
    for (unsigned axis = 0; axis < 2; axis++)
        coordinate[axis] = input(ir, 0, axis);
    ir->key.varying[0].components = 2;
    if (source == SGX535_RENDER_YUV_PLANAR) {
        uint16_t plane[3];
        for (unsigned sampler = 0; sampler < 3; sampler++) {
            ir->key.sampler[sampler].result = SGX535_FS_RESULT_U8;
            plane[sampler] = channel(ir, sample(ir, sampler, coordinate), 0);
        }
        y = plane[0], u = plane[1], v = plane[2];
    } else if (source == SGX535_RENDER_YUV_NV12) {
        uint16_t chroma;
        ir->key.sampler[0].result = SGX535_FS_RESULT_U8;
        ir->key.sampler[1].result = SGX535_FS_RESULT_U88;
        y = channel(ir, sample(ir, 0, coordinate), 0);
        chroma = sample(ir, 1, coordinate);
        u = channel(ir, chroma, 0);
        v = channel(ir, chroma, 1);
    } else {
        /* B8G8R8A8 reads YUY2's bytes Y0 U Y1 V as (R, G, B, A) = (Y1, U, Y0, V). UYVY's
         * U Y0 V Y1 reach the same four channels through the view: A, B, G, R. */
        uint16_t texel, c[4], odd;
        if (source == SGX535_RENDER_YUV_UYVY) {
            ir->key.sampler[0].swizzle[0] = SGX535_FS_SWIZZLE_A;
            ir->key.sampler[0].swizzle[1] = SGX535_FS_SWIZZLE_B;
            ir->key.sampler[0].swizzle[2] = SGX535_FS_SWIZZLE_G;
            ir->key.sampler[0].swizzle[3] = SGX535_FS_SWIZZLE_R;
        }
        texel = sample(ir, 0, coordinate);
        for (unsigned k = 0; k < 4; k++)
            c[k] = channel(ir, texel, k);
        /* The texel holds two pixels: the fraction of x in texels (TEXSIZE of sampler 0, width)
         * says which one. */
        odd = append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_TEXSIZE});
        odd = binary(ir, SGX535_FS_MUL, coordinate[0], odd);
        odd = append(ir, (struct sgx535_fs_instruction){.op = SGX535_FS_FRACT, .src = {odd}});
        odd = binary(ir, SGX535_FS_SGE, odd, constant(ir, 0x3f000000)) /* 0.5 */;
        y = append(ir,
                   (struct sgx535_fs_instruction){.op = SGX535_FS_SEL, .src = {odd, c[0], c[2]}});
        u = c[1], v = c[3];
    }
    /* R, G, B = ky Y + wu U + wv V + offset: R has no U term and B no V term. The words are the F32
     * bits of the decimals shown. */
    static const struct {
        uint32_t offset, wu, wv;
    } decode[2][3] = {
        {
            /* BT.601: Kr 0.299, Kb 0.114 */
            {0xbf5fcbb7, 0, 0x3fcc4a9b},          /* -0.874202192, 1.59602678 */
            {0x3f081b62, 0xbec89511, 0xbf501ea6}, /* 0.531667829, -0.391762286, -0.812967658 */
            {0xbf8af5f3, 0x40011a55, 0},          /* -1.08563077, 2.01723218 */
        },
        {
            /* BT.709: Kr 0.2126, Kb 0.0722 */
            {0xbf7912ee, 0, 0x3fe5788a},          /* -0.972945075, 1.79274107 */
            {0x3e9a5bf0, 0xbe5a5dd8, 0xbf086cbf}, /* 0.301482665, -0.213248614, -0.532909329 */
            {0xbf911353, 0x40073197, 0},          /* -1.13340222, 2.11240179 */
        },
    };
    const uint16_t ky = constant(ir, 0x3f950a85); /* 1.16438353 */
    for (unsigned c = 0; c < 3; c++) {
        uint16_t sum = constant(ir, decode[matrix][c].offset);
        if (decode[matrix][c].wv)
            sum = mad(ir, v, constant(ir, decode[matrix][c].wv), sum);
        if (decode[matrix][c].wu)
            sum = mad(ir, u, constant(ir, decode[matrix][c].wu), sum);
        rgb[c] = mad(ir, y, ky, sum);
    }
}

int sgx535_render_ir(const struct sgx535_render_key *key, struct sgx535_render_ir *out)
{
    struct sgx535_render_ir ir;
    uint16_t source[4], mask[4], coverage = 1;
    if (!key || !out || key->op > SGX535_RENDER_OVER || key->source > SGX535_RENDER_YUV_NV12 ||
        key->matrix > SGX535_RENDER_BT709 ||
        (key->matrix && key->source < SGX535_RENDER_YUV_PLANAR) ||
        key->mask > SGX535_RENDER_MASK_XRGB || key->source_repeat > SGX535_RENDER_PAD ||
        key->mask_repeat > SGX535_RENDER_PAD || key->target_opaque > 1 ||
        (key->source >= SGX535_RENDER_YUV_PLANAR &&
         (key->op != SGX535_RENDER_SRC || key->mask != SGX535_RENDER_MASK_NONE ||
          key->source_repeat != SGX535_RENDER_PAD)))
        return SGX535_FS_ERR_ARGUMENT;
    const bool video = key->source >= SGX535_RENDER_YUV_PLANAR;
    memset(&ir, 0, sizeof(ir));
    append(&ir, (struct sgx535_fs_instruction){.op = SGX535_FS_CONST, .imm = 0});
    append(&ir, (struct sgx535_fs_instruction){.op = SGX535_FS_CONST, .imm = 0x3f800000});
    if (key->source == SGX535_RENDER_SOLID) {
        for (unsigned c = 0; c < 4; c++)
            source[c] = append(
                &ir, (struct sgx535_fs_instruction){.op = SGX535_FS_UNIFORM, .index = (uint16_t)c});
    } else if (video) {
        video_decode(&ir, key->source, key->matrix, source);
        source[3] = 1; /* opaque */
    } else {
        if (key->source == SGX535_RENDER_XBGR) {
            ir.key.sampler[0].swizzle[0] = SGX535_FS_SWIZZLE_B;
            ir.key.sampler[0].swizzle[2] = SGX535_FS_SWIZZLE_R;
        }
        if (key->source == SGX535_RENDER_XRGB || key->source == SGX535_RENDER_XBGR)
            ir.key.sampler[0].swizzle[3] = SGX535_FS_SWIZZLE_ONE;
        else if (key->source == SGX535_RENDER_A8)
            alpha_sampler(&ir.key, 0);
        coverage = texture(&ir, 0, key->source_repeat, source);
    }
    if (key->mask) {
        if (key->mask == SGX535_RENDER_MASK_A8)
            alpha_sampler(&ir.key, 1);
        else if (key->mask == SGX535_RENDER_MASK_XRGB)
            ir.key.sampler[1].swizzle[3] = SGX535_FS_SWIZZLE_ONE;
        uint16_t inside = texture(&ir, 1, key->mask_repeat, mask);
        coverage = mul(&ir, coverage, mul(&ir, mask[3], inside));
    }
    for (unsigned c = 0; c < 4; c++) {
        uint16_t value = video ? source[c] : mul(&ir, source[c], coverage);
        append(&ir, (struct sgx535_fs_instruction){
                        .op = SGX535_FS_OUTPUT, .index = (uint16_t)c, .src = {value}});
    }
    ir.epilogue = (struct sgx535_fs_epilogue_key){
        .target = key->target_opaque ? SGX535_FS_TARGET_RGB8 : SGX535_FS_TARGET_B8G8R8A8,
        .colormask = 15};
    if (key->op == SGX535_RENDER_OVER) {
        ir.epilogue.blend = 1;
        ir.epilogue.rgb_src = ir.epilogue.alpha_src = SGX535_FS_ONE;
        ir.epilogue.rgb_dst = ir.epilogue.alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
    }
    *out = ir;
    return SGX535_FS_OK;
}

bool sgx535_render_footprint_inside(int64_t x, int64_t y, int64_t width, int64_t height,
                                    uint32_t width_texels, uint32_t height_texels)
{
    return width > 0 && height > 0 && x >= 0 && y >= 0 && x + width <= width_texels &&
           y + height <= height_texels;
}

struct sgx535_render_key sgx535_render_key_inside(const struct sgx535_render_key *key,
                                                  const bool inside[2])
{
    struct sgx535_render_key k = *key;
    const bool sampled =
        key->source != SGX535_RENDER_SOLID && key->source < SGX535_RENDER_YUV_PLANAR;
    if (sampled && inside[0] && k.source_repeat == SGX535_RENDER_NONE)
        k.source_repeat = SGX535_RENDER_PAD;
    if (key->mask && inside[1] && k.mask_repeat == SGX535_RENDER_NONE)
        k.mask_repeat = SGX535_RENDER_PAD;
    return k;
}
